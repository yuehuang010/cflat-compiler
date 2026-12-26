#pragma once
// CXVAR r1: no header function pointer type has the shape int(std::complex<float>, int, int), so a
// function<> variable of that shape handed to C++ is refused (every route, not only a bare name).
#include <complex>
#include <functional>
template <class F> inline int cxv_tpl(F f) { return f(std::complex<float>(1.5f, 2.5f), 7, 1); }
inline int cxv_fn(std::function<int(std::complex<float>, int, int)> f) { return f({1.5f, 2.5f}, 7, 1); }
// A parameter, not a field: a stored std::function of this shape would declare it to the walk.
struct CxvBag {
    int add(std::function<int(std::complex<float>, int, int)> f) { return f({1.5f, 2.5f}, 7, 1); }
};
struct CxvHold {
    int r = 0;
    template <class F> explicit CxvHold(F f) : r(f(std::complex<float>(1.5f, 2.5f), 7, 1)) {}
};
