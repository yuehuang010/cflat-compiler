#pragma once
#include <initializer_list>
#include <type_traits>
#include <utility>
namespace cpp_krseg {
struct KrsegRef { int v; KrsegRef(int& x, std::initializer_list<int> il) { x = 6; v = (int)il.size() + x; } };
struct KrsegConst { int v; KrsegConst(const int& x, std::initializer_list<int> il) { v = x + (int)il.size(); } };
struct KrsegField { int f; };
struct KrsegDouble { int v; KrsegDouble(double& x, std::initializer_list<int> il) { x = 6.0; v = (int)il.size(); } };
struct KrsegMulti { int v; KrsegMulti(int& x, std::initializer_list<int> il) { x = 6; v = (int)il.size(); } KrsegMulti(int a, int b, int c) { v = a + b + c; } };
enum KrsegEnum { KE0, KE1, KE7 = 7 };
enum class KrsegScoped { C0, C7 = 7 };
struct KrsegEnumRef { int v; KrsegEnumRef(KrsegEnum& x, std::initializer_list<int> il) { x = KE0; v = (int)il.size(); } };
struct KrsegScopedRef { int v; KrsegScopedRef(KrsegScoped& x, std::initializer_list<int> il) { x = KrsegScoped::C0; v = (int)il.size(); } };
struct KrsegEnumInt { int v; KrsegEnumInt(int& x, std::initializer_list<int> il) { x = 0; v = (int)il.size(); } };
struct KrsegRV { int v; KrsegRV(int& x, std::initializer_list<int> il) { x = 6; v = (int)il.size() + x; } KrsegRV(int x, std::initializer_list<int> il) { v = (int)il.size() + x + 100; } };
struct KrsegVal { int v; KrsegVal(int x, std::initializer_list<int> il) { v = (int)il.size() + x; } };
enum KrsegE1 { KA0, KA7 = 7 };
enum KrsegE2 { KB0, KB7 = 7 };
enum class KrsegEC8 : unsigned char { KC0, KC7 = 7 };
struct KrsegP { int v; KrsegP(KrsegE1& x, std::initializer_list<int>) : v(1) { x = KA0; } KrsegP(KrsegE2& x, std::initializer_list<int>) : v(2) { x = KB0; } };
struct KrsegRL2 { int v; KrsegRL2(KrsegE1& x, std::initializer_list<int>) : v(1) { x = KA0; } KrsegRL2(int, std::initializer_list<int>) : v(2) {} };
struct KrsegSC { int v; KrsegSC(KrsegEC8& x, std::initializer_list<int>) : v(1) { x = KrsegEC8::KC0; } };
struct KrsegNest { int v; KrsegNest(std::initializer_list<int> a, std::initializer_list<int> b) { v = (int)(a.size() * 10 + b.size()); } };
struct KrsegDtor { int* t; int v; KrsegDtor(int& x, std::initializer_list<int> il) : t(&x) { x = 6; v = (int)il.size() + x; } ~KrsegDtor() { *t += 100; } };
struct KrsegRLC { int v; KrsegRLC(KrsegEC8& x, std::initializer_list<int>) : v(1) { x = KrsegEC8::KC0; } KrsegRLC(int, std::initializer_list<int>) : v(2) {} };
struct KrsegReverse { int v; KrsegReverse(std::initializer_list<int> il, int& x) { x = 6; v = (int)il.size() + x; } };
struct KrsegCR { int v; KrsegCR(const KrsegE1& x, std::initializer_list<int> il) : v(100 + (int)x + (int)il.size()) {} };
struct KrsegCE { int v; KrsegCE(KrsegE1 x, std::initializer_list<int> il) : v(200 + (int)x + (int)il.size()) {} };
struct KrsegCXI { int v; KrsegCXI(KrsegE1& x, std::initializer_list<int>) : v(300 + (int)x) { x = KA0; } KrsegCXI(int x, std::initializer_list<int>) : v(500 + x) {} };
struct KrsegCRR { int v; KrsegCRR(KrsegE1&& x, std::initializer_list<int> il) : v(400 + (int)x + (int)il.size()) {} KrsegCRR(int x, std::initializer_list<int>) : v(500 + x) {} };
struct KrsegCM { int v; KrsegCM(const KrsegE1& x, std::initializer_list<int> il) : v(600 + (int)x + (int)il.size()) {} KrsegCM(int x, std::initializer_list<int>) : v(700 + x) {} };
struct KrsegCC { int v; KrsegCC(const KrsegE1& x, std::initializer_list<int> il) : v(800 + (int)x + (int)il.size()) {} KrsegCC(const KrsegE2& x, std::initializer_list<int>) : v(900 + (int)x) {} };
struct KrsegCS { int v; KrsegCS(const KrsegScoped& x, std::initializer_list<int> il) : v(1000 + (int)x + (int)il.size()) {} };
struct KrsegCRC { int v; KrsegCRC(KrsegE1& x, std::initializer_list<int>) : v(1) { x = KA0; } KrsegCRC(const KrsegE1&, std::initializer_list<int>) : v(2) {} };
struct KrsegRR { int v; KrsegRR(int&& x, std::initializer_list<int> il) : v(10 * (int)il.size() + x) {} };
// RVMOVE: a T&& parameter written through, and call-result value categories.
struct KrsegRW { int v; KrsegRW(int&& x, std::initializer_list<int> il) { x = 9; v = 10 * (int)il.size() + x; } };
inline int KrsegFour() { return 4; }
struct KrsegCallO1 { int v; KrsegCallO1(int& x, std::initializer_list<int>) : v(1) { x = 6; } KrsegCallO1(int&& x, std::initializer_list<int>) : v(2) {} };
struct KrsegCallO2 { int v; KrsegCallO2(const int& x, std::initializer_list<int>) : v(1) {} KrsegCallO2(int&& x, std::initializer_list<int>) : v(2) {} };
struct KrsegCallO3 { int v; KrsegCallO3(int x, std::initializer_list<int>) : v(1) {} KrsegCallO3(int& x, std::initializer_list<int>) : v(2) {} };
struct KrsegCallO5 { int v; KrsegCallO5(int&& x, std::initializer_list<int>) : v(x) {} };
struct KrsegCallR1 { int v; KrsegCallR1(int& x, std::initializer_list<int>) : v(1) { x = 6; } };
struct KrsegBaVal { int v; KrsegBaVal(int x, std::initializer_list<int> il) { v = x * 10 + (int)il.size(); } };
struct KrsegBaRef { int v; KrsegBaRef(int& x, std::initializer_list<int> il) { x = 9; v = x * 10 + (int)il.size(); } };
struct KrsegBaAgg { int a; int b; };
struct KrsegBaMv { int v; KrsegBaMv(int&& x, std::initializer_list<int> il) : v(1) { x = 9; } KrsegBaMv(const int& x, std::initializer_list<int> il) : v(2) {} };
inline int KrsegBaFreeMv(KrsegBaMv k) { return k.v; }
enum class KrsegSe { A, B };
struct KrsegBaSe { int v; KrsegBaSe(KrsegSe&& x, std::initializer_list<int> il) : v(1) { x = KrsegSe::B; } KrsegBaSe(KrsegSe& x, std::initializer_list<int> il) : v(2) {} };
inline int KrsegBaFreeSe(KrsegBaSe k) { return k.v; }
inline int KrsegBaFreeVal(KrsegBaVal k) { return k.v; }
inline int KrsegBaFreeCr(const KrsegBaVal& k) { return k.v; }
inline int KrsegBaFreeRr(KrsegBaVal&& k) { return k.v; }
inline int KrsegBaFreeRef(KrsegBaRef k) { return k.v; }
inline int KrsegBaFreeLr(KrsegBaVal& k) { return k.v; }
inline int KrsegBaOv(KrsegBaVal k) { return k.v; }
inline int KrsegBaOv(int i) { return i + 1000; }
inline int KrsegBaAggVal(KrsegBaAgg k) { return k.a * 10 + k.b; }
struct KrsegBaHost
{
    int z;
    int memVal(KrsegBaVal k) { return k.v; }
    int memCr(const KrsegBaVal& k) { return k.v; }
    int memRr(KrsegBaVal&& k) { return k.v; }
    static int staVal(KrsegBaVal k) { return k.v; }
    int memMv(KrsegBaMv k) { return k.v; }
    int memSe(KrsegBaSe k) { return k.v; }
};
}
namespace cpp_krseg {
struct KrsegEI { int v; KrsegEI(KrsegEnum& x, std::initializer_list<int>) : v(1) { x = KE0; } KrsegEI(int& x, std::initializer_list<int>) : v(2) { x = 0; } };
struct KrsegII { int v; KrsegII(int& x, std::initializer_list<int>) : v(1) { x = 0; } KrsegII(long& x, std::initializer_list<int>) : v(2) { x = 0; } };
struct KrsegLvCR { int v; KrsegLvCR(const int&, std::initializer_list<int>) : v(1) {} KrsegLvCR(const long&, std::initializer_list<int>) : v(2) {} };
}
namespace cpp_krseg {
struct KrsegConstRef { int v; KrsegConstRef(int& x, std::initializer_list<int>) : v(1) { x = 0; } KrsegConstRef(const int& x, std::initializer_list<int>) : v(2) {} };
struct KrsegConstLong { int v; KrsegConstLong(int& x, std::initializer_list<int>) : v(1) { x = 0; } KrsegConstLong(long, std::initializer_list<int>) : v(2) {} };
}
namespace cpp_krseg {
struct KrsegConstEnumRef { int v; KrsegConstEnumRef(KrsegEnum& x, std::initializer_list<int>) : v(1) { x = KE0; } KrsegConstEnumRef(const KrsegEnum&, std::initializer_list<int>) : v(2) {} };
// FWDBR: forwarding `T&&` constructor templates (KrsegFt2 adds a const T& template; KrsegFtMix an int one).
struct KrsegFt { int v; template <class T> KrsegFt(T&& x, std::initializer_list<int>) : v(std::is_lvalue_reference<T>::value ? 1 : 2) {} };
struct KrsegFt2 { int v; template <class T> KrsegFt2(T&& x, std::initializer_list<int>) : v(std::is_lvalue_reference<T>::value ? 1 : 2) {} template <class T> KrsegFt2(const T& x, std::initializer_list<int>) : v(3) {} };
struct KrsegFtMix { int v; KrsegFtMix(int a, std::initializer_list<int>) : v(4) {} template <class T> KrsegFtMix(T&& x, std::initializer_list<int>) : v(std::is_lvalue_reference<T>::value ? 1 : 2) {} };
// FWDBR r2: a forwarding template writes the caller object of `move x` (clang: x == 9).
struct KrsegFw { int v; template <class T> KrsegFw(T&& x, std::initializer_list<int>) : v(0) { x = 9; } };
// FWDBR r3: `move x` of a const int picks the const int& constructor (int&& cannot bind it).
struct KrsegMvC { int v; KrsegMvC(int&& x, std::initializer_list<int>) : v(1) {} KrsegMvC(const int& x, std::initializer_list<int>) : v(2) {} };
// FWDBR r4: a moved const int reaches a forwarding template as a const xvalue; the caller keeps its value.
struct KrsegFc { int v; template <class T> KrsegFc(T&& x, std::initializer_list<int>) : v(7) {} };
// FWDBR r4: a C++ class argument at a forwarding template (clang deduces T = KrsegBox).
struct KrsegBox { int v; KrsegBox(int x) : v(x) {} };
struct KrsegFb2 { int v; template <class T> KrsegFb2(T&& t, std::initializer_list<int>) : v(7) {} };
// CSENUM: a const enum object moved into a brace ctor binds const E& (clang: 23), never E&& (writes x).
enum class KrsegCsScoped { CA, CB };
enum KrsegCsPlain { CPA, CPB };
struct KrsegCsSc { int v; KrsegCsSc(KrsegCsScoped&& x, std::initializer_list<int>) : v(17) { x = KrsegCsScoped::CB; } KrsegCsSc(const KrsegCsScoped&, std::initializer_list<int>) : v(23) {} };
struct KrsegCsPl { int v; KrsegCsPl(KrsegCsPlain&& x, std::initializer_list<int>) : v(17) { x = CPB; } KrsegCsPl(const KrsegCsPlain&, std::initializer_list<int>) : v(23) {} };
// FWDBR r7: with an E& candidate too, a moved const enum still binds const E& (clang: 2).
struct KrsegCsBe { int v; KrsegCsBe(KrsegCsPlain&, std::initializer_list<int>) : v(1) {} KrsegCsBe(const KrsegCsPlain&, std::initializer_list<int>) : v(2) {} KrsegCsBe(KrsegCsPlain&& x, std::initializer_list<int>) : v(3) { x = CPB; } };
// FWDBR r7: a forwarding template that writes through its pointer argument (T = int*& binds the caller's q).
struct KrsegFp { int v; template <class T> KrsegFp(T&& t, std::initializer_list<int>) : v(7) { t = nullptr; } };
}
namespace cpp_krseg {
struct LvrefEI { int v; LvrefEI(int& x) : v(11) { x = 0; } LvrefEI(const int&&) : v(12) {} };
struct LvrefEI2 { int v; LvrefEI2(int& x) : v(21) { x = 0; } LvrefEI2(long) : v(22) {} };
struct LvrefII { int v; LvrefII(long& x) : v(31) { x = 0; } LvrefII(int) : v(32) {} };
struct LvrefSR2 { int v; LvrefSR2(KrsegEC8& x, std::initializer_list<int>) : v(41) { x = KrsegEC8::KC0; } LvrefSR2(const KrsegEC8&, std::initializer_list<int>) : v(42) {} };
}
// ENUMMV: a moved mutable unscoped enum binds its own `E&&` candidate (clang: 3), not the backing integer.
namespace cpp_krseg {
enum KrsegEm { EmA = 1, EmB = 2 };
struct KrsegEmBe { int v; KrsegEmBe(KrsegEm&, std::initializer_list<int>) : v(1) {} KrsegEmBe(const KrsegEm&, std::initializer_list<int>) : v(2) {} KrsegEmBe(KrsegEm&&, std::initializer_list<int>) : v(3) {} };
}
namespace cpp_krseg {
// LVCLV: T& + const T& / T + T& constructor pairs at a brace call.
enum KrsegLvU { KLU1 = 1, KLU2 = 2 };
enum class KrsegLvS { KLS1 = 1, KLS2 = 2 };
struct KrsegLvBi { int v; KrsegLvBi(int& x) : v(100 + x) {} KrsegLvBi(const int& x) : v(200 + x) {} };
struct KrsegLvBu { int v; KrsegLvBu(KrsegLvU& x) : v(100 + (int)x) {} KrsegLvBu(const KrsegLvU& x) : v(200 + (int)x) {} };
struct KrsegLvBs { int v; KrsegLvBs(KrsegLvS& x) : v(100 + (int)x) {} KrsegLvBs(const KrsegLvS& x) : v(200 + (int)x) {} };
struct KrsegLvCu { int v; KrsegLvCu(KrsegLvU x) : v(100 + (int)x) {} KrsegLvCu(KrsegLvU& x) : v(200 + (int)x) {} };
struct KrsegLvCs { int v; KrsegLvCs(KrsegLvS x) : v(100 + (int)x) {} KrsegLvCs(KrsegLvS& x) : v(200 + (int)x) {} };
inline int KrsegLvRuntime(int x) { return x; }
}
namespace cpp_krseg {
// LVPAREN: a const header global and a moved const local at paren / new / temporary ctor calls.
inline const int KrsegLvGci = 3;
struct KrsegLvB6 { int v; KrsegLvB6(int&) : v(1) {} KrsegLvB6(const int&) : v(2) {} KrsegLvB6(int&&) : v(6) {} };
}
// FWDTPL: by-value `T` and `const T&` constructor templates on paren/new/temp; the tag names the deduced T.
namespace cpp_krseg {
template <class U> int krsegTplTag() { using T = std::decay_t<U>; return std::is_same<T, int>::value ? 1 : std::is_enum<T>::value ? 2 : std::is_pointer<T>::value ? 3 : 4; }
struct KrsegTv { int v; template <class T> KrsegTv(T t, std::initializer_list<int> il) : v(krsegTplTag<T>() * 10 + (int)il.size()) {} };
struct KrsegTr { int v; template <class T> KrsegTr(const T& t, std::initializer_list<int> il) : v(krsegTplTag<T>() * 10 + (int)il.size()) {} };
struct KrsegTvp { int v; template <class T> KrsegTvp(T t) : v(krsegTplTag<T>()) {} };
struct KrsegTf { int v; template <class T> KrsegTf(T&& t, std::initializer_list<int> il) : v(krsegTplTag<T>() * 10 + (std::is_lvalue_reference<T>::value ? 100 : 0)) {} };
struct KrsegAddr { const int* p; KrsegAddr(const int& x) : p(&x) {} };
struct KrsegChar { int v; KrsegChar(char c) : v(c) {} };
}
// TPLPICK: a viable constructor template beside fitting non-templates is ranked by clang (exact template
// beats a conversion; a tie keeps the non-template); an imported enum argument beats a promotion.
namespace cpp_krseg {
struct KrsegPkMixL { int v; KrsegPkMixL(long a, std::initializer_list<int> il) : v(100) {} template <class T> KrsegPkMixL(T t, std::initializer_list<int> il) : v(krsegTplTag<T>()) {} };
struct KrsegPkMixI { int v; KrsegPkMixI(int a, std::initializer_list<int> il) : v(100) {} template <class T> KrsegPkMixI(T t, std::initializer_list<int> il) : v(krsegTplTag<T>()) {} };
struct KrsegPkE { int v; KrsegPkE(int a, std::initializer_list<int> il) : v(1) {} KrsegPkE(long a, std::initializer_list<int> il) : v(2) {} KrsegPkE(KrsegEm a, std::initializer_list<int> il) : v(3) {} };
}
// DBMOVE: a borrowed raw pointer moved into a direct brace or a plain C++ call stays readable (clang).
namespace cpp_krseg {
struct KrsegDbP { int v; KrsegDbP(int* p) : v(*p) {} };
struct KrsegDbCP { int v; KrsegDbCP(const int* p) : v(*p) {} };
struct KrsegDbS { int v; KrsegDbS(int x) : v(x) {} };
struct KrsegDbSP { int v; KrsegDbSP(KrsegDbS* p) : v(p->v) {} };
inline int KrsegDbFpr(int*&& p) { int r = *p; p = nullptr; return r; }
inline int KrsegDbFprS(KrsegDbS*&& p) { int r = p->v; p = nullptr; return r; }
}
namespace cpp_krseg {
// LVPAR2: a CFlat const global and scoped enums at paren / new / temp ctor forms.
enum class KrsegLpE { E1, E2 };
struct KrsegLpD1 { int v; KrsegLpD1(KrsegLpE) : v(1) {} KrsegLpD1(KrsegLpE&) : v(2) {} };
struct KrsegLpD2 { int v; KrsegLpD2(KrsegLpE) : v(1) {} KrsegLpD2(KrsegLpE&&) : v(3) {} };
struct KrsegLpD3 { int v; KrsegLpD3(KrsegLpE) : v(1) {} KrsegLpD3(KrsegLpE&) : v(2) {} KrsegLpD3(KrsegLpE&&) : v(3) {} };
struct KrsegLpWr { int v; KrsegLpWr(int& x) { x = 9; v = 1; } KrsegLpWr(const int& x) : v(2) {} };
struct KrsegLpW { int v; KrsegLpW(int& x) : v(x) { x = 9; } };
struct KrsegLpB { int v; KrsegLpB(int&& x) : v(1) {} KrsegLpB(const int& x) : v(2) {} };
struct KrsegLpSv { int v; KrsegLpSv(KrsegLpE e) : v(e == KrsegLpE::E2 ? 7 : 6) {} };
struct KrsegLpRo { int v; KrsegLpRo(int&& x) : v(1) { (void)x; } };
}
// BRREF: a C++ `void*` / `const void*` constructor parameter takes a CFlat struct pointer in a brace list.
namespace cpp_krseg {
struct KrsegVp { int v; KrsegVp(void* p, std::initializer_list<int>) : v(p != nullptr ? 1 : 0) {} };
struct KrsegCvp { int v; KrsegCvp(const void* p, std::initializer_list<int>) : v(p != nullptr ? 2 : 0) {} };
struct KrsegVpRef { int v; KrsegVpRef(void*& r, std::initializer_list<int>) : v(7) { r = nullptr; } };
struct KrsegVpRr { int v; KrsegVpRr(void*&& r, std::initializer_list<int>) : v(11) {} };
struct KrsegVpOv { int v; KrsegVpOv(void*&, std::initializer_list<int>) : v(1) {} KrsegVpOv(void*&&, std::initializer_list<int>) : v(2) {} };
struct KrsegKtpar { int v; template<class T> KrsegKtpar(T* p, std::initializer_list<int>) : v(p ? 4 : 0) {} };
struct KrsegKtparVp { int v; KrsegKtparVp(void* p, std::initializer_list<int>) : v(p ? 1 : 0) {} };
struct KrsegKtparOv1 { int v; KrsegKtparOv1(void* p, std::initializer_list<int>) : v(p ? 1 : 0) {} KrsegKtparOv1(int* p, std::initializer_list<int>) : v(p ? 2 : 0) {} };
struct KrsegKtparVpMix { int v; KrsegKtparVpMix(void* p, std::initializer_list<int>) : v(p ? 1 : 0) {} template<class T> KrsegKtparVpMix(T* p, std::initializer_list<int>) : v(p ? 2 : 0) {} };
struct KrsegKtparOvT { int v; KrsegKtparOvT(void* p, std::initializer_list<int>) : v(p ? 1 : 0) {} template<class T> KrsegKtparOvT(T* p, std::initializer_list<int>) : v(p ? 2 : 0) {} };
struct KrsegKtparIsVoid { int v; template<class T> KrsegKtparIsVoid(T* p, std::initializer_list<int>) : v(std::is_void_v<T> ? 1 : 2) {} };
struct KrsegKtparBoolVp { int v; KrsegKtparBoolVp(bool, std::initializer_list<int>) : v(3) {} KrsegKtparBoolVp(void* p, std::initializer_list<int>) : v(p ? 2 : 0) {} };
struct KrsegKtbraceDeductionConflict { int v; KrsegKtbraceDeductionConflict(void*, int) : v(1) {} template<class T> KrsegKtbraceDeductionConflict(T*, T) : v(2) {} };
struct KrsegKtbraceRequires { int v; KrsegKtbraceRequires(void*, std::initializer_list<int>) : v(1) {} template<class T> requires std::is_integral_v<T> KrsegKtbraceRequires(T*, std::initializer_list<int>) : v(2) {} };
struct KrsegKtbraceEnableIf { int v; KrsegKtbraceEnableIf(void*, std::initializer_list<int>) : v(1) {} template<class T, class = std::enable_if_t<std::is_integral_v<T>>> KrsegKtbraceEnableIf(T*, std::initializer_list<int>) : v(2) {} };
struct KrsegKtbraceTwinPtr { int v; template<class T> KrsegKtbraceTwinPtr(T*, T*) : v(std::is_void_v<T> ? 1 : 2) {} };
struct KrsegKtbraceTwinPtrMixed { int v; KrsegKtbraceTwinPtrMixed(void*, void*) : v(1) {} template<class T> KrsegKtbraceTwinPtrMixed(T*, T*) : v(2) {} };
struct KrsegKtbracePlainDefault { int v; template<class T, class U = int> KrsegKtbracePlainDefault(T*, std::initializer_list<int>) : v(std::is_void_v<T> ? 1 : 2) {} };
struct KrsegKtbraceTrailingRequires { int v; KrsegKtbraceTrailingRequires(void*, std::initializer_list<int>) : v(1) {} template<class T> KrsegKtbraceTrailingRequires(T*, std::initializer_list<int>) requires std::is_integral_v<T> : v(2) {} };
struct KrsegKtbraceVoidT { int v; KrsegKtbraceVoidT(void*, std::initializer_list<int>) : v(1) {} template<class T, class = std::void_t<decltype(T::nomember)>> KrsegKtbraceVoidT(T*, std::initializer_list<int>) : v(2) {} };
struct KrsegKtbraceDecltype { int v; KrsegKtbraceDecltype(void*, std::initializer_list<int>) : v(1) {} template<class T, class = decltype(std::declval<T&>().nomember)> KrsegKtbraceDecltype(T*, std::initializer_list<int>) : v(2) {} };
struct KrsegKtbraceNestedType { int v; KrsegKtbraceNestedType(void*, std::initializer_list<int>) : v(1) {} template<class T, class = typename T::type> KrsegKtbraceNestedType(T*, std::initializer_list<int>) : v(2) {} };
inline int KrsegKtparVpTake(KrsegKtparVp value) { return value.v; }
}
namespace cpp_krseg {
// CNARROW: a free function taking a class with an initializer_list ctor, and a forwarding ctor over an enum.
struct CnarrowNI { int v; CnarrowNI(int x, std::initializer_list<int>) : v(x) {} };
inline int CnarrowFree(CnarrowNI n) { return n.v; }
enum CnarrowEnum { CnE0, CnE7 = 7 };
struct CnarrowFwd { int v; template <class T> CnarrowFwd(T&& x, std::initializer_list<int>) : v(std::is_lvalue_reference<T>::value ? 1 : 2) { (void)x; } };
}

// BRACENAME: brace arguments into C++ function templates (diagnostic spelling of the brace type).
namespace bracename {
inline int global_value = 17;
inline int* const const_pointer = &global_value;
struct Owner { int value = 23; };
inline Owner owner;
template<class U> int by_lref(U&) { return 1; }
template<class U> int by_const_lref(const U&) { return 2; }
template<class U> int by_value(U) { return 3; }
struct Holder {
    template<class U> int by_rref(U&&) { return 4; }
};
inline Holder holder;
}

namespace cpp_dbname {
struct ReadOnlyValue { int value; };
inline ReadOnlyValue read_only_value{5};
inline const ReadOnlyValue& get_read_only_value() { return read_only_value; }

struct RefAggregate { int& value; };
inline int take_ref_aggregate(RefAggregate value) { return value.value; }
struct RefAggregate2 { int k; int& value; };
}

// NBCONST: a const scalar through a nested brace into a by-value aggregate with a reference member.
namespace nbconst {
struct Src { int value; mutable int m; };
inline Src src{5, 6};
inline const Src& get() { return src; }
struct Ref { int& value; };
struct CRef { const int& value; };
struct Pair { int a; int b; };
struct Ctor { int v; Ctor(Ref r) : v(r.value) {} };
struct PairCtor { int s; PairCtor(Pair p) : s(p.a * 10 + p.b) {} };
struct CRefCtor { int v; CRefCtor(CRef r) : v(r.value) {} };
template <class T> inline int ttake(T a) { return a.value; }
template <class T> inline int tpair(T p) { return p.a * 10 + p.b; }
inline int take2(Ref r) { return r.value; }
inline int take2(const char* s) { return -1; }
// CREFID: a reference member bound through a nested brace element: 10 * (binds *p) + value.
inline int same(const int& v, const int* p) { return (&v == p) * 10 + v; }
struct CRefSame { int r; CRefSame(CRef a, const int* p) : r(same(a.value, p)) {} };
struct RefSame { int r; RefSame(Ref a, const int* p) : r(same(a.value, p)) {} };
template <class T> inline int tsame(T a, const int* p) { return same(a.value, p); }
inline int osame(Ref a, const int* p) { return same(a.value, p); }
inline int osame(const char* s, const int* p) { return -1; }
inline int ocsame(CRef a, const int* p) { return same(a.value, p); }
inline int ocsame(const char* s, const int* p) { return -1; }
}
namespace nestagg {
struct RI { int value; };
struct OutI { RI a; int k; };
struct OutD { RI a; double k; };
struct RO { int value; double d; };
inline RO gro{5, 2.5};
inline const RO& getro() { return gro; }
inline const int kcn = 7;
struct RefI { const int& r; };
struct OutR { RefI a; int k; };
struct MutRef { int& value; };
struct OutM { MutRef a; int k; };
struct COut { int v; COut(OutI o) : v(o.a.value * 10 + o.k) {} };
struct LRI { int n; LRI(std::initializer_list<RI> l) : n((int)l.size() * 10 + l.begin()->value) {} };
struct BaseI { int value; };
struct DerivedI : BaseI { int tail; };
struct OutDerivedI { DerivedI value; int tail; };
struct ArrayI { int values[2]; };
struct OutArrayI { ArrayI value; int tail; };
struct PadI { char c; double d; };
struct OutPadI { PadI value; int tail; };
struct M3I { char c; long l; short s; };
struct OutM3I { M3I value; int tail; };
struct CtorI { int value; CtorI(int x) : value(x) {} };
struct OutCtorI { CtorI value; int tail; };
struct PairI { int first; int second; };
struct MidI { PairI value; int tail; };
struct DeepI { MidI value; int tail; };
struct ExplicitCtorI { int value; explicit ExplicitCtorI(int x) : value(x) {} };
struct OutExplicitCtorI { ExplicitCtorI value; int tail; };
inline int takeOutI(OutI o) { return o.a.value * 10 + o.k; }
inline int takeOutD(OutD o) { return o.a.value * 10 + (int)o.k; }
inline int takeIL(std::initializer_list<RI> l) { return (int)l.size() * 10 + l.begin()->value; }
inline int sameR(OutR o, const int* p) { return &o.a.r == p ? 1 : 0; }
inline void setM(OutM o, int v) { o.a.value = v; }
inline int takeDerivedI(OutDerivedI o) { return o.value.value * 100 + o.value.tail * 10 + o.tail; }
inline int takeArrayI(OutArrayI o) { return o.value.values[0] * 100 + o.value.values[1] * 10 + o.tail; }
inline int takePadI(OutPadI o) { return (o.value.c == 'a') * 1000 + (int)(o.value.d * 10) * 10 + o.tail; }
inline int takeM3I(OutM3I o) { return (o.value.c == 'x') * 1000 + (int)o.value.l * 100 + o.value.s * 10 + o.tail; }
inline int takeCtorI(OutCtorI o) { return o.value.value * 10 + o.tail; }
inline int takeDeepI(DeepI o) { return o.value.value.first * 1000 + o.value.value.second * 100 + o.value.tail * 10 + o.tail; }
inline int takeExplicitCtorI(OutExplicitCtorI o) { return o.value.value * 10 + o.tail; }
}

namespace tplname {
struct IP { int v; IP(int* p, std::initializer_list<int> l) : v(static_cast<int>(l.size())) { (void)p; } };
struct RI { int v; };
struct C2 { int v; C2(RI a, int& k) : v(a.v + k) {} };
struct Q { int v; Q(std::initializer_list<int> l, int& k) : v(static_cast<int>(l.size()) + k) {} };
}

namespace cgsib {
struct RI { int v; };
const int kc = 5;
struct C2 { int v; C2(RI a, int& k) : v(a.v + k) {} };
struct C2c { int v; C2c(RI a, const int& k) : v(a.v + k) {} };
struct C2ci { int v; C2ci(RI a, const int& k, const int* p) : v((&k == p) * 100 + k) {} };
struct C2mi { int v; C2mi(RI a, int& k, int* p) : v((&k == p) * 1000 + ++k * 10 + *p) {} };
struct C2cb { int v; C2cb(const int& k, RI a) : v(a.v + k) {} };
struct C2d { int v; C2d(RI a, const double& k) : v(a.v + (int)k) {} };
struct PtrFirst { int v; PtrFirst(const int* p, RI a, const int& k) : v(a.v + k + (p ? *p : 0)) {} };
struct PtrMid { int v; PtrMid(RI a, const int* p, const int& k) : v(a.v + k + (p ? *p : 0)) {} };
struct PtrLast { int v; PtrLast(RI a, const int& k, const int* p) : v(a.v + k + (p ? *p : 0)) {} };
struct PtrChar { int v; PtrChar(RI a, const char* s, const int& k) : v(a.v + k + s[0] - 'A') {} };
struct PtrMut { int v; PtrMut(RI a, const int& k, int* p) : v(a.v + k + (p ? *p : 0)) {} };
struct MR { int m(RI a, int& k) { return a.v + k; } };
struct MRPointer { int m(RI a, int* p) { return a.v + *p; } };
struct MRMiddle { int m(int x, RI a, int* p) { return x + a.v + *p; } };
struct MRLast { int m(int* p, RI a) { return *p + a.v; } };
struct MRTwo { int m(RI a, int* p, RI b) { return a.v + *p + b.v; } };
struct MRStatic { static int m(RI a, int* p) { return a.v + *p; } };
struct MRUnnamed { int m(RI a, int*) { return a.v + 3; } };
struct MRDerived : MRPointer {};
struct MRStaticDerived : MRStatic {};
struct MROverload { int m(RI a, int* p) { return a.v + *p + 600; } int m(RI a, double d) { return 7; } };
struct MROverloadDerived : MROverload {};
// OVBRACE: the braced first argument fits every overload; the second argument alone decides.
struct OvbOverload {
    int m(RI a, int* p) { return a.v + *p + 100; }
    int m(RI a, double d) { return a.v + 30 + (int)d; }
    static int s(RI a, int* p) { return a.v + *p + 140; }
    static int s(RI a, double d) { return a.v + 60 + (int)d; }
};
struct OvbOverloadDerived : OvbOverload {};
inline int ovbf(RI a, int* p) { return a.v + *p + 180; }
inline int ovbf(RI a, double d) { return a.v + 90 + (int)d; }
// OVBRACE2: an imported const / constexpr 0 and `false` are no null pointer constants (C++11+).
static const int ovbK0 = 0;
constexpr int ovbKC0 = 0;
inline int ovbl(RI a, int* p) { return a.v + *p + 200; }
inline int ovbl(RI a, long long d) { return a.v + 70 + (int)d; }
// OVBRACE2: a floating element narrows into the aggregate's int field.
struct OvbRP { int* p; };
inline int ovbr(OvbRP a, int k) { return 70 + k; }
inline int ovbr(RI a, int k) { return a.v + 40 + k; }
inline int ovbr1(RI a) { return a.v + 41; }
// DERIVBR: a const scalar beside a brace list through an inherited member binds as const (clang).
struct OvbOverloadDerived2 : OvbOverloadDerived {};
struct OvbRefOverload { int m(RI a, int& r) { return a.v + 10; } int m(RI a, double d) { return a.v + 20 + (int)d; } };
struct OvbRefOverloadDerived : OvbRefOverload {};
struct OvbRefOnly { int m(RI a, int& r) { return a.v + r; } };
struct OvbRefOnlyDerived : OvbRefOnly {};
struct OvbRvalOnly { int m(RI a, int&& r) { return a.v + r; } };
struct OvbRvalOnlyDerived : OvbRvalOnly {};
// DIRECTBR: reference-binding overloads beside a brace argument, in both declaration orders (clang ranks).
enum DbE { DbEA = 1, DbEB = 2 };
struct DbK { int v; };
struct DirBr {
    int r(RI a, int&& p) { p = 7; return a.v + 20; }
    int r(RI a, const int& p) { return a.v + 21; }
    int e(RI a, DbE& x) { x = DbEB; return a.v + 70; }
    int e(RI a, const DbE& x) { return a.v + 71; }
    int c(RI a, DbK& k) { k.v = 9; return a.v + 40; }
    int c(RI a, const DbK& k) { return a.v + 41; }
    int mv(RI a, int&& p) { p = 8; return a.v + 50; }
};
struct DirBrRev {
    int m(RI a, const int& p) { return a.v + 12; }
    int m(RI a, int& p) { p = 42; return a.v + 11; }
    int r(RI a, const int& p) { return a.v + 21; }
    int r(RI a, int&& p) { p = 7; return a.v + 20; }
};
struct DirBrDerived : DirBr {};
inline int fb(RI a, int& k) { return a.v + k; }
inline int fbp(RI a, int* p) { return a.v + *p; }
inline int fbc(RI a, const int& k) { return a.v + k; }
inline int fbw(RI a, int& k) { k = a.v + k; return k; }
template <class T> inline int tb(RI a, T& k) { return a.v + k; }
template <class U> inline int tk(RI a, int& k) { return a.v + k; }
struct CF { int v; template <class T> CF(RI a, T&& k) : v(a.v + k) {} };
enum E { A, B };
enum class SE { X, Y };
inline const E ce = B;
inline const SE sce = SE::Y;
struct C2e { int v; C2e(RI a, const E& e) : v((&e == &ce) * 100 + (int)e) {} };
struct C2ei { int v; C2ei(RI a, const E& e, const void* p) : v((&e == p) * 100 + (int)e) {} };
struct RefObj { int v; };
struct C2obj { int v; C2obj(RI a, const RefObj& k, const RefObj* p) : v((&k == p) * 100 + k.v) {} };
struct C2first { int v; C2first(const int& k, RI a, RI b, const int* p) : v((&k == p) * 10000 + k * 100 + a.v * 10 + b.v) {} };
struct C2middle { int v; C2middle(RI a, const int& k, RI b, const int* p) : v((&k == p) * 10000 + k * 100 + a.v * 10 + b.v) {} };
struct C2last { int v; C2last(RI a, RI b, const int& k, const int* p) : v((&k == p) * 10000 + k * 100 + a.v * 10 + b.v) {} };
struct C2plain { int v; C2plain(const int& k, const int* p) : v((&k == p) * 100 + k) {} };
inline int fe(RI a, E& e) { return a.v + (int)e; }
inline int fec(RI a, const E& e) { return a.v + (int)e; }
inline int few(RI a, E& e) { e = A; return a.v + (int)e; }
inline int fse(RI a, SE& e) { return a.v + (int)e; }
template <class T> inline int fte(RI a, T& e) { return a.v + (int)e; }
struct CEn { int v; CEn(RI a, E& e) : v(a.v + (int)e) {} };
}
