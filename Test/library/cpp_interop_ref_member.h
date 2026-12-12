#pragma once

#include <cstddef>

/*
 * M97 - C++ REFERENCE data members. Itanium lays a reference member out exactly as a pointer,
 * so cflat binds one as `T*`: reading the field yields the pointer, `*obj.r` the referent.
 * A store to the field would reseat the reference, which C++ cannot express, so it is refused.
 */
namespace cppref {

struct Val { int a; int b; int sum() const { return a + b; } };

struct RefHolder {
    int& r;
    explicit RefHolder(int& x) : r(x) {}
    int& ir() { return r; }
    int get() const { return r; }
    void set(int v) { r = v; }
};

inline RefHolder make_ref(int& x) { return RefHolder(x); }
inline int take_ref(RefHolder h) { return h.get(); }

struct ClassRef {
    Val& v;
    explicit ClassRef(Val& x) : v(x) {}
    int sum() const { return v.sum(); }
};

struct ConstRef {
    const int& r;
    explicit ConstRef(const int& x) : r(x) {}
    int get() const { return r; }
};

struct RvalRef {
    int&& r;
    explicit RvalRef(int&& x) : r(static_cast<int&&>(x)) {}
    int get() const { return r; }
};

struct PtrRef {
    int*& p;
    explicit PtrRef(int*& x) : p(x) {}
    int get() const { return *p; }
};

// Aggregate-only reference members for designated and positional brace initialization.
struct BraceConstRef { const int& r; };
struct BraceRvalRef { int&& r; };
inline int refctxCallKind = 0;
inline const int* refctxLastConstReferent = nullptr;
inline void refctx_reset_call() {
    refctxCallKind = 0;
    refctxLastConstReferent = nullptr;
}
inline int refctx_call_kind() { return refctxCallKind; }
inline int refctx_last_const_referent() {
    return refctxLastConstReferent == nullptr ? -1 : *refctxLastConstReferent;
}
inline int refctx_const_byval(BraceConstRef value) {
    refctxCallKind = 1;
    refctxLastConstReferent = &value.r;
    return value.r;
}
inline int refctx_const_byconst(const BraceConstRef& value) {
    refctxCallKind = 2;
    refctxLastConstReferent = &value.r;
    return value.r;
}
inline int refctx_rval_byval(BraceRvalRef value) {
    refctxCallKind = 3;
    value.r = 9;
    return value.r;
}
inline int refctx_rval_byconst(const BraceRvalRef& value) {
    refctxCallKind = 4;
    return value.r;
}
struct FunctionRef {
    int (&f)(int);
    int v;
    int call(int x) const { return f(x); }
};
inline int ref_member_cpp_fn(int x) { return x + 1000; }
inline int (&ref_member_fn_ref)(int) = ref_member_cpp_fn;
inline int (&ref_member_fn_ref_get())(int) { return ref_member_cpp_fn; }
struct FunctionRefDerived : FunctionRef { int w; };
extern "C" inline int ref_member_c_fn(int x) { return x + 2000; }
struct PointerAgg { int* p; int value; };
struct FunctionPointerAgg { int (*f)(int); int value; };
struct NullptrAgg { std::nullptr_t p; int value; };
struct TextPointerAgg { const char* text; void* raw; int value; int code; };
struct RefTextPointerAgg { int& ref; const char* text; void* raw; int value; };
struct NestedPointerAgg { TextPointerAgg inner; int tail; };
inline int null_pick(void*) { return 11; }
inline int null_pick(std::nullptr_t) { return 22; }
inline int pointer_pick(int*) { return 51; }
inline int pointer_pick(std::nullptr_t) { return 52; }
inline int function_pick(int (*)(int)) { return 31; }
inline int function_pick(std::nullptr_t) { return 32; }
inline int read_text(TextPointerAgg value) {
    return value.text[0] + (value.raw == nullptr ? 10 : 0) + value.value + value.code;
}
inline int read_nested(NestedPointerAgg value) { return read_text(value.inner) + value.tail; }
inline int refmemLifetimeCtors = 0;
inline int refmemLifetimeCopies = 0;
inline int refmemLifetimeMoves = 0;
inline int refmemLifetimeDtors = 0;
struct RefMemLifetimeValue {
    int v;
    explicit RefMemLifetimeValue(int value) : v(value) { ++refmemLifetimeCtors; }
    RefMemLifetimeValue(const RefMemLifetimeValue& other) : v(other.v) { ++refmemLifetimeCopies; }
    RefMemLifetimeValue(RefMemLifetimeValue&& other) : v(other.v) { ++refmemLifetimeMoves; }
    ~RefMemLifetimeValue() { ++refmemLifetimeDtors; }
};
struct RefMemLifetimeConstRef { const RefMemLifetimeValue& c; };
struct RefMemLifetimeRvalueRef { RefMemLifetimeValue&& c; };
inline void reset_refmem_lifetime_counts() {
    refmemLifetimeCtors = refmemLifetimeCopies = refmemLifetimeMoves = refmemLifetimeDtors = 0;
}
inline int refmem_lifetime_ctor_count() { return refmemLifetimeCtors; }
inline int refmem_lifetime_copy_count() { return refmemLifetimeCopies; }
inline int refmem_lifetime_move_count() { return refmemLifetimeMoves; }
inline int refmem_lifetime_dtor_count() { return refmemLifetimeDtors; }
struct BraceRefInner { int& r; int v; double d; };
inline int refctx_mut_byval(BraceRefInner value) { refctxCallKind = 5; value.r = 9; return value.v; }
inline int refctx_mut_byconst(const BraceRefInner& value) { refctxCallKind = 6; return value.r + value.v; }
struct BraceRefOuter { BraceRefInner m; int k; };
struct BraceRefDeep { BraceRefOuter o; };
struct BraceAggNestedRefBase { BraceRefOuter nested; int baseTail; };
struct BraceAggNestedRefDerived : BraceAggNestedRefBase { int derivedTail; };
struct BraceAggNestedPair { int a; int b; };
struct BraceAggObjectInner { int x; BraceAggNestedPair pair; };
struct BraceAggObjectBase { BraceAggObjectInner inner; int& r; };
struct BraceAggObjectDerived : BraceAggObjectBase { int tail; };

inline int refbaseOrderSequence = 0;
inline int refbaseOrderValues[8] = {};
inline void reset_refbase_order() { refbaseOrderSequence = 0; }
inline int refbase_order_value(int value) {
    refbaseOrderValues[refbaseOrderSequence++] = value;
    return value;
}
inline int refbase_order() {
    int result = 0;
    for (int i = 0; i < refbaseOrderSequence; ++i)
        result = result * 10 + refbaseOrderValues[i];
    return result;
}
struct BraceOrderLeaf { int value; };
struct BraceOrderInner { int first; BraceOrderLeaf nested; int last; };
struct BraceOrderOuter { BraceOrderInner inner; int tail; };

// A reference member in a BASE class: this pair goes down the flattened field walk instead.
struct RefBase {
    int& r;
    explicit RefBase(int& x) : r(x) {}
    int base_get() const { return r; }
};
struct RefDerived : RefBase {
    int extra;
    RefDerived(int& x, int e) : RefBase(x), extra(e) {}
    int total() const { return r + extra; }
};

struct BraceAggRefBase { int& r; };
struct BraceAggRefDerived : BraceAggRefBase { int v; };
struct BraceAggConstRefBase { const int& r; };
struct BraceAggConstRefDerived : BraceAggConstRefBase { int v; };
struct BraceAggRefMid : BraceAggRefBase { int m; };
struct BraceAggRefDeep : BraceAggRefMid { int d; };
struct BraceAggMixedBase { int& r; int b; };
struct BraceAggMixedDerived : BraceAggMixedBase { int d; };
struct BraceAggEmptyBase {};
struct BraceAggEmptyDerived : BraceAggEmptyBase { int& r; int v; };
struct BraceAggD12RefBase { int& r; };
struct BraceAggD12ValueBase { int a; int b; };
struct BraceAggD12 : BraceAggD12RefBase, BraceAggD12ValueBase { int& s; };
struct BraceAggDMRefValueBase { int& r; int a; };
struct BraceAggDMRefBase { int& s; };
struct BraceAggDM : BraceAggDMRefValueBase, BraceAggDMRefBase { int v; };

template <class T>
struct TRef {
    T& t;
    explicit TRef(T& x) : t(x) {}
    T get() const { return t; }
    void set(T v) { t = v; }
};

// Ground truth for the layout legs: the C++ side's own sizeof.
inline int size_ref_holder()  { return (int)sizeof(RefHolder); }
inline int size_ref_derived() { return (int)sizeof(RefDerived); }
inline int size_tref_int()    { return (int)sizeof(TRef<int>); }

// A static member template named through an object (`host.tf<int>`) is a plain function value.
struct StaticTmplHost { template <class X> static int tf(int x) { return x + 4000; } };
inline StaticTmplHost static_tmpl_host;

}

// REFESC: a C++ aggregate with a reference member, built and passed by C++ calls.
namespace refescr3 {
struct Ref { int& r; int v; };
inline Ref mk(int& x) { return Ref{ x, 1 }; }
inline Ref pass(Ref v) { return v; }
struct Big { int& r; long a; long b; };
inline Big mkb(int& x) { return Big{ x, 1, 2 }; }
inline Big passb(Big v) { return v; }
}

// REFFN2: function-reference members bound from a function template specialization and
// from a ternary over named functions (namespace-qualified, runtime and constant selects).
namespace reffn2q
{
template <class T> int tf(T x) { return static_cast<int>(x) + 7000; }
inline int f1(int x) { return x + 100; }
inline int g1(int x) { return x + 200; }
}

struct Reffn2FR { int (&f)(int); int v; int call(int x) const { return f(x); } };
struct Reffn2Nest { Reffn2FR inner; int tail; };

struct Reffn2IR { int& r; int v; };
inline int reffn2_is_tf(const Reffn2FR& r) { return &r.f == &reffn2q::tf<int> ? 1 : 0; }
inline int reffn2_is_f1(const Reffn2FR& r) { return &r.f == &reffn2q::f1 ? 1 : 0; }
inline int reffn2_is_g1(const Reffn2FR& r) { return &r.f == &reffn2q::g1 ? 1 : 0; }

// FNREFARG: a named function (CFlat or C++, plain, namespaced, overloaded, noexcept) passed to an
// `int (&)(int)` parameter of a free function or member function.
namespace fnrefarg
{
inline int cpp_f(int x) { return x + 100; }
inline int cpp_ne(int x) noexcept { return x + 400; }
inline int ovl(int x) { return x + 300; }
inline int ovl(double x) { return 9; }
inline int take(int (&g)(int), int x) { return g(x); }
inline int take_noexc(int (&g)(int) noexcept, int x) { return g(x); }
inline int take_ovl(int (&g)(int), int x) { return g(x) + 1000; }
inline int take_ovl(double x) { return 7; }
struct Holder { int base; int call(int (&g)(int), int x) const { return g(x) + base; } };
inline int takerr(int (&&g)(int), int x) { return g(x); }
inline int (&getr())(int) { return cpp_f; }
inline int (*fnrefarg_fp)(int) = cpp_f;
inline int (*&fnrefarg_fpr)(int) = fnrefarg_fp;
inline int (*&getpr())(int) { return fnrefarg_fp; }
namespace ns
{
inline int nf(int x) { return x + 500; }
inline int take_ns(int (&g)(int), int x) { return g(x); }
}
}

// REFDIAG: a counting class member inside a C++ aggregate, built by `new T{ prvalue, 2 }`.
namespace refdiagq
{
inline int trCtors = 0;
inline int trMoves = 0;
inline int trDtors = 0;
struct Tr
{
    int v;
    Tr(int x) : v(x) { ++trCtors; }
    Tr(const Tr& o) : v(o.v) { ++trCtors; }
    Tr(Tr&& o) : v(o.v) { ++trMoves; }
    ~Tr() { ++trDtors; }
};
struct Ags { Tr t; int k; };
inline void tr_reset() { trCtors = 0; trMoves = 0; trDtors = 0; }
inline int tr_ctors() { return trCtors; }
inline int tr_moves() { return trMoves; }
inline int tr_dtors() { return trDtors; }
}

// AGSMOVE (301720-301739): C++20 paren-aggregate elements build their class members in place.
namespace agsmoveq
{
inline int seq = 0;
struct Ags2 { refdiagq::Tr a; refdiagq::Tr b; };
struct Out { refdiagq::Ags a; int z; };
struct Dm { refdiagq::Tr t; int k = 9; };
inline int f() { seq = seq * 10 + 2; return 3; }
inline int g() { seq = seq * 10 + 3; return 4; }
inline void reset() { seq = 0; refdiagq::tr_reset(); }
inline int order() { return seq; }
// A construction sibling runs its constructor in element order ([dcl.init.aggr]).
struct Lg { int v; Lg(int i) : v(i) { seq = seq * 10 + i; } Lg(const Lg& o) : v(o.v) {} Lg(Lg&& o) : v(o.v) {} ~Lg() {} };
struct Conv { int x; Conv(int v) : x(v) { seq = seq * 10 + v; } operator int() const { return x * 10; } };
struct AgC { Lg a; int b; };
struct AgC2 { int b; Lg a; };
}

// REFDIAG: brace elision (`{ 1, 2, 5 }`) gives one element per scalar, so the int& member is element 3.
struct RefdiagIn { int a; int b; };
struct RefdiagOE { RefdiagIn in; int& r; int z; };
// Two reference members after a class member: the wrapper's leaf index drifts past `in`.
struct RefdiagOE6 { RefdiagIn in; int& r; int& s; int t = 0; };
struct RefdiagOE8 { RefdiagIn in; RefdiagIn in2; int& r; int& s; int& q; int t = 0; int u = 0; };

// NEWEMPTY (301570-301589): empty-brace new and local forms on C++ aggregates and classes.
namespace newempty {
inline int ctorCount = 0;
struct In { int a; int b; };
struct CtorD { int a; int b; CtorD() : a(7), b(8) { ++ctorCount; } };
struct ZeroD { int a; int b; ZeroD() = default; };
struct OnlyN { int a; OnlyN(int x) : a(x) {} };
inline int ctors() { return ctorCount; }
}

// FNREFCTOR: a constructor taking `int (&)(int)` / `int (&&)(int)` binds a named function, a stored C++ function
// reference or a C++ call returning one (paren, temp, new and brace forms); a function-pointer value is refused.
namespace fnrefctor
{
inline int f1(int x) { return x + 100; }
inline int g1(int x) { return x + 200; }
inline int (&getr())(int) { return f1; }
inline int (*fp1)(int) = f1;
inline int (*&fpr1)(int) = fp1;
inline int (&gref)(int) = g1;
struct CA { int v; CA(int (&g)(int)) : v(g(3)) {} };
struct CB { int v; CB(int (&g)(int), int x) : v(g(x)) {} };
struct CC { int (&f)(int); int v; CC(int (&g)(int)) : f(g), v(g(4)) {} };
struct CD { int v; CD(int (&&g)(int)) : v(g(5)) {} };
struct CE { int v; CE(int (&g)(int)) : v(g(6)) {} CE(int x) : v(x) {} };
// A reference to a function POINTER in a brace element stays a pointer value (FNREFCTOR r2).
struct AP { int (*p)(int); int k; };
struct HR { int (*&pr)(int); };
inline HR ghr{ fp1 };
inline AP gap{ g1, 1 };
inline int (*&getpr())(int) { return fp1; }
inline int ap(const AP& a) { return a.p(3) * 10 + a.k; }
inline int takep(int (*p)(int)) { return p(3); }
inline int taker(int (&r)(int)) { return r(3); }
// APGARF: a function-reference member at offset zero of a C++ global; its read must not load code bytes.
struct ARF { int (&f)(int); int k; };
inline ARF gar{ f1, 1 };
// APGARF r3: an object-reference global (not a function reference) for the write-through leg.
inline int gobjint = 5;
inline int& gobjref = gobjint;
// A function-reference member at a non-zero offset of a C++ global is a stored function reference (FNREFCTOR r3).
struct AR2 { int k; int (&f)(int); };
inline AR2 gar2{ 1, g1 };
struct HR2 { int k; int (*&pr)(int); };
inline HR2 ghr2{ 1, fp1 };
// Nested, zero-offset nested, array-element and class-member function references of a C++ global (FNREFCTOR r4).
struct IN { int k; int (&f)(int); };
struct OUT { long long a; IN in; };
inline OUT gout{ 1, { 2, g1 } };
struct IN0 { int (&f)(int); };
struct OUT0 { IN0 in; };
inline OUT0 gout0{ { g1 } };
inline AR2 garr[2]{ { 1, f1 }, { 2, g1 } };
struct CH { char c; CC m; };
inline CH gch{ 'x', CC(g1) };
struct HRR { int k; int (&&f)(int); };
inline HRR ghrr{ 1, g1 };
struct VB { int (&f)(int); };
struct DV : virtual VB { int k; DV() : VB{ g1 }, k(1) {} };
inline DV gdv;
struct AN { int k; struct { int (&f)(int); } s; };
inline AN gan{ 1, { g1 } };
// Function-reference members of prvalue objects (FNREFMEM r4).
inline IN mkin() { return { 2, g1 }; }
inline AN mkan() { return gan; }
}
extern "C" { inline int (*fnrefctor_cgp)(int) = fnrefctor::g1; }
