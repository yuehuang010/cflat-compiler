#pragma once
#include <type_traits>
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
// The wide legs need a 64-bit source: 'long' on LP64, 'long long' on LLP64 (Windows 'long' is 32-bit).
#if defined(_WIN32)
enum WideEnum : long long { WideEnumFour = 4 };
#else
enum WideEnum : long { WideEnumFour = 4 };
#endif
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
struct CxxRefqR16 { operator int() const& { return 161; } operator double() const { return 162.5; } explicit operator int() && { return 163; } };
struct CxxNotExpl { operator bool() const& { return true; } explicit operator bool() && { return false; } };
struct CxxNotExplOnlyExplicit { explicit operator bool() const { return true; } };
struct CxxNotExplOnlyImplicit { operator bool() const& { return true; } };
inline CxxNotExpl& CxxNotExplRef() { static CxxNotExpl e; return e; }
inline CxxNotExpl&& CxxNotExplXv() { return static_cast<CxxNotExpl&&>(CxxNotExplRef()); }
struct CxxNoBool { int x = 0; };
inline CxxNoBool& CxxNoBoolRef() { static CxxNoBool n; return n; }
inline CxxNoBool&& CxxNoBoolXv() { return static_cast<CxxNoBool&&>(CxxNoBoolRef()); }
struct CxxCondPtrTarget { int x = 0; };
inline CxxCondPtrTarget*&& CxxCondPtrXNull() {
    static CxxCondPtrTarget* p = nullptr; return static_cast<CxxCondPtrTarget*&&>(p);
}
inline CxxCondPtrTarget*&& CxxCondPtrXNonNull() {
    static CxxCondPtrTarget x; static CxxCondPtrTarget* p = &x;
    return static_cast<CxxCondPtrTarget*&&>(p);
}
inline CxxCondPtrTarget*& CxxCondPtrLNull() { static CxxCondPtrTarget* p = nullptr; return p; }
inline CxxCondPtrTarget*& CxxCondPtrLNonNull() {
    static CxxCondPtrTarget x; static CxxCondPtrTarget* p = &x; return p;
}
inline int*&& CxxIntPtrXNull() { static int* p = nullptr; return static_cast<int*&&>(p); }
inline int*&& CxxIntPtrXNonNull() {
    static int x; static int* p = &x; return static_cast<int*&&>(p);
}
inline int*& CxxIntPtrLNull() { static int* p = nullptr; return p; }
inline int*& CxxIntPtrLNonNull() { static int x; static int* p = &x; return p; }
struct CxxRefqE4 { operator int() const& { return 41; } explicit operator int() const&& { return 42; } };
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
// `move h` only: an unqualified `operator T&()` referent is copy-assigned (no temporary, no move).
struct RefOnlyT {
    T t;
    explicit RefOnlyT(int v) : t(v) {}
    operator T&() { hits += 1; return t; }
};
// Target with its own operator= taking the holder: a moved `?:` join binds operator=(RefOnlyT&&).
struct AsgFromHolder {
    int x;
    explicit AsgFromHolder(int v) : x(v) {}
    AsgFromHolder& operator=(const RefOnlyT& o) { x = o.t.x; ++casg; return *this; }
    AsgFromHolder& operator=(RefOnlyT&& o) { x = o.t.x; ++masg; return *this; }
};
// `move h` into a copy-only target: `operator T2&()` and `operator T2() const` pick the referent.
struct BothRefVal2 {
    T2 t;
    explicit BothRefVal2(int v) : t(v) {}
    operator T2&() { hits += 1; return t; }
    operator T2() const { hits += 10; return T2(t.x); }
};
// Trivially copyable holder (MVMIX r2): a `?:` of two holders joins as a plain value, then converts.
struct TrivHolder {
    int x;
    explicit TrivHolder(int v) : x(v) {}
    operator T() const { hits += 10; return T(x); }
};
// Trivially copyable, ref-qualified (MVMIX r3): a prvalue join binds `operator T() &&`, not `&`.
inline T trivRefQRef(42);
struct TrivRefQHolder {
    int x;
    explicit TrivRefQHolder(int v) : x(v) {}
    operator T&() & { hits += 1; return trivRefQRef; }
    operator T() && { hits += 100; return T(x); }
};
inline TrivRefQHolder mkTrivRefQHolder(int v) { return TrivRefQHolder(v); }
struct CompoundValueBase { int b; explicit CompoundValueBase(int v) : b(v) {} };
struct CompoundValueT : CompoundValueBase {
    int x;
    explicit CompoundValueT(int v) : CompoundValueBase(v * 10), x(v) {}
    CompoundValueT(const CompoundValueT& o) : CompoundValueBase(o.b), x(o.x) { ++copies; }
    CompoundValueT(CompoundValueT&& o) : CompoundValueBase(o.b), x(o.x) { ++moves; }
    ~CompoundValueT() { ++dtors; }
    CompoundValueT& operator=(const CompoundValueT& o) { x = o.x; return *this; }
};
inline CompoundValueT compoundValueRef(42);
struct CompoundValueHolder {
    int x;
    explicit CompoundValueHolder(int v) : x(v) {}
    operator CompoundValueT&() & { ++hits; return compoundValueRef; }
    operator CompoundValueT() && { hits += 100; return CompoundValueT(x); }
};
inline CompoundValueHolder mkCompoundValueHolder(int v) { return CompoundValueHolder(v); }
struct CompoundValueAcc {
    int x;
    explicit CompoundValueAcc(int v) : x(v) {}
    CompoundValueAcc& operator*=(CompoundValueT v) { x *= v.x; return *this; }
};
inline int takeTConstRef(const T& value) { return value.x; }
inline int takeTRRef(T&& value) { return value.x; }
inline int takeTRef(T& value) { return value.x; }
struct TrivRefQAdd {
    int x;
    explicit TrivRefQAdd(int v) : x(v) {}
    TrivRefQAdd& operator+=(const T& value) { x += value.x; return *this; }
};
struct TrivRefQOps {
    int x;
    explicit TrivRefQOps(int v) : x(v) {}
    TrivRefQOps& operator<<(const T& value) { x = x * 100 + value.x; return *this; }
    int operator|(const T& value) const { return x * 100 + value.x; }
    int operator^(const T& value) const { return x * 100 + value.x; }
    bool operator==(const T& value) const { return x == value.x; }
    bool operator&&(const T& value) const { return value.x == 7; }
    bool operator||(const T& value) const { return value.x == 7; }
    int operator[](const T& value) const { return x * 100 + value.x; }
};
inline int operator+(const TrivRefQOps& left, const T& value) {
    return left.x * 100 + value.x;
}
// HJLEFT: the holder `?:` on the LEFT of a free operator, and as a free unary operand.
// HJBUILT r2: a free operator&& / || whose right parameter the right operand cannot reach falls back
// to the short-circuiting built-in (operator bool), so the right operand may not run.
inline int scSide = 0;
inline int scSe(int v) { scSide += 1; return v; }
struct ScA { int x; explicit ScA(int v) : x(v) {} };
inline bool operator&&(const ScA& l, const ScA& r) { hits += 1000; return l.x + r.x == 8; }
inline bool operator||(const ScA& l, const ScA& r) { hits += 1000; return l.x + r.x == 10; }
struct ScHolder { ScA a; explicit ScHolder(int v) : a(v) {}
    operator ScA&() & { hits += 1; return a; } operator ScA() && { hits += 100; return a; }
    operator bool() const { hits += 10; return a.x != 0; } };
struct TrivRefQLhs {
    int x;
    explicit TrivRefQLhs(int v) : x(v) {}
};
inline int operator+(const T& value, const TrivRefQLhs& right) { return value.x * 100 + right.x; }
inline int operator*(const T& value, const TrivRefQLhs& right) { return value.x * 1000 + right.x; }
inline int operator<<(const T& value, const TrivRefQLhs& right) { return value.x * 100 + right.x + 50; }
inline bool operator==(const T& value, const TrivRefQLhs& right) { return value.x == right.x; }
inline int operator+=(const T& value, const TrivRefQLhs& right) { return value.x * 1000 + right.x; }
inline int operator-=(const T& value, const TrivRefQLhs& right) { return value.x * 1000 + right.x + 100000; }
inline int operator*=(const T& value, const TrivRefQLhs& right) { return value.x * 1000 + right.x + 200000; }
inline int operator<<=(const T& value, const TrivRefQLhs& right) { return value.x * 1000 + right.x + 300000; }
struct TrivRefQMemberHolder {
    int x;
    explicit TrivRefQMemberHolder(int v) : x(v) {}
    operator T&() & { hits += 1; return trivRefQRef; }
    operator T() && { hits += 100; return T(x); }
    int operator+=(const TrivRefQLhs& right) { return 40000 + x * 10 + right.x; }
};
inline TrivRefQMemberHolder mkTrivRefQMemberHolder(int v) { return TrivRefQMemberHolder(v); }
// HJBUILT: free && / || through a holder conversion (lvalue 42 + 1 misses, prvalue 7 + 1 hits).
inline bool operator&&(const T& value, const TrivRefQLhs& right) { return value.x + right.x == 8; }
inline bool operator||(const T& value, const TrivRefQLhs& right) { return value.x + right.x == 10; }
// HJBUILT: a holder whose conversions are to int (by-value pair), used by built-in operators.
struct IntRefQHolder {
    int x;
    explicit IntRefQHolder(int v) : x(v) {}
    operator int() & { hits += 1; return 42; }
    operator int() && { hits += 100; return x; }
};
inline IntRefQHolder mkIntRefQHolder(int v) { return IntRefQHolder(v); }
inline int operator-(const T& value) { return -value.x; }
inline int operator~(const T& value) { return value.x * 3; }
inline int takeTConstVolatileRef(const volatile T& value) { return value.x; }
// `operator T2() const&` only: a value conversion of `move h` is a prvalue, copy-assigned.
struct ValConstRef2 {
    T2 t;
    explicit ValConstRef2(int v) : t(v) {}
    operator T2() const& { hits += 10; return T2(t.x); }
};
// CHAINSC: each link of a class && / || chain is decided by the accumulator's current type.
inline int chSide = 0;
inline int chSe(int v) { chSide += 1; return v; }
struct ChA { int x; explicit ChA(int v) : x(v) {} };
inline bool operator&&(const ChA& l, const ChA& r) { return l.x + r.x == 8; }
inline bool operator||(const ChA& l, const ChA& r) { return l.x + r.x == 10; }
struct ChH { ChA a; explicit ChH(int v) : a(v) {}
    operator ChA&() & { return a; }
    operator ChA() && { return a; }
    operator bool() const { return a.x != 0; } };
// CHAINSC r2: a free operator|| whose right parameter is int, reached by an int right operand.
struct ChI { int x; explicit ChI(int v) : x(v) {} };
inline bool operator||(const ChI& l, int r) { return l.x == r; }
struct ChJ { ChI a; explicit ChJ(int v) : a(v) {}
    operator ChI&() & { return a; }
    operator ChI() && { return a; }
    operator bool() const { return a.x != 0; } };
// CHAINSC r3: int + double overloads; a double right operand picks the double one.
inline int chPick = 0;
struct ChD { int x; explicit ChD(int v) : x(v) {} };
inline bool operator||(const ChD& l, int r) { chPick = 1; return l.x == r; }
inline bool operator||(const ChD& l, double r) { chPick = 2; return l.x == r; }
inline bool operator||(const ChD& l, long long r) { chPick = 3; return l.x == r; }
inline bool operator||(const ChD& l, unsigned r) { chPick = 4; return l.x == (int)r; }
struct ChK { ChD a; explicit ChK(int v) : a(v) {}
    operator ChD&() & { return a; }
    operator ChD() && { return a; }
    operator bool() const { return a.x != 0; } };
// HOLDREF: the only conversion is an lvalue-ref-qualified `operator A&() &` (clang binds it to lvalues only).
inline int hrHits = 0;
struct HrA { int x; explicit HrA(int v) : x(v) {} };
inline bool operator&&(const HrA& l, const HrA& r) { return l.x + r.x == 8; }
inline bool operator||(const HrA& l, const HrA& r) { return l.x + r.x == 10; }
struct HrH { HrA a; explicit HrH(int v) : a(v) {}
    operator HrA&() & { ++hrHits; return a; } };
struct HrC { int v; explicit HrC(int x) : v(x) {}
    operator int&() & { ++hrHits; return v; } };
// CHAINENUM: an enum right parameter takes only its own enum; int and other enums stay built-in.
inline int chePick = 0;
enum ChE { ChE0 = 0, ChE3 = 3 };
enum ChF { ChF0 = 0, ChF3 = 3 };
enum class ChEC { A = 0, B = 3 };
using ChEA = ChE;
inline ChE chEv() { return ChE3; }
inline ChF chFv() { return ChF3; }
inline ChEC chECv() { return ChEC::B; }
inline ChEA chEAv() { return ChE3; }
struct ChEH { int x; explicit ChEH(int v) : x(v) {} };
struct ChEHold { ChEH a; explicit ChEHold(int v) : a(v) {}
    operator ChEH&() & { return a; }
    operator ChEH() && { return a; }
    operator bool() const { return a.x != 0; } };
inline bool operator||(const ChEH& l, ChE r) { chePick = 3; return l.x == (int)r; }
struct ChEK { int x; explicit ChEK(int v) : x(v) {} };
struct ChEKHold { ChEK a; explicit ChEKHold(int v) : a(v) {}
    operator ChEK&() & { return a; }
    operator ChEK() && { return a; }
    operator bool() const { return a.x != 0; } };
inline bool operator||(const ChEK& l, ChEC r) { chePick = 1; return l.x == (int)r; }
// A deduced operator template parameter sees the enum operand as its enum, not int.
inline int cheKind(int) { return 3; }
inline int cheKind(ChE) { return 7; }
template<class T> int operator%(const ChEH&, T r) { return cheKind(r); }
// CHAINLEFT: a `char`-based enum ranks exact enum > fixed-underlying promotion > int promotion;
// a class-left && / || whose right operand binds no parameter takes the short-circuit built-in.
enum ChLC : char { ChLC0 = 0, ChLC3 = 3 };
struct ChLX { int x; explicit ChLX(int v) : x(v) {} };
inline int operator^(const ChLX&, ChLC) { return 6; }
inline int operator^(const ChLX&, int) { return 7; }
inline int operator^(const ChLX&, char) { return 8; }
inline int operator&(const ChLX&, int) { return 31; }
inline int operator&(const ChLX&, char) { return 32; }
inline int operator-(const ChLX&, const ChLC&) { return 51; }
inline int operator-(const ChLX&, char) { return 52; }
inline int chlDt = 0;
inline int chlSide = 0;
inline int chlPick = 0;
inline int chlSe(int v) { ++chlSide; return v; }
struct ChLR { int x; explicit ChLR(int v) : x(v) {} ChLR(const ChLR& o) : x(o.x) {}
    ~ChLR() { ++chlDt; } operator bool() const { return x != 0; } };
inline ChLR operator&&(const ChLR& l, const ChLR& r) { return ChLR(l.x * r.x); }
inline ChLR operator||(const ChLR& l, const ChLR& r) { return ChLR(l.x + r.x); }
struct ChLQ { int x; explicit ChLQ(int v) : x(v) {} };
inline bool operator||(const ChLQ& l, long long r) { chlPick = 3; return l.x == r; }
inline bool operator||(const ChLQ& l, unsigned r) { chlPick = 4; return l.x == (int)r; }
// The same ranking after a conversion function: `operator ChLC()` then identity > char > int.
struct ChLCE { int x; explicit ChLCE(int v) : x(v) {} operator ChLC() const { return ChLC3; } };
inline int chlF(ChLC) { return 1; }
inline int chlF(char) { return 2; }
inline int chlG(char) { return 3; }
inline int chlG(int) { return 4; }
// HOLDREF r2: an int& conversion beside a const double one; only the int& is a modifiable lvalue for `+=`.
struct HrD { int v; explicit HrD(int x) : v(x) {}
    operator int&() & { ++hrHits; return v; }
    operator double() const { return 0.5; } };
// HOLDREF r3: a free `operator*=(HrF&, int)` is exact, so it wins over the built-in `int& *= int`.
struct HrF { int v; explicit HrF(int x) : v(x) {}
    operator int&() & { ++hrHits; return v; } };
inline void operator*=(HrF& c, int k) { c.v = c.v * 10 + k; }
// HOLDREF r4: a member `operator*=(int)` is exact and wins over the built-in.
struct HrM { int v; explicit HrM(int x) : v(x) {}
    operator int&() & { ++hrHits; return v; }
    void operator*=(int k) { v = v * 10 + k; } };
// HOLDREF r5: two lvalue-ref conversions (int& and long&) tie for `+=`; a free long operator ties `*=`.
struct HrE { int v; long lv; explicit HrE(int x) : v(x), lv(0) {}
    operator int&() & { ++hrHits; return v; }
    operator long&() & { return lv; } };
struct HrG { int v; explicit HrG(int x) : v(x) {}
    operator int&() & { ++hrHits; return v; } };
inline void operator*=(HrG&, long) {}
struct HrN { int v; explicit HrN(int x) : v(x) {}
    operator int&() & { ++hrHits; return v; }
    void operator*=(long k) { v = v * 10 + (int)k; } };
// HREFDBL r2: an exact `char` parameter, an exact overload among two, and an `&&`-only conversion
// all keep the written operator; an enum parameter is not viable, so the built-in `int& += int` wins.
struct HdC { int v; explicit HdC(int x) : v(x) {}
    operator int&() & { ++hrHits; return v; }
    void operator+=(char k) { v = v * 10 + k; } };
struct HdO { int v; explicit HdO(int x) : v(x) {}
    operator int&() & { ++hrHits; return v; }
    void operator+=(int k) { v = v * 10 + k; }
    void operator+=(long k) { v = v * 100 + (int)k; } };
struct HdR { int v; explicit HdR(int x) : v(x) {}
    operator int&() && { ++hrHits; return v; }
    void operator+=(long k) { v = v * 10 + (int)k; } };
enum HdEn { HdEnA = 1 };
struct HdU { int v; explicit HdU(int x) : v(x) {}
    operator int&() & { ++hrHits; return v; }
    void operator+=(HdEn) { v = -1; } };
// HREFDBL r3: an `int&&` parameter binds a literal (written wins), never a named int (built-in wins).
struct HdV { int v; explicit HdV(int x) : v(x) {}
    operator int&() & { ++hrHits; return v; }
    void operator+=(int&& k) { v = v * 10 + k; } };
// HREFDBL r2: clang ties - a free `const long&` parameter, a by-value class parameter, two T& conversions.
struct HdL { int v; explicit HdL(int x) : v(x) {}
    operator int&() & { return v; } };
inline void operator+=(HdL&, const long&) {}
struct HdB { int x; HdB(int v) : x(v) {} };
struct HdK { int v; explicit HdK(int x) : v(x) {}
    operator int&() & { return v; }
    void operator+=(HdB) {} };
struct HdW { int v; unsigned u; explicit HdW(int x) : v(x), u(0) {}
    operator int&() & { return v; }
    operator unsigned&() & { return u; }
    void operator+=(long) {} };
// CMPLONG: no conversion operator; a suffixed literal (`2L`, `2LL`, `2UL`) reaches a free compound operator.
struct CmL { long v; explicit CmL(long x) : v(x) {} };
inline void operator*=(CmL& c, long k) { c.v = c.v * 10 + 1; }
struct CmLL { long v; explicit CmLL(long x) : v(x) {} };
inline void operator*=(CmLL& c, long long k) { c.v = c.v * 10 + 6; }
struct CmUL { long v; explicit CmUL(long x) : v(x) {} };
inline void operator*=(CmUL& c, unsigned long k) { c.v = c.v * 10 + 4; }
inline void operator*=(CmUL& c, long k) { c.v = c.v * 10 + 1; }
struct CmIL { long v; explicit CmIL(long x) : v(x) {} };
inline void operator*=(CmIL& c, int k) { c.v = c.v * 10 + 2; }
inline void operator*=(CmIL& c, long k) { c.v = c.v * 10 + 1; }
// CMPLONG r2: free binary sets; a folded `-2L` takes its rung (long) over int/long long, clang ties the rest.
struct CmNI { long v; explicit CmNI(long x) : v(x) {} };
inline int operator*(const CmNI&, int) { return 8; }
inline int operator*(const CmNI&, long) { return 9; }
struct CmNL { long v; explicit CmNL(long x) : v(x) {} };
inline int operator*(const CmNL&, long) { return 1; }
inline int operator*(const CmNL&, long long) { return 2; }
struct CmNU { long v; explicit CmNU(long x) : v(x) {} };
inline int operator*(const CmNU&, unsigned long) { return 3; }
inline int operator*(const CmNU&, long) { return 4; }
// CMPLONG r3: a sole candidate takes a suffixed literal of another 64-bit name (integral conversion).
#if defined(_WIN32)
inline int cmplongGL(long long k) { return (int)k * 16; }   // LLP64: the 64-bit signed name
#else
inline int cmplongGL(long k) { return (int)k * 16; }
#endif
struct CmSL { long v; explicit CmSL(long x) : v(x) {} };
inline int operator*(const CmSL&, long long k) { return (int)k + 40; }
// CMPLONG r4: an integer never converts to an enum, so `c * 2LL` has one viable candidate (long).
enum CmEE { CmEE0, CmEE1 };
struct CmTE { long v; explicit CmTE(long x) : v(x) {} };
inline int operator*(const CmTE&, CmEE) { return 1; }
#if defined(_WIN32)
inline int operator*(const CmTE&, long long k) { return (int)k + 50; }   // LLP64: the 64-bit name
#else
inline int operator*(const CmTE&, long k) { return (int)k + 50; }
#endif
// A `?:` of two int lvalues is the `int&` operand of the written operator (clang: r aliases the arm).
struct HdTw { int v; explicit HdTw(int x) : v(x) {}
    operator int&() & { return v; }
    HdTw& operator+=(int& r) { r = 7; v += 1000; return *this; } };
// A const arm / const pointee is a `const int` lvalue: `int&` is not viable, the built-in wins.
inline constexpr int HdKC = 3;
inline const int hdCk = 6;
inline const int* hdCp() { return &hdCk; }
// TPLRIV: a free template beside a `long` operator. clang: the template wins an int / long long / unsigned
// literal (exact), ties the `long` only on a long literal (non-template wins); TS constrains U to int.
struct TpTT { int v; explicit TpTT(int x) : v(x) {} };
template <class U> int operator*(const TpTT&, U) { return 1; }
inline int operator*(const TpTT&, long) { return 2; }
struct TpTS { int v; explicit TpTS(int x) : v(x) {} };
template <class U, class = std::enable_if_t<std::is_same_v<U, int>>> int operator*(const TpTS&, U) { return 1; }
#if defined(_WIN32)
inline int operator*(const TpTS&, long long) { return 2; }   // LLP64: the 64-bit name
#else
inline int operator*(const TpTS&, long) { return 2; }
#endif
// TPLRIV r3: a named operand ties the deduced template with an equal non-template (non-template wins);
// `const U&`, a deduced receiver in a nested namespace and a right-hand class deduce too.
struct TpXU { int v; explicit TpXU(int x) : v(x) {} };
template <class U> int operator*(const TpXU&, U) { return 1; }
inline int operator*(const TpXU&, int) { return 2; }
inline int operator*(const TpXU&, long) { return 3; }
struct TpXK { int v; explicit TpXK(int x) : v(x) {} };
template <class U> int operator*(const TpXK&, const U&) { return 1; }
inline int operator*(const TpXK&, long) { return 2; }
struct TpYB { int w; explicit TpYB(int x) : w(x) {} };
struct TpXB { int v; explicit TpXB(int x) : v(x) {} };
template <class U> int operator*(const TpXB&, U) { return 1; }
inline int operator*(const TpXB&, const TpYB&) { return 2; }
namespace tpn {
struct XC { int v; explicit XC(int x) : v(x) {} };
template <class C, class U> int operator*(const C&, U) { return 1; }
inline int operator*(const XC&, long) { return 2; }
}
namespace tpr {
struct RT { int v; explicit RT(int x) : v(x) {} };
template <class U> int operator*(U, const RT&) { return 1; }
inline int operator*(long, const RT&) { return 2; }
}
// TPLRIV r4: a const pointee deduces through `U*` (U = const int) and `const U*` (U = int).
struct TpXP { int v; explicit TpXP(int x) : v(x) {} };
template <class U> int operator*(const TpXP&, U*) { return 1; }
inline int operator*(const TpXP&, const void*) { return 2; }
struct TpXV { int v; explicit TpXV(int x) : v(x) {} };
template <class U> int operator*(const TpXV&, const U*) { return 1; }
inline int operator*(const TpXV&, const void*) { return 2; }
}
#if defined(_WIN32)
#define CXXCONV_WIDE_MACRO 6LL
#define CXXCONV_WIDE_BIG 5000000000LL
#else
#define CXXCONV_WIDE_MACRO 6L
#define CXXCONV_WIDE_BIG 5000000000L
#endif
// CXXBRACE: class sources whose conversion operator yields long / short, and a short field aggregate.
namespace cxxconv {
#if defined(_WIN32)
struct LongSrc { long long value; explicit LongSrc(long long v) : value(v) {} operator long long() const { return value; } };
#else
struct LongSrc { long value; explicit LongSrc(long v) : value(v) {} operator long() const { return value; } };
#endif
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
struct FnKS { static constexpr double SD = 2.5; };
constexpr double FnKZ = 0.0;
constexpr double FnKBig = 1e300;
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
struct CxxOvfPairCtor { int a; short b; CxxOvfPairCtor(int x, short y) : a(x), b(y) {} };
// NEWOVF r2: new-brace element checks against a pointer+scalar, float, bool, unsigned char, unscoped enum.
struct NvPtrShort { int k; NvPtrShort(int* p, short s) : k(s) {} };
struct NvFloatCtor { float v; NvFloatCtor(float x) : v(x) {} };
struct NvBoolCtor { bool v; NvBoolCtor(bool x) : v(x) {} };
struct NvUcharCtor { unsigned char v; NvUcharCtor(unsigned char x) : v(x) {} };
enum NvEnum { NvEnumOne = 1 };
enum NvEnumBig { NvEnumBigV = 70000 };
struct NvEnumShort { short v; NvEnumShort(short x) : v(x) {} };
// NEWOVF r3: an overloaded ctor set with no unique parameter; unsigned widths above 8 bits.
struct NvShortOrPtr { int k; NvShortOrPtr(short) : k(1) {} NvShortOrPtr(int*) : k(2) {} };
struct NvUintCtor { unsigned v; NvUintCtor(unsigned x) : v(x) {} };
struct NvUshortCtor { unsigned short v; NvUshortCtor(unsigned short x) : v(x) {} };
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

// SCTCLS: mixed class/scoped-enum conditional conversions follow [expr.cond].
namespace cxxconv {
enum class SctclsSE : int { A = 1, B = 2 };
struct SctclsHasOp {
    int value;
    explicit SctclsHasOp(int v) : value(v) {}
    operator SctclsSE() const { return static_cast<SctclsSE>(value); }
};
struct SctclsFromSE {
    int value;
    SctclsFromSE(SctclsSE v) : value(static_cast<int>(v) + 10) {}
};
struct SctclsBoth {
    int value;
    SctclsBoth(SctclsSE v) : value(static_cast<int>(v)) {}
    operator SctclsSE() const { return static_cast<SctclsSE>(value); }
};
struct SctclsIntOnly {
    int value;
    operator int() const { return value; }
};
inline SctclsSE sctclsMakeA() { return SctclsSE::A; }
inline SctclsHasOp sctclsMakeHasB() { return SctclsHasOp(2); }
inline SctclsFromSE sctclsMakeFromB() { return SctclsFromSE(SctclsSE::B); }
inline SctclsBoth sctclsMakeBoth() { return SctclsBoth(SctclsSE::A); }
inline SctclsIntOnly sctclsMakeIntOnly() { return SctclsIntOnly{1}; }
inline int sctclsReadSE(SctclsSE v) { return static_cast<int>(v); }
inline int sctclsReadFromSE(SctclsFromSE v) { return v.value; }
inline int sctclsPick(SctclsSE v) { return 100 + sctclsReadSE(v); }
inline int sctclsPick(SctclsHasOp v) { return 300 + v.value; }
inline int sctclsPick(SctclsFromSE v) { return 200 + sctclsReadFromSE(v); }
// Ref-qualified conversion: an lvalue arm binds operator&, a temporary arm operator&&.
struct SctclsRefQ {
    int value;
    operator SctclsSE() & { return SctclsSE::A; }
    operator SctclsSE() && { return SctclsSE::B; }
};
inline SctclsRefQ sctclsMakeRefQ() { return SctclsRefQ{0}; }
// Counted class (non-trivial copy/move/dtor): counts = ctor*1000 + copy*100 + move*10 + dtor.
inline int sctclsCntCounts[4] = { 0, 0, 0, 0 };
struct SctclsCnt {
    int value;
    SctclsCnt(SctclsSE v) : value(static_cast<int>(v) + 10) { ++sctclsCntCounts[0]; }
    SctclsCnt(const SctclsCnt& o) : value(o.value) { ++sctclsCntCounts[1]; }
    SctclsCnt(SctclsCnt&& o) : value(o.value) { ++sctclsCntCounts[2]; }
    ~SctclsCnt() { ++sctclsCntCounts[3]; }
};
inline SctclsCnt sctclsMakeCnt() { return SctclsCnt(SctclsSE::B); }
inline int sctclsCntCode() {
    return sctclsCntCounts[0] * 1000 + sctclsCntCounts[1] * 100
        + sctclsCntCounts[2] * 10 + sctclsCntCounts[3];
}
inline void sctclsCntReset() { for (int& c : sctclsCntCounts) c = 0; }
inline int sctclsRdC(const SctclsCnt& c) { return c.value; }
inline int sctclsRdCv(SctclsCnt c) { return c.value; }
// Converts from a scoped enum only through a constructor template.
struct SctclsTmpl {
    int value;
    template <class T> SctclsTmpl(T t) : value(static_cast<int>(t) + 50) {}
};
inline SctclsTmpl sctclsMakeTmpl() { return SctclsTmpl(2); }
inline int sctclsRdT(SctclsTmpl t) { return t.value; }
}
namespace cxxconvlq {
struct LQ { explicit operator bool() & { return false; } };
inline LQ& LQL() { static LQ n; return n; }
inline LQ&& LQX() { return static_cast<LQ&&>(LQL()); }
struct LQD : LQ { };
inline LQD& LQDL() { static LQD n; return n; }
inline LQD&& LQDX() { return static_cast<LQD&&>(LQDL()); }
struct UQ { explicit operator bool() { return false; } };
inline UQ&& UQX() { static UQ u; return static_cast<UQ&&>(u); }
struct BQ { explicit operator bool() & { return false; } explicit operator bool() && { return true; } };
inline BQ&& BQX() { static BQ b; return static_cast<BQ&&>(b); }
struct OI { operator int() & { return 1; } };
inline OI&& OILX() { static OI o; return static_cast<OI&&>(o); }
// MVCOND: a const & conversion binds an xvalue; `&&` deleted next to `&` stays the deleted-function error.
struct CBQ { explicit operator bool() const & { return true; } };
inline CBQ&& CBQX() { static CBQ c; return static_cast<CBQ&&>(c); }
struct CIQ { operator int() const & { return 3; } };
struct DLQ { explicit operator bool() & { return true; } explicit operator bool() && = delete; };
struct CVQ { operator bool() const volatile & { return true; } };
// DELQ: a deleted & conversion next to a const & one. An lvalue picks the deleted one; an xvalue or a const
// receiver binds only the const & one (clang++ -std=c++20).
struct DLCQ { explicit operator bool() & = delete; explicit operator bool() const & { return true; } };
inline DLCQ DLCQV() { return DLCQ{}; }
inline DLCQ&& DLCQX() { static DLCQ c; return static_cast<DLCQ&&>(c); }
struct DLOQ { explicit operator bool() & = delete; };
inline DLOQ DLOQV() { return DLOQ{}; }
// DELTPL: a deleted conversion template wins for a non-const lvalue; const & is used on xvalues.
struct DTT { template <class T> operator T() & = delete; operator bool() const & { return true; } };
struct DTTLive { template <class T> operator T() & { return T{}; } operator bool() const & { return true; } };
struct DTTUnqualified { template <class T> operator T() = delete; operator bool() const & { return true; } };
struct DTTUnqualifiedBool { template <class T> operator T() & = delete; operator bool() const { return true; } };
struct DTTBase { template <class T> operator T() & = delete; operator bool() const & { return true; } };
struct DTTBaseDerived : DTTBase {};
struct DTTDerived : DTT {};
struct DTTTwo { template <class T> operator T() & = delete; template <class T> operator T*() & = delete; operator bool() const & { return true; } };
struct DTTRef { template <class T> operator T&() & = delete; operator bool() const & { return true; } };
struct DTTRequires { template <class T> requires (sizeof(T) == 1) operator T() & = delete; operator bool() const & { return true; } };
struct DTTPrivate { private: template <class T> operator T() & = delete; public: operator bool() const & { return true; } };
struct DTTReverse { template <class T> operator T() & { return T{}; } operator bool() const & = delete; };
struct DTTProtected { protected: template <class T> operator T() & { return T(1); } public: operator bool() const & { return true; } };
struct DTTIntLive { template <class T> operator T() = delete; operator int() { return 5; } };
// DELCAST: a non-template `operator int() &` ties the deleted template; clang picks the non-template.
struct DTTCastPick { template <class T> operator T() & = delete; operator int() & { return 7; } };
struct DTTTarget {};
// DELPTR accept-set: the live pointer template returns a distinct non-null marker per target.
struct DTTLivePointer {
    template <class T> operator T*() & { static int marker; return reinterpret_cast<T*>(&marker); }
    operator bool() const & { return true; }
};
struct DTTLiveBase { template <class T> operator T() & { return T(1); } };
struct DTTPrivateBase : private DTTLiveBase { public: operator bool() const & { return true; } };
// DELPTR: a live `operator T()` template returns T() for T = double* (a null pointer), never a double.
struct DTTLiveAll { template <class T> operator T() { return T(); } };
// DELPTR r3: a const pointee selects the const specialization. Each specialization returns a
// slot tagged by its own pointee constness: slot 0 = non-const, slot 1 = const.
inline int dttConstPtrTags[2];
template <class T> struct DTTPointeeSlot { static constexpr int value = 0; };
template <class T> struct DTTPointeeSlot<const T> { static constexpr int value = 1; };
template <class T> struct DTTValueSlot { static constexpr int value = 0; };
template <class T> struct DTTValueSlot<const T*> { static constexpr int value = 1; };
struct DTTConstPointerTag { template <class T> operator T*() & { return reinterpret_cast<T*>(&dttConstPtrTags[DTTPointeeSlot<T>::value]); } };
template <class T> struct DTTIsPointer { static constexpr bool value = false; };
template <class T> struct DTTIsPointer<T*> { static constexpr bool value = true; };
struct DTTConstValueTag {
    template <class T> operator T() & {
        if constexpr (DTTIsPointer<T>::value) return reinterpret_cast<T>(&dttConstPtrTags[DTTValueSlot<T>::value]);
        else return T();
    }
};
inline int dttSlotOf(const void* p) { return p == &dttConstPtrTags[1] ? 1 : 0; }
// DELPTR r4: volatile pointee parameters; a conversion template must not reach them (refused, not wrong).
inline int dttTakeVolatile(volatile int* p) { return p != nullptr ? 1 : 0; }
inline int dttTakeCVolatile(const volatile int* p) { return p != nullptr ? 2 : 0; }
// DELPTR3: non-template live conversions retain their selected operator across pointer conversions.
inline int dptr3DeepValue = 0;
inline int* dptr3DeepSlot = &dptr3DeepValue;
inline int dptr3VoidValue = 0;
inline int dptr3Selection = 0;
struct DPtr3Deep { operator int**() const { dptr3Selection = 1; return &dptr3DeepSlot; } };
struct DPtr3Void { operator void*() const { dptr3Selection = 2; return &dptr3VoidValue; } };
inline void dptr3Reset() { dptr3Selection = 0; }
inline int dptr3DeepPP(int** p) { return (p == &dptr3DeepSlot ? 10 : 0) + dptr3Selection; }
inline int dptr3DeepVoid(void* p) { return (p == static_cast<void*>(&dptr3DeepSlot) ? 10 : 0) + dptr3Selection; }
inline int dptr3DeepCVoid(const void* p) { return (p == static_cast<const void*>(&dptr3DeepSlot) ? 10 : 0) + dptr3Selection; }
inline int dptr3DeepP(int* p) { return (p == reinterpret_cast<int*>(&dptr3DeepSlot) ? 10 : 0) + dptr3Selection; }
inline int dptr3VoidPP(int** p) { return (p == static_cast<int**>(static_cast<void*>(&dptr3VoidValue)) ? 10 : 0) + dptr3Selection; }
inline int dptr3VoidVoid(void* p) { return (p == static_cast<void*>(&dptr3VoidValue) ? 10 : 0) + dptr3Selection; }
inline int dptr3VoidCVoid(const void* p) { return (p == static_cast<const void*>(&dptr3VoidValue) ? 10 : 0) + dptr3Selection; }
inline int dptr3VoidP(int* p) { return (p == static_cast<int*>(&dptr3VoidValue) ? 10 : 0) + dptr3Selection; }
}
namespace cxxconvcn {
struct CN { explicit operator bool() { return false; } };
inline const CN& CNL() { static CN n; return n; }
inline const CN&& CNX() { return static_cast<const CN&&>(CNL()); }
}
