#include <compare>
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
// E: unscoped enum; an int reaches it through no implicit conversion in C++ or CFlat.
enum E { EZero = 0, EOne = 1 };
// RD: same shape as RN; the CFlat test defines operator-(RD, double) beside nothing else.
struct RD {
    int v;
    explicit RD(int value) : v(value) {}
    operator int() const { return v; }
};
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
}
