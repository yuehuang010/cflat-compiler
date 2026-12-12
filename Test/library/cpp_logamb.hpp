#pragma once
namespace logamb {
inline int pick = 0;
inline int side = 0;
inline int se(int v) { side += 1; return v; }

struct RI {
    int x;
    RI(int v) : x(v) {}
    ~RI() {}
    operator bool() const { return x != 0; }
};
inline RI operator&&(const RI& l, const RI& r) { pick = 5; return RI(l.x * r.x); }
inline RI operator||(const RI& l, const RI& r) { pick = 7; return RI(l.x + r.x); }

struct Explicit {
    int x;
    explicit Explicit(int v) : x(v) {}
    explicit operator bool() const { return x != 0; }
};

struct Exact {
    int x;
    Exact(int v) : x(v) {}
    operator bool() const { return x != 0; }
};
inline int operator&&(const Exact& l, int r) { pick = 6; return l.x + r; }
inline int operator||(const Exact& l, int r) { pick = 8; return l.x + r; }

struct OnlyBool {
    int x;
    OnlyBool(int v) : x(v) {}
    operator bool() const { return x != 0; }
};

// Explicit operator bool (contextual only) beside an implicit ctor: the exact user operator wins.
struct EB {
    int x;
    EB(int v) : x(v) {}
    explicit operator bool() const { return x != 0; }
};
inline EB operator&&(const EB& l, const EB& r) { pick = 9; return EB(l.x * r.x + 1); }

// Explicit ctor beside implicit operator bool: the exact user operator still wins.
struct EE {
    int x;
    explicit EE(int v) : x(v) {}
    operator bool() const { return x != 0; }
};
inline EE operator&&(const EE& l, const EE& r) { pick = 10; return EE(l.x * r.x + 1); }
}
