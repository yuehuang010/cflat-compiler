#pragma once
#include <initializer_list>

// Imported macro constants are C++ prvalues; the enum and brace shapes are constants in C++.
#define T98_N5 5
#define T98_SMALL 5
#define T98_BIG 70000
#define T98_UMAX 4294967295U
#define T98_ULLMAX 18446744073709551615ULL
#define T98_CH 'A'

enum { T98_ANON_VALUE = 17 };
using T98AnonEnum = decltype(T98_ANON_VALUE);
#define T98_ANON_MACRO T98_ANON_VALUE
namespace cpi_t98 {
template <class T> inline int macroAnonCvFwd(T&&) {
    return __is_same(T, T98AnonEnum&) ? 21
        : (__is_same(T, const T98AnonEnum&) ? 23
        : (__is_same(T, T98AnonEnum) ? 22 : 29));
}
template <class T> inline int macroAnonRef(T&) {
    return __is_same(T, T98AnonEnum) ? 11
        : (__is_same(T, const T98AnonEnum) ? 12 : 19);
}
struct MacroAnonRefCtor {
    int n;
    MacroAnonRefCtor(T98AnonEnum&) : n(51) {}
    MacroAnonRefCtor(const T98AnonEnum&) : n(52) {}
};
struct MacroAnonValueCtor {
    int n;
    MacroAnonValueCtor(T98AnonEnum) : n(61) {}
    MacroAnonValueCtor(int) : n(69) {}
};
struct MacroAnonHolder {
    T98AnonEnum a;
    MacroAnonHolder(T98AnonEnum value) : a(value) {}
};
}
enum T98NamedEnum { T98_NAMED_VALUE = 19 };
#define T98_NAMED_MACRO T98_NAMED_VALUE
#define T98_BOOL_MACRO true

namespace cpi_t98 {
enum Color { Red = 1, Green = 2 };
inline namespace t98_v1 { enum InlineEnum { InlineValue = 18 }; }
inline int ov(int& v) { return 100 + v; }
inline int ov(int&& v) { return 200 + v; }
inline int iref(int& v) { return v + 10; }
inline int irr(int&& v) { return v + 40; }
inline int cref(const int& v) { return v + 1; }
template <class T> int fwd(T&& v) { return __is_lvalue_reference(T) ? 80 + (int)v : 90 + (int)v; }
inline int commaCounter = 0;
inline int commaBump() { return ++commaCounter; }
inline int commaPick(int& v) { return 100 + v; }
inline int commaPick(int&& v) { return 200 + v; }
inline int commaCount() { return commaCounter; }
inline int derefCell = 40;
inline int* derefPointer = &derefCell;
// Shaped like std::vector: an initializer_list constructor over the element type.
struct Shorts {
    int n; int first;
    Shorts(std::initializer_list<short> l) : n((int)l.size()), first(*l.begin()) {}
};
struct Ints {
    int n; int first;
    Ints(std::initializer_list<int> l) : n((int)l.size()), first(*l.begin()) {}
};
// Overloads keyed on the constant's own type: int 11, unsigned long long 22, char 33, Color 44.
struct Pick {
    int n;
    Pick(int) : n(11) {}
    Pick(unsigned long long) : n(22) {}
    Pick(char) : n(33) {}
    Pick(Color) : n(44) {}
};
struct MacroAnonPick {
    int n;
    MacroAnonPick(T98AnonEnum) : n(71) {}
    MacroAnonPick(int) : n(72) {}
};
struct MacroInlinePick {
    int n;
    MacroInlinePick(InlineEnum) : n(73) {}
    MacroInlinePick(int) : n(74) {}
};
struct MacroNamedPick {
    int n;
    MacroNamedPick(T98NamedEnum) : n(75) {}
    MacroNamedPick(int) : n(76) {}
};
struct MacroBoolPick {
    int n;
    MacroBoolPick(bool) : n(77) {}
    MacroBoolPick(int) : n(78) {}
};
struct MacroAnonBox {
    int n;
    MacroAnonBox(std::initializer_list<T98AnonEnum> values) : n((int)*values.begin()) {}
};
struct MacroInlineBox {
    int n;
    MacroInlineBox(std::initializer_list<InlineEnum> values) : n((int)*values.begin()) {}
};
inline int macroTypePick(T98AnonEnum) { return 81; }
inline int macroTypePick(InlineEnum) { return 82; }
inline int macroTypePick(T98NamedEnum) { return 83; }
inline int macroTypePick(bool) { return 84; }
inline int macroTypePick(int) { return 85; }
template <class T> inline int macroTypeTemplate(T) {
    return __is_same(T, T98NamedEnum) ? 1 : (__is_same(T, int) ? 2 : 3);
}
// An unnamed-enum enumerator is a prvalue of the enum: T&& deduces T98AnonEnum (22).
template <class T> inline int macroAnonFwd(T&&) {
    return __is_same(T, T98AnonEnum&) ? 21 : (__is_same(T, T98AnonEnum) ? 22 : 29);
}
// A namespaced unnamed enum: its enumerator keeps the enum type in a brace list (clang 31).
enum { NsAnonValue = 23 };
using NsAnonEnum = decltype(NsAnonValue);
template <class T> inline int nsMacroAnonCvFwd(T&&) {
    return __is_same(T, NsAnonEnum&) ? 21
        : (__is_same(T, const NsAnonEnum&) ? 23
        : (__is_same(T, NsAnonEnum) ? 22 : 29));
}
template <class T> inline int nsMacroAnonRef(T&) {
    return __is_same(T, NsAnonEnum) ? 11
        : (__is_same(T, const NsAnonEnum) ? 12 : 19);
}
struct NsAnonRefCtor {
    int n;
    NsAnonRefCtor(NsAnonEnum&) : n(51) {}
    NsAnonRefCtor(const NsAnonEnum&) : n(52) {}
};
struct NsAnonPick {
    int n;
    NsAnonPick(NsAnonEnum) : n(31) {}
    NsAnonPick(int) : n(30) {}
};
// ANONENUM I1: by-value overloads on a later unnamed enum are internal in clang; they link
// through the decl-keyed static-inline thunk (no $_N name crosses the TU boundary).
inline int nsMacroTypePick(NsAnonEnum) { return 81; }
inline int nsMacroTypePick(int) { return 85; }
enum { T98_AE_B = 2 };
using T98AnonB = decltype(T98_AE_B);
enum { T98_AE_C = 7 };
inline int anonPick(T98AnonEnum) { return 1; }
inline int anonPick(T98AnonB) { return 2; }
inline int anonPick(int) { return 3; }
inline int anonPc(decltype(T98_AE_C)) { return 41; }
inline int anonPc(int) { return 42; }
struct T98AnonMeth {
    int m(T98AnonEnum) { return 1; } int m(T98AnonB) { return 2; } int m(int) { return 3; }
    static int sm(T98AnonB) { return 7; } static int sm(int) { return 8; }
};
struct T98AnonOnly { int only(T98AnonB) { return 9; } static int sonly(T98AnonB) { return 10; } };
template <class T> struct T98AnonTmpl {
    int m(T98AnonEnum) { return 1; } int m(T98AnonB) { return 2; } int m(int) { return 3; }
};
// ANONVIRT: virtual overloads on unnamed enums pick by the enum type; a derived override wins.
struct T98AnonVBase {
    virtual ~T98AnonVBase() {}
    virtual int vm(T98AnonEnum) { return 8; } virtual int vm(T98AnonB) { return 9; }
    virtual int vi(int) { return 1; } virtual int vi(T98AnonEnum) { return 2; }
};
struct T98AnonVDer : T98AnonVBase {
    int vm(T98AnonEnum) override { return 18; } int vm(T98AnonB) override { return 19; }
};
struct T98AnonVHold { T98AnonEnum a; };
// ANONVIRT round 2: pure virtuals (no body) on unnamed enums keep the enum identity too.
struct T98AnonAbs {
    virtual ~T98AnonAbs() {}
    virtual int pv(T98AnonEnum) = 0; virtual int pv(T98AnonB) = 0;
};
struct T98AnonAbsImpl : T98AnonAbs {
    int pv(T98AnonEnum) override { return 11; } int pv(T98AnonB) override { return 12; }
};
template <class T> struct T98AnonVTemplate {
    virtual ~T98AnonVTemplate() {}
    virtual int tv(T98AnonEnum) { return 21; } virtual int tv(T98AnonB) { return 22; }
};
struct T98AnonVTemplateDer : T98AnonVTemplate<int> {
    int tv(T98AnonEnum) override { return 23; }
};
// ANONOVR: a [cpp] override of an unnamed-enum parameter, result and pointer parameter is spelled
// decltype(enumerator) in the generated C++ (the canonical spelling is not C++).
enum { T98_OV_X = 1, T98_OV_Y = 2 }; using T98OvEnum = decltype(T98_OV_X);
struct T98OvBase {
    virtual ~T98OvBase() {}
    virtual int ov(T98AnonB) { return 91; } virtual int ov(int) { return 93; }
    virtual T98OvEnum rt(int) { return T98_OV_X; }
    virtual int qp(T98AnonB*) { return 5; }
    virtual int nm(T98NamedEnum) { return 6; }
};
// WINENUM: a fixed-underlying enum argument is a promotion to its underlying type, never
// identity (clang in MSVC mode fixes every unscoped enum at int). Int-first order failed on master.
enum T98FixedEnum : int { T98_FIXED_VALUE = 27 };
enum : int { T98_FIXED_ANON = 28 };
using T98FixedAnon = decltype(T98_FIXED_ANON);
enum T98FixedBool : bool { T98_FIXED_BOOL = true };
enum T98FixedShort : short { T98_FIXED_SHORT = 29 };
inline int fixedTypePick(T98FixedAnon) { return 90; }
inline int fixedTypePick(int) { return 91; }
inline int fixedTypePick(T98FixedEnum) { return 92; }
inline int fixedBoolPick(bool) { return 93; }
inline int fixedBoolPick(T98FixedBool) { return 94; }
inline int fixedShortPick(short) { return 95; }
inline int fixedShortPick(int) { return 96; }
inline int fixedRefPick(int) { return 97; }
inline int fixedRefPick(const T98FixedEnum&) { return 98; }
inline int fixedCrefPick(const int&) { return 51; }
inline int fixedCrefPick(T98FixedEnum) { return 52; }
inline int fixedCrefPair(const int&) { return 53; }
inline int fixedCrefPair(const T98FixedEnum&) { return 54; }
inline int fixedRvalPick(int&&) { return 55; }
inline int fixedRvalPick(T98FixedEnum&&) { return 56; }
// A const int& constructor set is lowered through a ranked brace wrapper (enum spelled by name).
struct FixedCrefPick {
    int n;
    FixedCrefPick(const int&) : n(57) {}
    FixedCrefPick(T98FixedEnum) : n(58) {}
};
struct FixedPick {
    int n;
    FixedPick(int) : n(61) {}
    FixedPick(T98FixedEnum) : n(62) {}
    int m(int) { return 63; }
    int m(T98FixedEnum) { return 64; }
};
// BVALUE B2: an unnamed enum's enumerator that fits int is int (C and C++ agree), so ov(int) wins;
// beside a past-INT_MAX enumerator the enum is unsigned and ov(unsigned) wins (clang 1 / 2).
enum { T98_B2_NARROW = 5 };
enum { T98_B2_WIDE = 5, T98_B2_WIDE_BIG = 0x80000000u };
inline int b2Pick(int) { return 1; }
inline int b2Pick(unsigned) { return 2; }
inline int macroTypePick2(T98NamedEnum, int) { return 12; }
inline int macroTypePick2(int, int) { return 13; }
inline int macroCommaId(int x) { return x; }
struct Ulongs {
    unsigned long long n;
    Ulongs(std::initializer_list<unsigned long long> l) : n(*l.begin()) {}
};
}

#define T98_FIXED_MACRO cpi_t98::T98_FIXED_VALUE
#define T98_INLINE_MACRO cpi_t98::InlineValue
#define T98_DEREF (*cpi_t98::derefPointer)

// EMPTYENUM: enums with no enumerators (and an enum of a class template instantiation) reached
// only through a typedef or decltype must import as types.
namespace cpi_t98 {
inline enum {} t98EmptyEnumVar;
using T98EmptyEnumAlias = decltype(t98EmptyEnumVar);
struct T98EmptyEnumBase
{
    virtual ~T98EmptyEnumBase() {}
    virtual int ev(T98EmptyEnumAlias) { return 60; }
};
inline int t98CallEmpty(T98EmptyEnumBase& b) { return b.ev(t98EmptyEnumVar); }
inline T98EmptyEnumAlias t98EmptyEnumValue() { return t98EmptyEnumVar; }
template <class T> struct T98EmptyTmpl { enum { TX = 5 }; };
using T98EmptyTmplX = decltype(T98EmptyTmpl<int>::TX);
inline int t98EmptyTmplCall(T98EmptyTmplX e) { return 100 + e; }
inline T98EmptyTmplX t98EmptyTmplValue() { return T98EmptyTmpl<int>::TX; }
}
// ANONINT: an int into an unaliased unnamed-enum overload pair picks the int one (clang 42), the
// enumerator the enum one (41), declared in either order and namespaced too.
namespace cpi_t98 {
enum { T98_AI_R = 5 };
inline int anonPr(int) { return 42; }
inline int anonPr(decltype(T98_AI_R)) { return 41; }
namespace ai {
enum { T98_AI_N = 9 };
inline int pn(decltype(T98_AI_N)) { return 41; }
inline int pn(int) { return 42; }
}
}
// COMMALV: a comma argument's double / class / pointer last operand is the same object, same category.
namespace cpi_t98 {
namespace cl {
struct K {
    int v;
    static inline int copies = 0;
    static inline int moves = 0;
    K(int v) : v(v) {}
    K(const K& o) : v(o.v) { ++copies; }
    K(K&& o) : v(o.v) { ++moves; }
};
struct KR { int v; KR(const K& k) : v(k.v + 100) {} };
struct M { int kval(K k) { return k.v + 200; } };
template <class T> struct Cat { static constexpr int v = 22; };
template <class T> struct Cat<T&> { static constexpr int v = 21; };
template <class T> struct Cat<const T&> { static constexpr int v = 23; };
template <class T> inline int fwd(T&&) { return Cat<T>::v; }
inline void reset() { K::copies = 0; K::moves = 0; }
inline int counts() { return K::copies * 10 + K::moves; }
inline int dref(double& d) { d = 9.5; return 1; }
inline int dcref(const double& d) { return (int)d + 300; }
inline const double* daddr(const double& d) { return &d; }
inline int dpick(double&) { return 81; }
inline int dpick(double&&) { return 85; }
inline int kref(K& k) { k.v = 42; return 1; }
inline int kcref(const K& k) { return k.v + 100; }
inline const K* kaddr(const K& k) { return &k; }
inline int kval(K k) { return k.v + 200; }
inline int krr(K&& k) { return k.v; }
inline int kpick(K&) { return 81; }
inline int kpick(K&&) { return 85; }
inline int pref(int*& p) { p = nullptr; return 1; }
inline int ppick(int*&) { return 81; }
inline int ppick(int*&&) { return 85; }
}
}
// COMMALV r2: a user C++ `operator,` in a C++ call argument - free, member, enum, or none viable.
namespace cpi_t98 {
namespace clo {
struct OC { int v; };
inline OC operator,(int a, const OC& o) { return OC{o.v + a + 1000}; }
struct OD { int v; };
inline int operator,(const OD& o, int a) { return o.v * 10 + a; }
struct OM { int v; OM operator,(int a) const { return OM{v + a + 2000}; } };
enum class EE { A = 1 };
inline int operator,(EE, int b) { return 3000 + b; }
inline int occref(const OC& o) { return o.v; }
inline int ocval(OC o) { return o.v; }
inline int icref(const int& x) { return x; }
inline int omcref(const OM& o) { return o.v; }
template <class T> inline int fwd(T&&) { return cl::Cat<T>::v; }
// COMMALV r3: a built-in comma pair keeps its right operand - the next pair's class, or a prvalue.
inline OD mkod(int v) { return OD{v}; }
struct KD {
    int v;
    static inline int life = 0;
    KD(int v) : v(v) { life += 1000; }
    KD(const KD& o) : v(o.v) { life += 100; }
    KD(KD&& o) : v(o.v) { life += 10; }
    ~KD() { life += 1; }
};
inline int kdval(KD k) { return k.v + 200; }
inline int kdlife() { return KD::life; }
}
}
