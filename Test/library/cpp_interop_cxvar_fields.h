#pragma once
// CXVAR r2 fixtures: C++ records whose function-pointer members take a std.complex by value.
// Their shapes are declared only here, so a CFlat callback needs the plan the header walk builds.
#include <complex>
#include <functional>
#include <vector>

namespace cxvf {
struct Holder2 { int (*g)(std::complex<double>, int) = nullptr; int go() const { return g(std::complex<double>(1.5, 2.5), 7); } };
struct Holder3 { std::function<int(std::complex<double>, int)> g; int go() const { return g(std::complex<double>(1.5, 2.5), 7); } };
template <class F> struct Wrap { F f = nullptr; int go() const { return f(std::complex<double>(1.5, 2.5), 7); } };
using WrapFn = Wrap<int (*)(std::complex<double>, int)>;
struct Pair { int (*g[2])(std::complex<double>, int); int go() const { return g[1](std::complex<double>(1.5, 2.5), 7); } };
struct Reg { static int (*sfn)(std::complex<double>, int); static int call() { return sfn(std::complex<double>(1.5, 2.5), 7); } };
inline int (*Reg::sfn)(std::complex<double>, int) = nullptr;
inline int (*gfn)(std::complex<double>, int) = nullptr;
inline int gcall() { return gfn(std::complex<double>(1.5, 2.5), 7); }
// CXVAR r3: shapes only a completed template instance, or a slot lowered later than a field, names.
template <class T> struct Inst { int (*g)(std::complex<T>, long) = nullptr; int go() const { return g(std::complex<T>(1.5, 2.5), 7L); } };
using InstF = Inst<float>;
template <class F> struct Any { F f = nullptr; };
using AnyFn = Any<int (*)(std::complex<float>, int, int, int)>;
inline int runAny(const AnyFn& a) { return a.f(std::complex<float>(1.5f, 2.5f), 3, 4, 0); }
struct Vec { std::vector<int (*)(std::complex<float>, short)> v; int go() const { return v[0](std::complex<float>(1.5f, 2.5f), 7); } };
struct Ctor { int (*g)(std::complex<float>, unsigned); explicit Ctor(int (*x)(std::complex<float>, unsigned)) : g(x) {} int go() const { return g(std::complex<float>(1.5f, 2.5f), 7u); } };
template <class F> int call(F f) { return f(3, 4.0); }
}
