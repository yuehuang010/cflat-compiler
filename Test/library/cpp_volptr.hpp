// VOLPTR: a C++ `volatile T*` result converts only to a pointer whose pointee keeps volatile
// ([conv.qual]); `const void*`, `void*` and `T*` parameters drop it and are not viable.
#pragma once
namespace volptr {
inline volatile int vi = 1;
inline const volatile int cvi = 2;
inline volatile int* getv() { return &vi; }
inline const volatile int* getcv() { return &cvi; }
struct S { int a; };
inline volatile S vs{};
inline volatile S* gets() { return &vs; }

template <class U> int f(U**) { return 1; }
inline int f(const void*) { return 2; }
inline int takeConst(const void*) { return 2; }
inline int takeVoid(void*) { return 2; }
inline int takeInt(int*) { return 2; }
inline int takeS(const S*) { return 2; }
inline int takeCv(const volatile void*) { return 2; }
inline int takeV(volatile void*) { return 2; }
inline int takeVInt(volatile int*) { return 2; }
inline int pickV(const void*) { return 2; }
inline int pickV(const volatile void*) { return 3; }
inline int pickB(const void*) { return 2; }
inline int pickB(bool) { return 3; }
template <class U> int tpl(U*) { return 1; }
template <class U> int tplOr(U*) { return 1; }
inline int tplOr(const volatile void*) { return 2; }
template <class U> int deduced(U* p) { return sizeof(U) == sizeof(int) ? (int)*p + 3 : 0; }
struct W
{
    int m(const void*) { return 2; }
    int mv(const volatile void*) { return 4; }
};
}

// VOLPTR depth 2: `volatile int**` drops volatile at `int**`; `volatile int[N]` decays to a `volatile int*`.
namespace volptr {
inline volatile int* dvp = &vi;
inline volatile int** dvpp = &dvp;
inline volatile int dvarr[4] = {1, 2, 3, 4};
inline volatile int** getvv() { return &dvp; }
inline volatile int*** getvvv() { return &dvpp; }
inline int d2int(int**) { return 1; }
inline int d2vint(volatile int**) { return 3; }
inline int d2ov(int**) { return 1; }
inline int d2ov(const void*) { return 2; }
inline int d3int(int***) { return 1; }
inline int dvVoid(volatile void*) { return 6; }
}

// VOLPTR depth 2, deduced: clang deduces U = volatile int and accepts (the instantiation keeps volatile).
namespace volptr {
template <class U> int dtpp(U** p) { return (int)**p + 20; }
template <class U> int dtp(U* p) { return (int)p[1] + 30; }
template <class T, int N> int dtarr(T (&a)[N]) { return N + 40; }
}

// VOLPTR depth 2, residue: a non-dependent `int**` / `int*` parameter does not take volatile (clang refuses);
// `U**` / `U*` parameters deduced from the argument keep it (clang accepts).
namespace volptr {
inline int gpi = 7;
inline int* gpp = &gpi;
inline int** getpp() { return &gpp; }
template <class U> int nd2(U, int**) { return 2; }
template <class U> int nd1(U, int*) { return 3; }
struct VW
{
    template <class U> int mnd(U, int**) { return 5; }
    template <class U> int m2(U**) { return 61; }
    template <class U> int m1(U*) { return 62; }
};
}

// VOLOUT: volatile on an OUTER pointer level (`int* volatile*`) drops at level 1 for `int**`, and
// `volatile int[N]` decays to `volatile int*` in an assignment or declaration (clang refuses both).
namespace volptr {
inline int* volatile ovp = nullptr;
inline int* volatile* ovpp = &ovp;
inline int* volatile oarr[2] = {nullptr, nullptr};
inline volatile int vdarr[3] = {7, 8, 9};
inline int* volatile* getov() { return ovpp; }
inline int* volatile* getoarr() { return oarr; }
inline int c_pp(int**) { return 1; }
inline int c_vpp(int* volatile*) { return 2; }
inline int c_vvoid(void**) { return 3; }
inline int c_cvoid(const void*) { return 4; }
template <class U> int t_pp(U**) { return 5; }
inline int c_ip(int*) { return 6; }
inline int c_cip(const int*) { return 7; }
inline int c_vip(volatile int*) { return 8; }
inline int c_cvv(const volatile void*) { return 9; }
}

// VOLOUT r2: deduced U absorbs the levels at or below it; a volatile written above U is still judged.
namespace volptr {
template <class U> int t_p(U*) { return 11; }
template <class U> int t_vpp(U* volatile*) { return 12; }
}

// VOLOUT r3: a member template and a variadic pack of pointer templates judge the written pattern per argument.
namespace volptr {
struct MT { template <class U> int m(U*) { return 13; } };
template <class... Us> int t_var(Us*...) { return 14; }
template <class... Us> int t_varpp(Us**...) { return 15; }
}

// VOLRES: object-level volatile is retained when taking the address of a global pointer.
namespace volptr {
inline int* volatile v2ovp = nullptr;
}

// VOLRES r2: an element of a volatile-pointer array and a `int* volatile` class field keep their own volatile.
namespace volptr {
inline int* volatile garr[2] = {nullptr, nullptr};
struct HV { int* volatile f = nullptr; int* g = nullptr; };
inline HV hv;
}

namespace volptr {
struct HVA { int* volatile fa[2] = {nullptr, nullptr}; };
struct HVAPlain { int* ga[2] = {nullptr, nullptr}; };
inline HVA hva;
inline HVAPlain hvplain;
// VOL3: a volatile outer level (`int* volatile*`), a 2-D volatile array (row decays to volatile int*).
inline int* volatile vpp_slot = nullptr;
inline int* volatile* getvpp() { return &vpp_slot; }
inline volatile int dv2[2][3] = {{1, 2, 3}, {4, 5, 6}};
inline int takeIPP(int**) { return 7; }
}

// VOLAMB: `int*` and `volatile int*` overloads. The non-volatile pointer wins (clang picks it); a volatile
// row or pointer takes the volatile overload. `const int*` vs `int*` keeps the const pair's own ranking.
namespace volptr {
inline int ov1(int*) { return 1; }
inline int ov1(volatile int*) { return 2; }
inline int ov2(int*) { return 1; }
inline int ov2(const int*) { return 2; }
inline int ovNv1[3] = {1, 2, 3};
inline int ovNv2[2][3] = {{1, 2, 3}, {4, 5, 6}};
inline int ovNi = 9;
inline int* ovIp = &ovNi;
inline const int* ovCp = &ovNi;
inline volatile int ovVa1[3] = {1, 2, 3};
inline volatile int ovVi = 1;
inline volatile int* ovVip = &ovVi;
}
namespace volptr {
// VOLAMB: a tie that differs only in the volatile of its second parameter (clang: ambiguous).
inline int ovP(int*, volatile int*) { return 1; }
inline int ovP(volatile int*, int*) { return 2; }
}

// VOLRES / VOLOUT residue: a deduced `U*` absorbs the volatile level under U (clang accepts `int* volatile*`);
// a non-template `int* volatile*` beats a deduced `U*` on the exact tie (clang picks it).
namespace volptr {
template <class U> int t_cp(const U*) { return 3; }
inline int vo(int* volatile*) { return 10; }
template <class U> int vo(U*) { return 11; }
}

// VOLTPL r2: a deduced `U**&&` / `U**&` judges the levels of the referent; `U*&&` absorbs its level (clang).
namespace volptr {
template <class U> int r2(U**&&) { return 6; }
template <class U> int r2b(U**&) { return 7; }
template <class U> int r1(U*&&) { return 8; }
}
