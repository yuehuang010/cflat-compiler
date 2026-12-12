#pragma once
#include "cpp_copycount.hpp"

namespace aggelide4 {
using copycount::St;

inline int gk = 0;

struct Z {
    int v;
    Z(int x) : v(x) { St::note(x); }
    Z(const Z& other) : v(other.v + 100) { ++St::copy; }
    Z(Z&& other) : v(other.v + 10) { ++St::move; }
    ~Z() { ++St::dtor; }
};

struct ZG {
    int v;
    ZG(int x) : v(x) { gk = 40; }
    ZG(const ZG& other) : v(other.v + 100) { ++St::copy; }
    ZG(ZG&& other) : v(other.v + 10) { ++St::move; }
    ~ZG() { ++St::dtor; }
};

struct ZD {
    int v;
    ZD(int x = St::note(7)) : v(x) { St::note(8); }
    ZD(const ZD& other) : v(other.v + 100) { ++St::copy; }
    ZD(ZD&& other) : v(other.v + 10) { ++St::move; }
    ~ZD() { ++St::dtor; }
};
}
