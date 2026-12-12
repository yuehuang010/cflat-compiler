#pragma once
namespace cxxconv {
inline int hitsLRef = 0;
inline int hitsRRef = 0;
inline int hitsRValue = 0;
inline int hitsInt = 0;
inline int copies = 0;
inline int moves = 0;
inline int dtors = 0;
inline int explicitHits = 0;
inline void reset() {
    hitsLRef = hitsRRef = hitsRValue = hitsInt = explicitHits = copies = moves = dtors = 0;
}
struct LRef {
    int value;
    explicit LRef(int v) : value(v) {}
    LRef(const LRef& o) : value(o.value) { ++copies; }
    LRef(LRef&& o) noexcept : value(o.value) { ++moves; }
    ~LRef() { ++dtors; }
    operator int&() & { ++hitsLRef; return value; }
};
struct RRef {
    int value;
    explicit RRef(int v) : value(v) {}
    RRef(const RRef& o) : value(o.value) { ++copies; }
    RRef(RRef&& o) noexcept : value(o.value) { ++moves; }
    ~RRef() { ++dtors; }
    operator int&&() && { ++hitsRRef; return static_cast<int&&>(value); }
};
struct RValue {
    int value;
    explicit RValue(int v) : value(v) {}
    RValue(const RValue& o) : value(o.value) { ++copies; }
    RValue(RValue&& o) noexcept : value(o.value) { ++moves; }
    ~RValue() { ++dtors; }
    operator int() && { ++hitsRValue; return value; }
};
struct TernInt {
    int value;
    explicit TernInt(int v) : value(v) {}
    TernInt(const TernInt& o) : value(o.value) { ++copies; }
    TernInt(TernInt&& o) noexcept : value(o.value) { ++moves; }
    ~TernInt() { ++dtors; }
    operator int() const { ++hitsInt; return value; }
};
struct TernI8 {
    int value;
    explicit TernI8(int v) : value(v) {}
    operator signed char() const { return (signed char)value; }
    operator int() const { return value; }
};
inline int takeI8(signed char value) { return value; }
inline int pickI8(signed char) { return 1; }
inline int pickI8(int) { return 2; }
struct ToWchar {
    int value;
    explicit ToWchar(int v) : value(v) {}
    operator wchar_t() const { return (wchar_t)value; }
};
struct ToC16 {
    int value;
    explicit ToC16(int v) : value(v) {}
    operator char16_t() const { return (char16_t)value; }
};
struct ToC32 {
    int value;
    explicit ToC32(int v) : value(v) {}
    operator char32_t() const { return (char32_t)(unsigned int)value; }
};
inline int wcharAsInt() { return (int)(wchar_t)-5; }
inline int char16AsInt() { return (int)(char16_t)65535; }
inline int char32AsInt() { return (int)(char32_t)0xFFFFFFFFu; }
inline int selectScalar(int) { return 101; }
inline int selectScalar(wchar_t) { return 102; }
inline int selectScalar(char16_t) { return 103; }
inline int selectScalar(char32_t) { return 104; }
inline int selectScalar(long) { return 105; }
inline int selectScalar(unsigned long) { return 106; }
inline int selectScalar(double) { return 107; }
inline int selectScalar(float) { return 108; }
// One mixed set: an exact wide-char class result must beat every int-family overload.
inline int pickMixed(int) { return 1; }
inline int pickMixed(wchar_t) { return 2; }
inline int pickMixed(char16_t) { return 3; }
inline int pickMixed(char32_t) { return 4; }
inline int pickMixed(long) { return 5; }
inline int pickMixed(signed char) { return 6; }
inline int pickMixed(short) { return 7; }
inline int pickMixed(unsigned char) { return 8; }
inline int pickMixed(char) { return 9; }
struct TernExplicit {
    int value;
    explicit TernExplicit(int v) : value(v) {}
    explicit operator int() const { ++explicitHits; return value; }
};
struct ScalarAgg { int scalar; };
enum WideEnum : long { WideEnumFour = 4 };
struct DoubleAgg { double scalar; };
struct AmbigConv {
    int value;
    AmbigConv(int v) : value(v) {}
    operator int() const { return value; }
};
struct AmbigAll {
    int value;
    AmbigAll(char v) : value((int)v) {}
    AmbigAll(signed char v) : value((int)v) {}
    AmbigAll(unsigned char v) : value((int)v) {}
    AmbigAll(short v) : value((int)v) {}
    AmbigAll(unsigned short v) : value((int)v) {}
    AmbigAll(int v) : value(v) {}
    AmbigAll(unsigned int v) : value((int)v) {}
    AmbigAll(long v) : value((int)v) {}
    AmbigAll(unsigned long v) : value((int)v) {}
    AmbigAll(long long v) : value((int)v) {}
    AmbigAll(unsigned long long v) : value((int)v) {}
    AmbigAll(bool v) : value(v ? 1 : 0) {}
    AmbigAll(double v) : value((int)v) {}
    operator int() const { return value; }
};
struct TernUns {
    unsigned value;
    explicit TernUns(unsigned v) : value(v) {}
    operator unsigned() const { return value; }
};
// Member and conversion calls returning T& / const T& / T&&: the directMethods consumers.
struct CxrTracked {
    int x;
    explicit CxrTracked(int v) : x(v) {}
    CxrTracked(const CxrTracked& o) : x(o.x) { ++copies; }
    CxrTracked(CxrTracked&& o) noexcept : x(o.x) { ++moves; }
    CxrTracked& operator=(const CxrTracked& o) { x = o.x; return *this; }
    ~CxrTracked() { ++dtors; }
    int operator+(int y) const { return x + y; }
    int get() const { return x; }
};
struct CxrHolder {
    int value;
    CxrTracked item;
    explicit CxrHolder(int v) : value(v), item(v * 10) {}
    int& ref() { return value; }
    const int& cref() const { return value; }
    int&& rref() { return static_cast<int&&>(value); }
    CxrTracked& tref() { return item; }
    const CxrTracked& ctref() const { return item; }
};
struct CxrDerived : CxrHolder {
    explicit CxrDerived(int v) : CxrHolder(v) {}
};
struct CxrVBase {
    int v;
    explicit CxrVBase(int x) : v(x) {}
    virtual ~CxrVBase() {}
    virtual int& vref() { return v; }
};
struct CxrVDer : CxrVBase {
    explicit CxrVDer(int x) : CxrVBase(x) {}
    int& vref() override { return v; }
};
struct CxrArr {
    int data[3];
    int& operator[](int i) { return data[i]; }
};
struct CxrWalk {
    int* p;
    int& operator*() const { return *p; }
    CxrWalk& operator++() { ++p; return *this; }
    bool operator!=(const CxrWalk& o) const { return p != o.p; }
};
struct CxrRow {
    int data[3];
    CxrWalk begin() { CxrWalk w; w.p = data; return w; }
    CxrWalk end() { CxrWalk w; w.p = data + 3; return w; }
};
struct CxrIntConv {
    int value;
    explicit CxrIntConv(int v) : value(v) {}
    operator int&() { return value; }
};
struct CxrCIntConv {
    int value;
    explicit CxrCIntConv(int v) : value(v) {}
    operator const int&() const { return value; }
};
// CXXCONV3: class-reference and value conversion operators into copy-initialized and by-value class targets.
struct CxcTracked {
    int x;
    explicit CxcTracked(int v) : x(v) {}
    CxcTracked(const CxcTracked& o) : x(o.x) { ++copies; }
    CxcTracked(CxcTracked&& o) noexcept : x(o.x) { ++moves; }
    CxcTracked& operator=(const CxcTracked& o) { x = o.x; return *this; }
    ~CxcTracked() { ++dtors; }
};
struct CxcHRef {
    CxcTracked t;
    explicit CxcHRef(int v) : t(v) {}
    operator CxcTracked&() { return t; }
};
struct CxcHCRef {
    CxcTracked t;
    explicit CxcHCRef(int v) : t(v) {}
    operator const CxcTracked&() const { return t; }
};
struct CxcHRRef {
    CxcTracked t;
    explicit CxcHRRef(int v) : t(v) {}
    operator CxcTracked&&() { return static_cast<CxcTracked&&>(t); }
};
struct CxcHVal {
    CxcTracked t;
    explicit CxcHVal(int v) : t(v) {}
    operator CxcTracked() const { return t; }
};
struct CxcHValNC {
    CxcTracked t;
    explicit CxcHValNC(int v) : t(v) {}
    operator CxcTracked() { return t; }
};
struct CxcHBoth {
    CxcTracked t;
    explicit CxcHBoth(int v) : t(v) {}
    operator CxcTracked&() { return t; }
    operator CxcTracked() const { return t; }
};
struct CxcDerHRef : CxcHRef {
    explicit CxcDerHRef(int v) : CxcHRef(v) {}
};
// CXXCONV5: by-value class parameters reached only through a conversion operator.
inline int cxcTake(CxcTracked t) { return t.x; }
struct CxcHValC {
    CxcTracked t;
    explicit CxcHValC(int v) : t(v) {}
    operator const CxcTracked() const { return t; }
};
struct CxcHExpl {
    CxcTracked t;
    explicit CxcHExpl(int v) : t(v) {}
    explicit operator CxcTracked() const { return t; }
};
struct CxcTrackedDer : CxcTracked {
    explicit CxcTrackedDer(int v) : CxcTracked(v) {}
};
struct CxcHDer {
    int v;
    explicit CxcHDer(int x) : v(x) {}
    operator CxcTrackedDer() const { return CxcTrackedDer(v); }
};
struct CxcSink {
    int bias = 1;
    int take(CxcTracked t) { return t.x + bias; }
};
struct CxcOther {
    int x;
    CxcOther(CxcTracked t) : x(t.x) {}
};
struct CxcHTwo {
    CxcTracked t;
    explicit CxcHTwo(int v) : t(v) {}
    operator CxcTracked() const { return t; }
    operator int() const { return t.x; }
};
struct CxcHDerCRef {
    CxcTrackedDer d;
    explicit CxcHDerCRef(int v) : d(v) {}
    operator const CxcTrackedDer&() const { return d; }
};
inline int cxcPick(CxcTracked t) { return 1; }
inline int cxcPick(int v) { return 2; }

enum CxcScalarRankValueEnum : short { CxcScalarRankValue = 7 };
struct CxcScalarRankBool { operator bool() const { return true; } };
struct CxcScalarRankChar { operator char() const { return 'A'; } };
struct CxcScalarRankI8 { operator signed char() const { return 7; } };
struct CxcScalarRankU8 { operator unsigned char() const { return 7; } };
struct CxcScalarRankShort { operator short() const { return 7; } };
struct CxcScalarRankUShort { operator unsigned short() const { return 7; } };
struct CxcScalarRankInt { operator int() const { return 7; } };
struct CxcScalarRankUnsigned { operator unsigned() const { return 7; } };
struct CxcScalarRankLong { operator long() const { return 7; } };
struct CxcScalarRankFloat { operator float() const { return 7.25f; } };
struct CxcScalarRankDouble { operator double() const { return 7.25; } };
struct CxcScalarRankEnum { operator CxcScalarRankValueEnum() const { return CxcScalarRankValue; } };
inline int cxcScalarCppShort(int v) { return 10000 + v; }
inline int cxcScalarCppShort(double v) { return 20000 + (int)(v * 10); }
inline int cxcScalarCppLong(long v) { return 10000 + (int)v; }
inline int cxcScalarCppLong(double v) { return 20000 + (int)(v * 10); }
// ENUMOPCL: an unscoped enum source reached through operator E() ranks its integral promotion first.
enum CxcEnumOpPlain { CxcEnumOpPlainV = 7 };
enum CxcEnumOpU8 : unsigned char { CxcEnumOpU8V = 7 };
enum CxcEnumOpLong : long { CxcEnumOpLongV = 7 };
enum CxcEnumOpShort : short { CxcEnumOpShortV = 7 };
enum class CxcEnumOpScoped : int { CxcEnumOpScopedV = 7 };
struct CxcEnumOpPlainC { operator CxcEnumOpPlain() const { return CxcEnumOpPlainV; } };
struct CxcEnumOpU8C { operator CxcEnumOpU8() const { return CxcEnumOpU8V; } };
struct CxcEnumOpLongC { operator CxcEnumOpLong() const { return CxcEnumOpLongV; } };
struct CxcEnumOpShortC { operator CxcEnumOpShort() const { return CxcEnumOpShortV; } };
struct CxcEnumOpScopedC { operator CxcEnumOpScoped() const { return CxcEnumOpScoped::CxcEnumOpScopedV; } };
struct CxcEnumOpBothC { operator CxcEnumOpPlain() const { return CxcEnumOpPlainV; } operator int() const { return 9; } };
inline int cxcEnumOpPick1(int v) { return 10000 + v; }
inline int cxcEnumOpPick1(long v) { return 20000 + (int)(v * 10); }
inline int cxcEnumOpPick2(int v) { return 10000 + v; }
inline int cxcEnumOpPick2(double v) { return 20000 + (int)(v * 10); }
inline int cxcEnumOpPick3(long v) { return 10000 + (int)v; }
inline int cxcEnumOpPick3(double v) { return 20000 + (int)(v * 10); }
inline int cxcEnumOpPick5(unsigned v) { return 10000 + (int)v; }
inline int cxcEnumOpPick5(long v) { return 20000 + (int)(v * 10); }
}
// REFQOP: ref-qualified, explicit and enum-result conversion operators; two-class overload pairs.
namespace cxxconv {
enum CxxRefqEnum { CxxRefqEnumValue = 7 };
struct CxxRefqRefQ { operator int() const& { return 10; } operator double() const&& { return 20.0; } };
struct CxxRefqExplicitBool { explicit operator bool() const { return false; } operator int() const { return 7; } };
struct CxxRefqOnlyInt { operator int() const { return 7; } };
struct CxxRefqIntDbl { operator int() const { return 7; } operator double() const { return 8.5; } };
struct CxxRefqDblLong { operator double() const { return 8.5; } operator long() const { return 9; } };
struct CxxRefqEnumOp { operator CxxRefqEnum() const { return CxxRefqEnumValue; } };
inline int cxxRefqPickE(int v) { return 10000 + v; }
inline int cxxRefqPickE(long v) { return 20000 + (int)v; }
struct CxxRefqR1 { operator int() const&& { return 1; } operator double() { return 2.5; } };
struct CxxRefqR2 { operator int() { return 3; } operator double() && { return 4.5; } };
inline int cxxRefqPi(int v) { return 10000 + v; }
inline int cxxRefqPi(double v) { return 20000 + (int)(v * 10); }
inline int cxxRefqHi(int v) { return 30000 + v; }
inline int cxxRefqHl(long v) { return 40000 + (int)v; }
struct CxxRefqR9 { operator int() const& { return 91; } operator double() const { return 92.5; } operator void*() && { return nullptr; } };
struct CxxRefqR11 { operator int() const& { return 111; } operator double() const { return 112.5; } explicit operator long() && { return 113; } };
}
// CXXCONV6: assignment from classes whose conversion operators are ref-qualified or rvalue-only.
namespace cxxconv6 {
inline int copies = 0;
inline int moves = 0;
inline int dtors = 0;
inline int casg = 0;
inline int masg = 0;
inline int hits = 0;
inline void reset() { copies = moves = dtors = casg = masg = hits = 0; }
struct T {
    int x;
    explicit T(int v) : x(v) {}
    T(const T& o) : x(o.x) { ++copies; }
    T(T&& o) noexcept : x(o.x) { ++moves; }
    T& operator=(const T& o) { x = o.x; ++casg; return *this; }
    T& operator=(T&& o) noexcept { x = o.x; ++masg; return *this; }
    ~T() { ++dtors; }
};
struct T2 {
    int x;
    explicit T2(int v) : x(v) {}
    T2(const T2& o) : x(o.x) { ++copies; }
    T2(T2&& o) noexcept : x(o.x) { ++moves; }
    T2& operator=(const T2& o) { x = o.x; ++casg; return *this; }
    ~T2() { ++dtors; }
};
// Only `operator T&&()`: move-assigned into a target with a move assignment.
struct RRefOnly {
    T t;
    explicit RRefOnly(int v) : t(v) {}
    operator T&&() { hits += 10; return static_cast<T&&>(t); }
};
// Only `operator T&&()`: copy-assigned from the xvalue into a target without a move assignment.
struct RRefOnly2 {
    T2 t;
    explicit RRefOnly2(int v) : t(v) {}
    operator T2&&() { hits += 10; return static_cast<T2&&>(t); }
};
// Only `operator T&&() &`: an lvalue receiver binds the rvalue-ref result.
struct RRefQLvalue {
    T t;
    explicit RRefQLvalue(int v) : t(v) {}
    operator T&&() & { hits += 10; return static_cast<T&&>(t); }
};
// `operator T&() &` and `operator T&&() &&`: the lvalue takes `&`, a prvalue takes `&&`.
struct RefQPair {
    T t;
    explicit RefQPair(int v) : t(v) {}
    operator T&() & { hits += 1; return t; }
    operator T&&() && { hits += 10; return static_cast<T&&>(t); }
};
// `operator T&() &` and `operator T() &&`: an lvalue receiver never binds the value conversion.
struct RefQValue {
    T t;
    explicit RefQValue(int v) : t(v) {}
    operator T&() & { hits += 1; return t; }
    operator T() && { hits += 100; return t; }
};
// Ambiguous with a move-assignable T: clang reports `c = h` as ambiguous (refused, never bound).
struct RefAndValue {
    T t;
    explicit RefAndValue(int v) : t(v) {}
    operator T&() { hits += 1; return t; }
    operator T() const { hits += 10; return t; }
};
struct RefAndRvalue {
    T t;
    explicit RefAndRvalue(int v) : t(v) {}
    operator T&() { hits += 1; return t; }
    operator T&&() { hits += 10; return static_cast<T&&>(t); }
};
}
#define CXXCONV_WIDE_MACRO 6L
#define CXXCONV_WIDE_BIG 5000000000L
// CXXBRACE: class sources whose conversion operator yields long / short, and a short field aggregate.
namespace cxxconv {
struct LongSrc { long value; explicit LongSrc(long v) : value(v) {} operator long() const { return value; } };
struct ShortSrc { short value; explicit ShortSrc(short v) : value(v) {} operator short() const { return value; } };
struct ShortAgg { short s; };
// FIELDNARROW: named-field brace init of bool / unsigned / float fields (clang narrowing rules).
struct FnBoolAgg { bool flag; };
struct FnUnsAgg { unsigned u; };
struct FnFltAgg { float f; };
struct FnIntSrc { int value; explicit FnIntSrc(int v) : value(v) {} operator int() const { return value; } };
struct FnUnsSrc { int value; explicit FnUnsSrc(int v) : value(v) {} operator unsigned() const { return (unsigned)value; } };
struct FnBoolSrc { int value; explicit FnBoolSrc(int v) : value(v) {} operator bool() const { return value != 0; } };
struct FnDblSrc { double value; explicit FnDblSrc(double v) : value(v) {} operator double() const { return value; } };
// FIELDNARROW round 2: floating constants that are not literals (constexpr objects and a macro).
constexpr double FnKD = 2.5;
constexpr double FnKB = 0.1;
constexpr double FnKBIG = 1e300;
#define FN_FD 2.5
struct FnBoolFltAgg { bool flag; float f; };
}
// TERNOVL: an enum/class ternary passed into an overloaded call joins as clang's [expr.cond] does.
namespace cxxconv {
enum TovlUE { TOVL_U1 = 4 };
enum TovlSE : short { TOVL_S1 = 2 };
struct TovlToInt { int v; explicit TovlToInt(int x) : v(x) {} operator int() const { return v; } };
struct TovlToShort { short v; explicit TovlToShort(short x) : v(x) {} operator short() const { return v; } };
struct TovlToLong { long v; explicit TovlToLong(long x) : v(x) {} operator long() const { return v; } };
inline int tovlSel(int) { return 1; }
inline int tovlSel(short) { return 7; }
inline int tovlSel(long) { return 5; }
inline int tovlOne(int x) { return x; }
}
// TERNOVL round 2: class arms whose conversion returns a reference (const T&, T&, T&&).
namespace cxxconv {
struct TovlToCRL { long long v; explicit TovlToCRL(long long x) : v(x) {} operator const long long&() const { return v; } };
struct TovlToCRLong { long v; explicit TovlToCRLong(long x) : v(x) {} operator const long&() const { return v; } };
struct TovlToLRef { long long v; explicit TovlToLRef(long long x) : v(x) {} operator long long&() { return v; } };
struct TovlToRRef { long long v; explicit TovlToRRef(long long x) : v(x) {} operator long long&&() { return static_cast<long long&&>(v); } };
inline long long tovlWide(long long x) { return x; }
}
// TERNSCOPE: a scoped enum arm has no common type with an int arm (clang refuses the ternary).
namespace cxxconv {
enum class TernSE { A = 1, B = 2 };
inline int ternSeTake(int x) { return x; }
inline int ternSeOvl(int x) { return 1; }
inline int ternSeOvl(long long x) { return 2; }
}

// TRKREF: class-reference conversion targets and an ambiguous constructor/conversion pair.
namespace cxxconv {
inline int cxcTakeRef(const CxcTracked& t) { return t.x; }
struct CxcRefWrap { CxcTracked item; };
struct CxcHExplicitRef {
    CxcTracked t;
    explicit CxcHExplicitRef(int v) : t(v) {}
    explicit operator CxcTracked&() { return t; }
};
struct CxcRefAmbig;
struct CxcAmbigTracked {
    int x;
    explicit CxcAmbigTracked(int v) : x(v) {}
    CxcAmbigTracked(const CxcAmbigTracked& o) : x(o.x) { ++copies; }
    CxcAmbigTracked(CxcAmbigTracked&& o) noexcept : x(o.x) { ++moves; }
    CxcAmbigTracked(const CxcRefAmbig& o);
    ~CxcAmbigTracked() { ++dtors; }
};
struct CxcRefAmbig {
    CxcAmbigTracked t;
    explicit CxcRefAmbig(int v) : t(v) {}
    operator CxcAmbigTracked() const { return t; }
};
inline CxcAmbigTracked::CxcAmbigTracked(const CxcRefAmbig& o) : x(o.t.x) {}
}

// CONSTOVF: signed constant overflow operands and unsigned-wrap overload checks.
namespace cxxconv {
constexpr int CxxOvfI32Max = 2147483647;
constexpr int CxxOvfI32Min = (-2147483647 - 1);
constexpr long long CxxOvfI64Max = 9223372036854775807LL;
constexpr long long CxxOvfI64Min = (-9223372036854775807LL - 1LL);
struct CxxOvfLongLongAgg { long long value; };
struct CxxOvfShortCtor { short value; CxxOvfShortCtor(short v) : value(v) {} };
struct CxxOvfLongCtor { long long value; CxxOvfLongCtor(long long v) : value(v) {} };
inline int covfPick(int value) { return value == 1 ? 1 : 2; }
inline int covfPick(unsigned value) { return value == 1U ? 3 : 4; }
inline int covfPick(unsigned long long value) { return value == 1ULL ? 5 : 6; }
}
#define CXXCONV_OVF_I32_MAX 2147483647
#define CXXCONV_OVF_I32_MIN (-2147483647 - 1)
#define CXXCONV_OVF_I64_MAX 9223372036854775807LL
#define CXXCONV_OVF_I64_MIN (-9223372036854775807LL - 1LL)
#define CXXCONV_OVF_LMAX 9223372036854775807L
#define CXXCONV_OVF_U32_MAX 4294967295U
#define CXXCONV_OVF_U64_MAX 18446744073709551615ULL
