#pragma once
// CXVAR r4: callback shapes named only by template instances. Every slot has its own shape, so no
// other declaration in the suite can make it known to the compiler first.
#include <complex>
#include <utility>

namespace cxvo {
template <class T> int cppByte(std::complex<T> p, unsigned char k) { return (int)(p.real() * 10 + p.imag()) * 10 + k; }
template <class T> struct Field { int (*g)(std::complex<T>, unsigned char) = nullptr; int (*d)(std::complex<T>, unsigned char) = &cppByte<T>; int go() const { return g(std::complex<T>(1.5f, 2.5f), 7); } };
template <class T> struct Made { int (*g)(std::complex<T>, signed char); Made(int (*f)(std::complex<T>, signed char)) : g(f) {} int go() const { return g(std::complex<T>(1.5f, 2.5f), 7); } };
template <class T> struct Taker { int take(int (*f)(std::complex<T>, unsigned short)) const { return f(std::complex<T>(1.5f, 2.5f), 7); } };
template <class T> struct Stat { inline static int (*g)(std::complex<T>, unsigned long long) = nullptr; static int go() { return g(std::complex<T>(1.5f, 2.5f), 7); } };
template <class T> struct Late { int (*g)(std::complex<T>, bool, int) = nullptr; int go() const { return g(std::complex<T>(1.5f, 2.5f), true, 6); } };
template <class T> int cppCallee(std::complex<T> p, float k) { return (int)(p.real() * 10 + p.imag()) * 10 + (int)k; }
template <class T> struct Given { int (*g)(std::complex<T>, float) = &cppCallee<T>; };
template <class F> int callFloat(F f) { return f(std::complex<float>(1.5f, 2.5f), 7.0f); }
template <class F> int isNull(F f) { return f ? 0 : 1; }
inline int callRef(int (&f)(std::complex<float>, int, bool)) { return f(std::complex<float>(1.5f, 2.5f), 7, true); }
template <class F> int callMade(F f) { std::complex<float> c = f(7); return (int)(c.real() * 10 + c.imag()) * 10 + 7; }
// CXVAR r5: float-only classes clang does not pass in FP registers on arm64 (padding in a union arm,
// a zero-length array).
struct Holed { float a; alignas(8) float b; };
union HoleU { Holed s; float d[4]; };
struct ZeroTail { union { float a; float c; }; float b; float t[0]; };
inline HoleU makeHole() { HoleU u; u.d[0] = 1.5f; u.d[1] = 2.0f; u.d[2] = 3.0f; u.d[3] = 1.0f; return u; }
inline ZeroTail makeTail() { ZeroTail z; z.a = 1.5f; z.b = 2.5f; return z; }
inline int sumHole(const HoleU& u) { return (int)(u.d[0] * 10 + u.d[1] + u.d[2] + u.d[3]); }
inline int sumTail(const ZeroTail& z) { return (int)(z.a * 10 + z.b); }
template <class T> struct Mid { int (*g)(int, T, int) = nullptr; int go(const T& v) const { return g(9, v, 7); } };
}
