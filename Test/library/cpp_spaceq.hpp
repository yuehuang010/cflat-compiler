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
