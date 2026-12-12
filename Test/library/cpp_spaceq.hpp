#include <compare>
#include <cstddef>
namespace spaceq {
inline int se(int value) { return value; }

// Implicit ctor, conversion operator, defaulted == and member <=>.
struct RS {
    int v;
    RS(int value) : v(value) {}
    operator int() const { return v; }
    bool operator==(const RS&) const = default;
    auto operator<=>(const RS&) const = default;
};

// Same, explicit ctor.
struct RSE {
    int v;
    explicit RSE(int value) : v(value) {}
    operator int() const { return v; }
    bool operator==(const RSE&) const = default;
    auto operator<=>(const RSE&) const = default;
};

// Implicit ctor, no conversion operator.
struct RSN {
    int v;
    RSN(int value) : v(value) {}
    bool operator==(const RSN&) const = default;
    auto operator<=>(const RSN&) const = default;
};

// Implicit ctor and conversion, user-written ==, defaulted <=>.
struct RSU {
    int v;
    RSU(int value) : v(value) {}
    operator int() const { return v; }
    bool operator==(const RSU& o) const { return v == o.v; }
    auto operator<=>(const RSU&) const = default;
};

// Free (friend) defaulted == and <=>.
struct RSF {
    int v;
    RSF(int value) : v(value) {}
    operator int() const { return v; }
    friend bool operator==(const RSF&, const RSF&) = default;
    friend auto operator<=>(const RSF&, const RSF&) = default;
};

// Explicit ctor, implicit conversion to long, defaulted == and <=>.
struct RSL {
    long v;
    explicit RSL(int value) : v(value) {}
    operator long() const { return v; }
    bool operator==(const RSL&) const = default;
    auto operator<=>(const RSL&) const = default;
};

// Explicit ctor and explicit conversion to int (no implicit scalar path).
struct RSX {
    int v;
    explicit RSX(int value) : v(value) {}
    explicit operator int() const { return v; }
    bool operator==(const RSX&) const = default;
};

// Implicit conversion to int; member == takes RSE only (explicit ctor).
struct RSM {
    int v;
    RSM(int value) : v(value) {}
    operator int() const { return v; }
    bool operator==(const RSE& o) const { return v == o.v; }
};

// The explicit ctor is not a candidate for the free overload's int -> RE parameter.
struct RE {
    int v;
    explicit RE(int value) : v(value) {}
    operator int() const { return v; }
};
inline bool operator<(const RE&, const RE&) { return false; }
}

// Namespace of its own: a free operator template is viable for any right operand.
namespace spaceqt {
struct RT {
    int v;
    explicit RT(int value) : v(value) {}
    operator int() const { return v; }
};
template <class T> bool operator<(const RT&, T) { return false; }
}

// An unrelated class with an implicit ctor and its own operator< beside an explicit-ctor class.
namespace spaceqc {
struct RE {
    int v;
    explicit RE(int value) : v(value) {}
    operator int() const { return v; }
};
inline bool operator<(const RE&, const RE&) { return false; }
struct U {
    int v;
    U(int value) : v(value) {}
};
inline bool operator<(const U&, const U&) { return false; }
}

// Only operator int and no operator>: a same-class built-in relational reaches the built-in via operator int.
namespace spaceqa {
struct RA {
    int v;
    explicit RA(int value) : v(value) {}
    operator int() const { return v; }
};
}

// RW: free operator>(const RW&, int) takes the right operand as scalar; RX: operator>(int, const RX&) only.
namespace spaceqw {
struct RW {
    int v;
    explicit RW(int value) : v(value) {}
    operator int() const { return v; }
};
inline bool operator>(const RW&, int) { return true; }
struct RX {
    int v;
    explicit RX(int value) : v(value) {}
    operator int() const { return v; }
};
inline bool operator>(int, const RX&) { return true; }
}

// Record-record relational ranking: user operators and the built-in via operator int rank together (clang).
namespace spaceqk {
inline int calls = 0;
struct RK {
    int v;
    explicit RK(int value) : v(value) {}
    operator int() const { ++calls; return v; }
};
struct RW4 {
    int v;
    explicit RW4(int value) : v(value) {}
    operator int() const { return v; }
};
inline bool operator>(const RW4&, int) { return true; }
inline bool operator>(const RW4&, double) { return false; }
struct RU {
    unsigned v;
    explicit RU(unsigned value) : v(value) {}
    operator unsigned() const { return v; }
};
struct RS {
    int v;
    explicit RS(int value) : v(value) {}
    operator int() const { return v; }
};
// Both directions viable for a same-class pair: ambiguous.
struct RW2 {
    int v;
    explicit RW2(int value) : v(value) {}
    operator int() const { return v; }
};
inline bool operator>(const RW2&, int) { return true; }
inline bool operator>(int, const RW2&) { return true; }
// (const RWL&, long) is better for the left operand, the built-in (int, int) for the right: ambiguous.
struct RWL {
    int v;
    explicit RWL(int value) : v(value) {}
    operator int() const { return v; }
};
inline bool operator>(const RWL&, long) { return true; }
}

namespace spaceqo {
// RB: template operator<(const RB&, T) beside the non-template operator<(const RB&, const RB&).
struct RB {
    int v;
    explicit RB(int value) : v(value) {}
    operator int() const { return v; }
};
template <class T> bool operator<(const RB&, T) { return true; }
inline bool operator<(const RB&, const RB&) { return false; }
// TO: template-only operator<.
struct TO {
    int v;
    explicit TO(int value) : v(value) {}
    operator int() const { return v; }
};
template <class T> bool operator<(const TO&, T) { return true; }
// RN: operator int and an explicit-only ctor; the CFlat test defines operator-(RN, RN).
struct RN {
    int v;
    explicit RN(int value) : v(value) {}
    operator int() const { return v; }
};
struct PlusExplicit {
    int v;
    explicit PlusExplicit(int value) : v(value) {}
};
struct PlusImplicit {
    int v;
    PlusImplicit(int value) : v(value) {}
};
// E: unscoped enum; an int reaches it through no implicit conversion in C++ or CFlat.
enum E { EZero = 0, EOne = 1 };
// RD: same shape as RN; the CFlat test defines operator-(RD, double) beside nothing else.
struct RD {
    int v;
    explicit RD(int value) : v(value) {}
    operator int() const { return v; }
};
// BOTHCONV: operator const char* and operator int; clang's `c + 5` takes operator int (12).
struct BothConv {
    int v;
    explicit BothConv(int value) : v(value) {}
    operator const char*() const { return "abc"; }
    operator int() const { return v; }
};

inline char ptrOnlyText[] = "abcdefgh";
inline int ptrOnlyNumbers[] = { 10, 20, 30, 40, 50 };
inline const char* ptrOnlyConstText = ptrOnlyText;

struct PtrConstOnly { operator const char*() const { return ptrOnlyText + 2; } };
struct PtrMutableOnly { operator char*() const { return ptrOnlyText + 2; } };
struct PtrIntOnly { operator int*() const { return ptrOnlyNumbers + 1; } };
inline int ptrTwoISelected = 0;
struct PtrTwoI {
    operator int() const { ptrTwoISelected = 1; return 1; }
    // The exact ptrdiff_t conversion: long on LP64, long long on LLP64.
#if defined(_WIN32)
    operator long long() const { ptrTwoISelected = 2; return 1; }
#else
    operator long() const { ptrTwoISelected = 2; return 1; }
#endif
};
struct PtrOneL { operator long() const { return 2; } };
// PTRIDX: unsigned and bool sole conversions must zero-extend at a built-in pointer step.
inline unsigned char ptrBigBytes[300];
struct UCharOnly { operator unsigned char() const { return 200; } };
struct UShortOnly { operator unsigned short() const { return 40000; } };
struct UIntOnly { operator unsigned int() const { return 0x80000000u; } };
struct BoolOnly { operator bool() const { return true; } };
// ARRIDX: a class index into a fixed array or built-in pointer step (clang: an exact ptrdiff_t
// conversion wins; a floating conversion ties any other integral one, refused).
inline int arrIdxArr[4] = { 10, 20, 30, 40 };
struct ArrIdxHolder { int f[4]; };
struct ArrIdxLong { operator long() const { return 3; } };
struct ArrIdxIntLong { operator int() const { return 1; } operator std::ptrdiff_t() const { return 3; } };
struct ArrIdxUInt { operator unsigned() const { return 3u; } };
struct ArrIdxIntDouble { operator int() const { return 2; } operator double() const { return 2.0; } };
struct ArrIdxLongDouble { operator std::ptrdiff_t() const { return 3; } operator double() const { return 2.0; } };
struct ArrIdxIntLongDouble { operator int() const { return 2; } operator std::ptrdiff_t() const { return 2; } operator double() const { return 2.0; } };
// F2 (ARRIDX r1): exact ptrdiff_t pick beats the floating one at p - t; the int pick ties with it.
struct ArrIdxLongDoubleConstInt { operator std::ptrdiff_t() const { return 1; } operator double() const { return 2.0; } operator const int*() const { return nullptr; } };
struct ArrIdxIntDoubleConstInt { operator int() const { return 1; } operator double() const { return 2.0; } operator const int*() const { return nullptr; } };
struct ArrIdxBoolDouble { operator bool() const { return true; } operator double() const { return 2.0; } };
struct ArrIdxIntChar { operator int() const { return 2; } operator const char*() const { return "xyz"; } };
// ICP: {int, const char*} class; the comparison and difference cells select by the conversion taken.
inline int ptrIcpSelected = 0;
struct PtrIcpIntChar {
    operator int() const { ptrIcpSelected = 1; return 5; }
    operator const char*() const { ptrIcpSelected = 2; return ptrOnlyText + 2; }
};
struct PtrDoubleChar {
    operator double() const { ptrIcpSelected = 1; return 5.0; }
    operator const char*() const { ptrIcpSelected = 2; return ptrOnlyText + 2; }
};
inline volatile int* ptrOnlyVolatileRows[] = { ptrOnlyNumbers, ptrOnlyNumbers + 1 };
struct PtrVolatileRowsConv { operator volatile int**() const { return ptrOnlyVolatileRows; } };
inline volatile int** PointerVolatileRows() { return ptrOnlyVolatileRows; }
inline int* volatile ptrOnlyVolatilePointerRows[] = { ptrOnlyNumbers, ptrOnlyNumbers + 1 };
struct PtrVolatilePointerRowsConv { operator int* volatile*() const { return ptrOnlyVolatilePointerRows; } };
inline int* volatile* PointerVolatilePointerRows() { return ptrOnlyVolatilePointerRows; }
struct PtrBothZero {
    operator const char*() const { return ptrOnlyText + 2; }
    operator int() const { return 0; }
};
struct PtrVoidOnlyConv { operator void*() const { return ptrOnlyText + 2; } };
struct PtrConstMutableConv {
    operator const char*() const { ptrIcpSelected = 2; return ptrOnlyText + 2; }
    operator char*() const { ptrIcpSelected = 3; return ptrOnlyText + 2; }
};
// ICP3: cv-distinct pointer conversion pairs; a member operator> / free operator< beside a pointer conversion.
struct PtrMutableVolatileConv {
    operator char*() const { ptrIcpSelected = 3; return ptrOnlyText + 2; }
    operator volatile char*() const { ptrIcpSelected = 4; return ptrOnlyText + 2; }
};
struct PtrConstVolatileConv {
    operator const char*() const { ptrIcpSelected = 2; return ptrOnlyText + 2; }
    operator volatile char*() const { ptrIcpSelected = 4; return ptrOnlyText + 2; }
};
inline volatile char* ptrOnlyVolatileText = ptrOnlyText + 2;
inline const volatile char* ptrOnlyCvText = ptrOnlyText;
struct PtrMemberGreater {
    operator const char*() const { ptrIcpSelected = 2; return ptrOnlyText + 2; }
    bool operator>(const char*) const { ptrIcpSelected = 9; return true; }
};
struct PtrFreeLess { operator const char*() const { ptrIcpSelected = 2; return ptrOnlyText + 2; } };
inline bool operator<(const char*, const PtrFreeLess&) { ptrIcpSelected = 7; return true; }

inline long PointerLong() { return 1; }
inline char PointerChar() { return 1; }
inline std::ptrdiff_t PointerDiff() { return 1; }
inline const char* PointerLiteral() { return "xy"; }
inline const char* PointerSameArray() { return ptrOnlyText + 6; }
inline int PointerRead(const char* value) { return value[0]; }
inline int PointerRead(char* value) { return value[0]; }
inline int PointerRead(int* value) { return *value; }
inline int* ptrOnlyRows[] = { ptrOnlyNumbers, ptrOnlyNumbers + 3 };
inline int** PointerRows() { return ptrOnlyRows; }
inline int** ptrOnlyPlanes[] = { ptrOnlyRows, ptrOnlyRows + 1 };
struct PtrRowsConv { operator int**() const { return ptrOnlyRows; } };
struct PtrRowsConstConv { operator int* const*() const { return ptrOnlyRows; } };
struct PtrPlanesConv { operator int***() const { return ptrOnlyPlanes; } };
inline void* ptrOnlyVoids[] = { ptrOnlyNumbers, ptrOnlyNumbers + 3 };
struct PtrVoidsConv { operator void**() const { return ptrOnlyVoids; } };
struct PtrRowsConstIntConv { operator const int**() const { return (const int**)ptrOnlyRows; } };
}
// ICP3: namespace operator- templates over any `T*` beside a class that reaches the built-in difference.
namespace spaceqtpl {
inline char tplText[] = "abcdefgh";
struct TplRight { int v = 0; };
template <class T> int operator-(T*, const TplRight&) { return 41; }
template <class T> int operator-(const T*, const TplRight&) { return 40; }
struct TplConstConv { operator const char*() const { return tplText + 2; } };
}
// ICP4: pointer-left / class-left `<=>`, string-literal left, and composite `int**` comparisons through a conversion.
namespace spaceqicp4 {
struct OneChar { operator const char*() const { spaceqo::ptrIcpSelected = 2; return spaceqo::ptrOnlyText + 2; } };
struct TwoChar {
    operator const char*() const { spaceqo::ptrIcpSelected = 2; return spaceqo::ptrOnlyText + 2; }
    operator int() const { spaceqo::ptrIcpSelected = 1; return 5; }
};
struct IntPtrConv { operator int*() const { return spaceqo::ptrOnlyNumbers + 2; } };
struct ConstRows { operator const int* const*() const { return spaceqo::ptrOnlyRows; } };
struct ConstRowsNext { operator const int* const*() const { return spaceqo::ptrOnlyRows + 1; } };
// ICP4 round 2: reversed composite cells (the class on either side), void* composite, and a no-operator probe.
inline const int** icpCRows = (const int**)spaceqo::ptrOnlyRows;
inline const int* const* icpCCRows = (const int* const*)spaceqo::ptrOnlyRows;
inline void* icpVoidNumbers = spaceqo::ptrOnlyNumbers;
struct IntStarHead { operator int*() const { return spaceqo::ptrOnlyNumbers; } };
struct IntRowsNext { operator int**() const { return spaceqo::ptrOnlyRows + 1; } };
struct NoOps { int k = 0; };
// ICP4 round 3: a side-effect counter on the conversion (clang calls it once per comparison), and a
// class with int* and void* conversions that records which one the comparison took.
inline int convCountP = 0;
struct CountPtr { operator int*() const { convCountP = convCountP + 1; return spaceqo::ptrOnlyNumbers; } };
inline int tivSel = 0;
struct TIV {
    operator int*() const { tivSel = 1; return spaceqo::ptrOnlyNumbers; }
    operator void*() const { tivSel = 2; return spaceqo::ptrOnlyNumbers; }
};
// TPSS: class/class comparison values and conversion counts for the builtin pointer path.
inline int tpssConvTP = 0;
inline int tpssConvTCP = 0;
inline int tpssConvTV = 0;
inline int tpssConvRows = 0;
struct TpssTP { operator int*() const { ++tpssConvTP; return spaceqo::ptrOnlyNumbers + 1; } };
struct TpssTCP { operator const int*() const { ++tpssConvTCP; return spaceqo::ptrOnlyNumbers + 2; } };
struct TpssTV { operator void*() const { ++tpssConvTV; return spaceqo::ptrOnlyNumbers + 3; } };
struct TpssRows { operator int**() const { ++tpssConvRows; return spaceqo::PointerRows(); } };
inline void* tpssRowsVoid = spaceqo::PointerRows();
inline long tpssLongs[] = { 1, 2, 3, 4 };
struct TpssLongPtr { operator long*() const { return tpssLongs; } };
struct TpssBothPtr {
    operator int*() const { return spaceqo::ptrOnlyNumbers; }
    operator long*() const { return tpssLongs; }
};
using TpssFunction = void(*)();
inline void TpssFunctionTarget() {}
inline TpssFunction tpssFunction = TpssFunctionTarget;
struct TpssFunctionPtr { operator TpssFunction() const { return tpssFunction; } };
}
namespace spaceqrelun {
struct RelunRN {
    int v;
    explicit RelunRN(int value) : v(value) {}
    operator int() const { return v; }
};
struct RelunRI {
    int v;
    explicit RelunRI(int value) : v(value) {}
    operator int() const { return v; }
};
// RELCONVE: C++ free (class, long) operators beside the built-in reached through operator int.
struct RelunRC {
    int v;
    explicit RelunRC(int value) : v(value) {}
    operator int() const { return v; }
};
inline bool operator<(RelunRC, long) { return false; }
inline bool operator==(RelunRC, long) { return true; }
inline bool operator<=(const RelunRC&, const long&) { return false; }
// RELCONVE: no conversion; CFlat (int)+(long) / (int)+(char) operators rank a bool operand to int.
struct RelunRB { int v; explicit RelunRB(int value) : v(value) {} };
struct RelunRB2 { int v; explicit RelunRB2(int value) : v(value) {} };
}
// RDDERIV: RN with a derived class RD (RD : RN, ctor uses RN(int)); clang declares RN's implicit copy/move ctors.
namespace spaceqd {
struct RN {
    int v;
    explicit RN(int value) : v(value) {}
    operator int() const { return v; }
};
struct RD : RN {
    explicit RD(int value) : RN(value) {}
};
// RDDERIV r2: PC takes int explicitly and a class (RN) by a non-copy converting ctor.
struct PC {
    int v;
    explicit PC(int value) : v(value) {}
    PC(const RN& r) : v(r.v) {}
    operator int() const { return v; }
};
// RDDERIV r3: all-defaulted class-parameter ctor is still one-argument callable.
struct PC2 {
    int v;
    explicit PC2(int value) : v(value) {}
    PC2(const RN& r = RN(0)) : v(r.v) {}
    operator int() const { return v; }
};
inline int bvopCopies = 0;
inline int bvopDtors = 0;
inline int bvopMoves = 0;
inline void bvopReset() { bvopCopies = 0; bvopDtors = 0; bvopMoves = 0; }
inline int bvopCopyCount() { return bvopCopies; }
inline int bvopDtorCount() { return bvopDtors; }
inline int bvopMoveCount() { return bvopMoves; }
struct PBTrivial { int v; PBTrivial(int value = 0) : v(value) {} };
struct PB {
    int v;
    PB(int value = 0) : v(value) {}
    PB(const PB& other) : v(other.v) { ++bvopCopies; }
};
struct PBDtor {
    int v;
    PBDtor(int value = 0) : v(value) {}
    PBDtor(const PBDtor& other) : v(other.v) { ++bvopCopies; }
    ~PBDtor() { ++bvopDtors; }
};
struct PBDeleted {
    int v;
    PBDeleted(int value = 0) : v(value) {}
    PBDeleted(const PBDeleted&) = delete;
    ~PBDeleted() { ++bvopDtors; }
};
struct PBMoveOnly {
    int v;
    PBMoveOnly(int value = 0) : v(value) {}
    PBMoveOnly(const PBMoveOnly&) = delete;
    PBMoveOnly(PBMoveOnly&& other) noexcept : v(other.v) { ++bvopMoves; }
    ~PBMoveOnly() { ++bvopDtors; }
};
inline PBTrivial makePBTrivial(int value) { return PBTrivial(value); }
inline PB makePB(int value) { return PB(value); }
inline PBDtor makePBDtor(int value) { return PBDtor(value); }
inline PBDeleted makePBDeleted(int value) { return PBDeleted(value); }
inline PBMoveOnly makePBMoveOnly(int value) { return PBMoveOnly(value); }
}
// DERIVOP: derived operands at CFlat by-value base parameters (operators, calls, converting ctors).
// EM puts EN second (nonzero base offset); EC counts copies so the slice runs the base copy ctor.
namespace spaceqe {
struct EN {
    int v;
    explicit EN(int value) : v(value) {}
    operator int() const { return v; }
};
struct EP { int pad[3]; EP() : pad{1, 2, 3} {} };
struct EM : EP, EN { int extra; explicit EM(int value) : EN(value), extra(99) {} };
struct ED : EN { explicit ED(int value) : EN(value) {} };
inline int ec_copies = 0;
struct EC {
    int v;
    explicit EC(int value) : v(value) {}
    EC(const EC& other) : v(other.v + 100) { ++ec_copies; }
    ~EC() {}
    operator int() const { return v; }
};
struct EE : EC { explicit EE(int value) : EC(value) {} };
struct EB { int v; explicit EB(int value) : v(value) {} EB(EN n) : v(n.v + 10) {} };
// DERIVOP r2: by-value base ctor params with the base at a non-zero offset (EM: EN after EP; EF: EC after EP).
struct EH { int v; EH(EN n) : v(n.v) {} };
struct EF : EP, EC { explicit EF(int value) : EC(value) {} };
struct EHC { int v; EHC(EC c) : v(c.v) {} };
// DERIVOP r2: a base whose copy is deleted never takes a derived value by value.
struct EDB { int v; explicit EDB(int value) : v(value) {} EDB(const EDB&) = delete; };
struct EDD : EDB { explicit EDD(int value) : EDB(value) {} };
}
namespace spaceqs {
// SCALARLHS: a scalar lhs beside a class that converts to int (user operator outranks the built-in).
struct SB { int v; explicit SB(int value) : v(value) {} operator int() const { return v; } };
struct SD : SB { explicit SD(int value) : SB(value) {} };
}
namespace spaceqr {
// SCALARLHS r3: two viable CFlat overloads with no dominating winner keep the built-in (clang ambiguous).
struct RB { int v; explicit RB(int value) : v(value) {} operator int() const { return v; } };
struct RD : RB { explicit RD(int value) : RB(value) {} };
}

// RDAMB: scalar-left ties that clang reports ambiguous.
namespace rdamb {
struct B {
    int v;
    explicit B(int value) : v(value) {}
    operator int() const { return v; }
};
struct D : B {
    explicit D(int value) : B(value) {}
};
struct C {
    int v;
    explicit C(int value) : v(value) {}
    operator int() const { return v; }
};
}
inline int operator-(int lhs, const rdamb::C& rhs) { return lhs + rhs.v; }
// SLNAT: no conversion operator and no built-in rival; clang ties (double,NC) with (long,NC) for int.
namespace slnat {
struct NC { int v; explicit NC(int value) : v(value) {} };
struct NI { int v; explicit NI(int value) : v(value) {} };
}
// SPINT: `<=>` through one scalar conversion per class; conv counts the conversion calls (clang: once each).
namespace spint {
inline int conv = 0;
struct SI { int v; SI() : v(0) {} SI(int x) : v(x) {} operator int() const { ++conv; return v; } };
struct SD2 { double v; SD2(double x) : v(x) {} operator double() const { ++conv; return v; } };
struct SL { long v; SL(long x) : v(x) {} operator long() const { ++conv; return v; } };
struct SDI { int v; SDI(int x) : v(x) {} operator double() const { ++conv; return v; } };
struct SDL { double v; SDL(double x) : v(x) {} operator int() const { ++conv; return (int)v; } };
struct SB { bool b; SB(bool x) : b(x) {} operator bool() const { ++conv; return b; } };
struct SU { unsigned v; SU(unsigned x) : v(x) {} operator unsigned() const { ++conv; return v; } };
struct SIP { int v; SIP(int x) : v(x) {} operator int() const { ++conv; return v; } operator int*() const { ++conv; return nullptr; } };
// SPINT r2: pointer-only class (no scalar) against {int, int*}; the right converts once per comparison.
inline int spintArr[3] = {10, 20, 30};
struct SP { int k; SP(int x) : k(x) {} operator int*() const { ++conv; return spintArr + k; } };
}
// SPENUM: unscoped enum conversions in `<=>` (clang: same enum, or the enum's backing type; conv counts calls).
namespace spenum {
inline int conv = 0;
enum Color { Red = 0, Green = 5, Blue = 9 };
enum Neg { NA = -1, NB = 3 };
inline Color makeColor(int value) { return (Color)value; }
struct SEC { int v; SEC(int x) : v(x) {} operator Color() const { ++conv; return (Color)v; } };
struct SEN { int v; SEN(int x) : v(x) {} operator Neg() const { ++conv; return (Neg)v; } };
struct SEI { int v; SEI(int x) : v(x) {} operator int() const { ++conv; return v; } };
struct SEIN { int v; SEIN(int x) : v(x) {} operator int() const { ++conv; return v; } };
struct SEU { unsigned v; SEU(unsigned x) : v(x) {} operator unsigned() const { ++conv; return v; } };
struct SEB { bool b; SEB(bool x) : b(x) {} operator bool() const { ++conv; return b; } };
// SPENUM r2: sub-int and long backings (C++ promotion; clang refuses mixed enum types).
enum EL : long { L1 = 1, L7 = 7 };
enum EU8 : unsigned char { U1 = 1, U7 = 7, U200 = 200 };
enum ES : short { S1 = 1, S7 = 7 };
enum EUI : unsigned { UI1 = 1, UI7 = 7 };
enum EUL : unsigned long { UL1 = 1, UL7 = 7 };
enum EU16 : unsigned short { W1 = 1, W7 = 7 };
enum ES8 : signed char { Q1 = -1, Q7 = 7 };
enum class SE { A = 1, B = 5 };
enum class SE2 { A = 2, B = 7 };
struct SEL { int v; SEL(int x) : v(x) {} operator EL() const { ++conv; return (EL)v; } };
struct SU8 { int v; SU8(int x) : v(x) {} operator EU8() const { ++conv; return (EU8)v; } };
struct SSH { int v; SSH(int x) : v(x) {} operator ES() const { ++conv; return (ES)v; } };
struct SUI { int v; SUI(int x) : v(x) {} operator EUI() const { ++conv; return (EUI)v; } };
struct SUL { int v; SUL(int x) : v(x) {} operator EUL() const { ++conv; return (EUL)v; } };
struct SW { int v; SW(int x) : v(x) {} operator EU16() const { ++conv; return (EU16)v; } };
struct SS8 { int v; SS8(int x) : v(x) {} operator ES8() const { ++conv; return (ES8)v; } };
struct SSE { int v; SSE(int x) : v(x) {} operator SE() const { ++conv; return (SE)v; } };
struct SSEPeer { int v; SSEPeer(int x) : v(x) {} operator SE() const { ++conv; return (SE)v; } };
struct SSEOther { int v; SSEOther(int x) : v(x) {} operator SE2() const { ++conv; return (SE2)v; } };
struct SDel { int v; template <class T> operator T() const = delete; };
// SPENUM3: unsigned-backed scoped and unscoped enums compare unsigned (0x80000000u > 1).
enum class SUE : unsigned { One = 1, Big = 0x80000000u };
struct SUEC { unsigned v; SUEC(unsigned x = 0) : v(x) {} operator SUE() const { ++conv; return (SUE)v; } };
enum UBig : unsigned { UB1 = 1, UB2 = 0x80000000u };
struct UBC { unsigned v; UBC(unsigned x) : v(x) {} operator UBig() const { ++conv; return (UBig)v; } };
}
