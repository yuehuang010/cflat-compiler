// VOLPTR: a C++ `volatile T*` result converts only to a pointer whose pointee keeps volatile
// ([conv.qual]); `const void*`, `void*` and `T*` parameters drop it and are not viable.
#pragma once
#include <type_traits>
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
// VOLREF: a volatile pointer OBJECT (`int* volatile`) binds by value to a brace / paren / temp constructor
// (clang picks the `int*` one); a `const U*&` template refuses it, spelled with its volatile.
inline int* volatile ovVpo = &ovNi;
struct VBK { int value; VBK(int*) : value(1) {} VBK(volatile int*) : value(2) {} };
struct VKI { int value; VKI(int**) : value(1) {} VKI(int) : value(2) {} };
template <class U> int vrC(const U*&) { return 4; }
// VOLREF r2: the brace element binds the caller's volatile object by reference (aliasing, write-through).
inline int* volatile ovVpw = &ovNi;
struct VRH { int value; bool same; VRH(int* volatile& r) : value(1), same(&r == &ovVpw) {} };
struct VRW { int value; VRW(int* volatile& r) : value(0) { r = nullptr; } };
struct VRD { int value; VRD(int* const& p) : value(4) {} };
struct VRF { int value; VRF(int*& p) : value(6) {} };
struct VRB2 { int value; VRB2(int*&) : value(1) {} VRB2(int* const volatile&) : value(2) {} };
}

namespace volptr {
inline int* const volatile ovCv = &ovNi;
struct HCV { int* const volatile pv = &ovNi; };
inline HCV hcv;
struct VCVKA { int value; VCVKA(int*) : value(1) {} VCVKA(volatile int*) : value(2) {} };
struct VCVKB
{
    int value;
    bool same;
    VCVKB(int*&) : value(1), same(false) {}
    VCVKB(int* const volatile& r)
        : value(2), same(&r == &ovCv || &r == &hcv.pv) {}
};
struct VCVKG
{
    int value;
    bool same;
    VCVKG(int* const volatile& r)
        : value(7), same(&r == &ovCv || &r == &hcv.pv) {}
};
struct VCVKX { int same; VCVKX(int* const volatile& r) : same(&r == &ovCv ? 1 : 2) {} };

struct VRKB
{
    int value;
    bool same;
    VRKB(int*&) : value(1), same(false) {}
    VRKB(int* const volatile& r)
        : value(2), same(&r == &ovVpo || &r == &hv.f) {}
};
struct VRKC
{
    int value;
    bool same;
    VRKC(int* volatile& r) : value(3), same(&r == &ovVpo || &r == &hv.f) { r = nullptr; }
};
struct VRKE
{
    int value;
    bool same;
    template <class U> VRKE(U* volatile& r)
        : value(5), same(&r == &ovVpo || &r == &hv.f) { r = nullptr; }
};
struct VRKG
{
    int value;
    bool same;
    VRKG(int* const volatile& r)
        : value(7), same(&r == &ovVpo || &r == &hv.f) {}
};
inline int VRCallF(int*) { return 11; }
inline int VRCallG(int* volatile& r)
{
    bool same = &r == &ovVpo || &r == &hv.f;
    r = nullptr;
    return same ? 12 : 0;
}
inline int VRCallK(int* const volatile& r)
{
    return (&r == &ovVpo || &r == &hv.f) ? 13 : 0;
}
// VOLCV2: the const volatile objects of the volptr::ovCv / hcv.pv pair, for the brace-call legs.
inline int VRCallCK(int* const volatile& r)
{
    return (&r == &ovCv || &r == &hcv.pv) ? 13 : 0;
}

// VOLCV3: a plain const pointer object keeps its binding through constructor and brace-call wrappers.
inline int* const ovPc = &ovNi;
struct HCP { int* const pc = &ovNi; };
inline HCP hcp;
struct VCPKB
{
    int value;
    bool same;
    VCPKB(int*&) : value(1), same(false) {}
    VCPKB(int* const& r) : value(2), same(&r == &ovPc || &r == &hcp.pc) {}
};
struct VCPKD
{
    int value;
    bool same;
    VCPKD(int* const& r) : value(4), same(&r == &ovPc || &r == &hcp.pc) {}
};
struct VCPKG
{
    int value;
    bool same;
    VCPKG(int* const volatile& r) : value(7), same(&r == &ovPc || &r == &hcp.pc) {}
};
// VOLCV4: a by-value pointer constructor takes a const pointer object's copy (no reference identity).
struct VDKA
{
    int value;
    VDKA(int*) : value(10) {}
};
inline int VCPCallA(int*) { return 10; }
inline int VCPCallD(int* const& r) { return (&r == &ovPc || &r == &hcp.pc) ? 41 : 40; }
inline int VCPCallG(int* const volatile& r) { return (&r == &ovPc || &r == &hcp.pc) ? 71 : 70; }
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

// VOLAMB2: depth-2 and depth-3 qualification ranking fixtures.
namespace volamb2 {
inline int** getVA2Base() { return nullptr; }
inline int* volatile* getVA2Q0() { return nullptr; }
struct VA2C0 { int value; VA2C0(int**) : value(31) {} VA2C0(int* volatile*) : value(32) {} };
inline int* const* getVA2Q1() { return nullptr; }
struct VA2C1 { int value; VA2C1(int**) : value(31) {} VA2C1(int* const*) : value(32) {} };
inline int* const volatile* getVA2Q2() { return nullptr; }
struct VA2C2 { int value; VA2C2(int**) : value(31) {} VA2C2(int* const volatile*) : value(32) {} };
inline volatile int** getVA2Q3() { return nullptr; }
struct VA2C3 { int value; VA2C3(int**) : value(31) {} VA2C3(volatile int**) : value(32) {} };
inline const int** getVA2Q4() { return nullptr; }
struct VA2C4 { int value; VA2C4(int**) : value(31) {} VA2C4(const int**) : value(32) {} };
inline const volatile int** getVA2Q5() { return nullptr; }
struct VA2C5 { int value; VA2C5(int**) : value(31) {} VA2C5(const volatile int**) : value(32) {} };
inline int*** getVA3Base() { return nullptr; }
inline int** volatile* getVA3Q0() { return nullptr; }
struct VA3C0 { int value; VA3C0(int***) : value(31) {} VA3C0(int** volatile*) : value(32) {} };
inline int** const* getVA3Q1() { return nullptr; }
struct VA3C1 { int value; VA3C1(int***) : value(31) {} VA3C1(int** const*) : value(32) {} };
inline int** const volatile* getVA3Q2() { return nullptr; }
struct VA3C2 { int value; VA3C2(int***) : value(31) {} VA3C2(int** const volatile*) : value(32) {} };
inline int* volatile** getVA3Q3() { return nullptr; }
struct VA3C3 { int value; VA3C3(int***) : value(31) {} VA3C3(int* volatile**) : value(32) {} };
inline int* const** getVA3Q4() { return nullptr; }
struct VA3C4 { int value; VA3C4(int***) : value(31) {} VA3C4(int* const**) : value(32) {} };
inline int* const volatile** getVA3Q5() { return nullptr; }
struct VA3C5 { int value; VA3C5(int***) : value(31) {} VA3C5(int* const volatile**) : value(32) {} };
inline volatile int*** getVA3Q6() { return nullptr; }
struct VA3C6 { int value; VA3C6(int***) : value(31) {} VA3C6(volatile int***) : value(32) {} };
inline const int*** getVA3Q7() { return nullptr; }
struct VA3C7 { int value; VA3C7(int***) : value(31) {} VA3C7(const int***) : value(32) {} };
inline const volatile int*** getVA3Q8() { return nullptr; }
struct VA3C8 { int value; VA3C8(int***) : value(31) {} VA3C8(const volatile int***) : value(32) {} };
inline int va2f0(int**) { return 31; }
inline int va2f0(int* volatile*) { return 32; }
struct VA2M0 { int select(int**) { return 31; } int select(int* volatile*) { return 32; } };
inline int va2f3(int**) { return 31; }
inline int va2f3(volatile int**) { return 32; }
struct VA2M3 { int select(int**) { return 31; } int select(volatile int**) { return 32; } };
inline int va3f0(int***) { return 31; }
inline int va3f0(int** volatile*) { return 32; }
struct VA3M0 { int select(int***) { return 31; } int select(int** volatile*) { return 32; } };
inline int va3f1(int***) { return 31; }
inline int va3f1(int** const*) { return 32; }
struct VA3M1 { int select(int***) { return 31; } int select(int** const*) { return 32; } };
inline int va3f2(int***) { return 31; }
inline int va3f2(int** const volatile*) { return 32; }
struct VA3M2 { int select(int***) { return 31; } int select(int** const volatile*) { return 32; } };
inline int va2amb(int* volatile*, int**) { return 41; }
inline int va2amb(int**, int* volatile*) { return 42; }
struct VA2AM { int va2amb(int* volatile*, int**) { return 41; } int va2amb(int**, int* volatile*) { return 42; } };
struct VA2AC { int value; VA2AC(int* volatile*, int**) : value(41) {} VA2AC(int**, int* volatile*) : value(42) {} };
inline int va3amb(int** volatile*, int***) { return 41; }
inline int va3amb(int***, int** volatile*) { return 42; }
struct VA3AM { int va3amb(int** volatile*, int***) { return 41; } int va3amb(int***, int** volatile*) { return 42; } };
struct VA3AC { int value; VA3AC(int** volatile*, int***) : value(41) {} VA3AC(int***, int** volatile*) : value(42) {} };
}

// VOLOBJ: a reference to a pointer object cannot bind a volatile pointer object unless it names volatile too.
namespace volptr {
inline int vobjX = 5;
inline int* vobjNp = &vobjX;
inline int* volatile vobjP = &vobjX;
inline int* const volatile vobjCP = &vobjX;
template <class U> int vobjT1(U*& r) { return 1; }
template <class U> int vobjT3(U* volatile& r) { return 6; }
template <class U> int vobjT4(U* const volatile& r) { return 7; }
int vobjN1(int*& r) { return 10; }
int vobjN3(int* volatile& r) { return 12; }
}

// VOLOBJ r2: a deduced whole-type reference (count 0) absorbs the volatile object (clang accepts);
// a call returning `int* volatile&` is the volatile pointer object (clang refuses a `U*&` bind).
namespace volptr {
template <class U> int vobjT6(U& r) { return 6; }
template <class T> int vobjT7(T&& r) { return 7; }
template <class U> int vobjT8(const U& r) { return 8; }
inline int* volatile& vobjRpv() { return vobjP; }
}

// VOLXV: a const pointer object, a pointer to a volatile pointee, and volatile / const xvalue and const-ref results.
namespace volptr {
inline int vxX = 5;
inline volatile int vxXV = 6;
inline int* const vxCo = &vxX;
inline volatile int* vxPv = &vxXV;
inline int* volatile&& vxRr() { return static_cast<int* volatile&&>(vobjP); }
inline int* volatile const& vxRcv() { return vobjP; }
inline int* const& vxRc() { return vxCo; }
int vxC1(int*& r) { return 41; }
int vxC2(int* const& r) { return 42; }
template <class U> int vxT2(U* const& r) { return 43; }
int vxPN1(int*& r) { return 44; }
int vxPN4(int* volatile& r) { return 45; }
int vxR2(int* const& r) { return 46; }
inline const int* const vxCCO = &vxX;
int vxA5(const int*& r) { return 47; }
}

namespace volpar {
inline int* const volatile* tempA3 = nullptr;
inline int* volatile* tempA5 = nullptr;
struct TempP3 { int value; TempP3(int* const volatile* source) : value(13) {} };
struct TempP5 { int value; TempP5(int* volatile* source) : value(15) {} };
struct TempP1 { int value; TempP1(int* const* source) : value(11) {} };
}

// TPLCV: a CFlat argument whose inner pointer level is const (`int* const*`, `const int* const*`) keeps that
// const in the template probe, so `U* const*&` deduces U as clang does. Values are clang's.
namespace tplcv {
inline int x = 5;
inline int* const cp = &x;
inline int* const* cpp = &cp;
inline const int* const cvpc = &x;
inline const int* const* cvpcp = &cvpc;
inline int* const*& rcpp() { return cpp; }
template <class U> int t1(U* const*& r) { return **r; }
template <class U> int t4(U* const* const& r) { return **r; }
template <class U> int t3(const U* const*& r) { return **r; }
template <class U> int t5(U* const* r) { return **r; }
}

namespace tdconst {
inline int value = 9;
inline int* const globalCp = &value;
inline int* const volatile globalCvCp = &value;
inline const int globalCi = 9;
struct S { int value = 9; operator int() const { return value; } };
inline const S globalCs{};
struct Holder {
    int* const cp;
    int* const volatile cvcp;
    const int ci;
    const S cs;
    Holder() : cp(&value), cvcp(&value), ci(9), cs{} {}
};
inline Holder holder;
template<class U> int rd(U& r) {
    using V = std::remove_cv_t<U>;
    if constexpr (std::is_pointer_v<V>) return *r;
    else if constexpr (std::is_convertible_v<U, int>) return static_cast<int>(r);
    else return r.value;
}
template<class U> int rd_const(const U& r) {
    using V = std::remove_cv_t<U>;
    if constexpr (std::is_pointer_v<V>) return *r;
    else if constexpr (std::is_convertible_v<U, int>) return static_cast<int>(r);
    else return r.value;
}
template<class U> int rd_forward(U&& r) {
    using V = std::remove_cv_t<std::remove_reference_t<U>>;
    if constexpr (std::is_pointer_v<V>) return *r;
    else if constexpr (std::is_convertible_v<V, int>) return static_cast<int>(r);
    else return r.value;
}
template<class U> int rd_pointer(U* r) {
    using V = std::remove_cv_t<U>;
    if constexpr (std::is_pointer_v<V>) return **r;
    else if constexpr (std::is_convertible_v<V, int>) return static_cast<int>(*r);
    else return (*r).value;
}
template<class U> int wt(U& r) { r = nullptr; return 1; }
struct Reader {
    template<class U> int rd(U& r) { return tdconst::rd(r); }
    template<class U> int wt(U& r) { r = nullptr; return 2; }
};
inline Reader reader;
struct CtorType { int value; template<class U> CtorType(U& r) : value(std::is_const_v<U> ? 9 : 8) {} };
inline int* const& globalCpRef() { return globalCp; }
}

namespace tdconst2 {
inline int value = 10;
inline int* globalP = &value;
inline int* const globalCp = &value;
inline int* volatile globalVp = &value;
inline int* const volatile globalCvCp = &value;
struct Holder {
    int* p;
    int* const cp;
    int* volatile vp;
    int* const volatile cvcp;
    Holder() : p(&value), cp(&value), vp(&value), cvcp(&value) {}
};
inline Holder holder;
template<class U> int mixed(U&) { return 10; }
inline int mixed(int*&) { return 20; }
template<class U> int constRef(U&) { return 10; }
inline int constRef(int* const&) { return 20; }
struct MixedMember {
    template<class U> int mixed(U&) { return 10; }
    int mixed(int*&) { return 20; }
};
inline MixedMember mixedMember;
inline int two(int*&) { return 10; }
inline int two(int* const&) { return 20; }
template<class U> int mixedWrite(U& r) { r = nullptr; return 10; }
inline int mixedWrite(int*& r) { r = nullptr; return 20; }
inline int single(int*&) { return 30; }
}

// REFCV: a reference to a pointer object binds the cv of the object, and the less cv-qualified binding wins.
namespace refcv {
inline int value = 9;
inline int* gp = &value;
inline int* const cp = &value;
inline int* volatile vp = &value;
inline int* const volatile cvp = &value;
template<class U> int rvol(U&) { return 10; }
inline int rvol(int* volatile&) { return 20; }
inline int nvol(int*&) { return 1; }
inline int nvol(int* const volatile&) { return 3; }
inline int ccv(int* const&) { return 1; }
inline int ccv(int* const volatile&) { return 2; }
inline int amb(int* const&) { return 1; }
inline int amb(int* volatile&) { return 2; }
inline int pv(const int*&) { return 1; }
inline int pv(int* const&) { return 2; }
inline int vr(int*) { return 1; }
inline int vr(int* volatile&) { return 2; }
inline int vq(volatile int*&) { return 1; }
inline int vq(int* const&) { return 2; }
inline int vq1(volatile int*&) { return 1; }
// REFCV2: a non-viable C++ reference candidate drops out of a set; a lone volatile& pointee refuses a plain T*.
inline int** volatile vpp = &gp;
inline int** const cgpp = &gp;
inline volatile int vval = 9;
inline volatile int* vgp = &vval;
inline int dd(int** const&) { return 1; }
inline int dd(int** volatile&) { return 2; }
inline int de(int**&) { return 1; }
inline int de(int** const volatile&) { return 2; }
struct RefcvM { int f(int*&) { return 1; } int f(int* volatile&) { return 2; } };
struct RefcvM2 { int f(int* volatile&) { return 2; } int f(int*&) { return 1; } };
inline RefcvM rm;
inline RefcvM2 rm2;
struct RefcvM7 { int f(volatile int*&) { return 1; } int f(int* const&) { return 2; } };
inline RefcvM7 m7;
// M2CV: a const pointer object drops the non-viable `int* volatile&` candidate; both spelling orders agree with clang.
struct M2cvA { int f(int* volatile&) { return 1; } int f(int* const volatile&) { return 2; } };
struct M2cvB { int f(int* const volatile&) { return 2; } int f(int* volatile&) { return 1; } };
inline M2cvA m2cvA;
inline M2cvB m2cvB;
inline int m2cvFree(int* volatile&) { return 1; }
inline int m2cvFree(int* const volatile&) { return 2; }
}
