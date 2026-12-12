// HREFTERN fixtures: C++ operators taking `int&` beside a scalar lvalue `?:` operand.
#pragma once
namespace hreftern {
struct M { int v = 0; M& operator+=(int& r) { v += r; r += 1; return *this; } };
struct Q { int v = 0; Q& operator+=(const int& r) { v += r; return *this; } };
struct F { int v = 0; };
inline F& operator+=(F& c, int& r) { c.v += r; r += 1; return c; }
struct S { int v = 0; S& operator<<(int& r) { v += r; return *this; } };
inline int operator*(const F& c, int& r) { r += 10; return c.v * r; }
struct A { int v = 0; A& operator=(int& r) { v = r; r += 10; return *this; } };
}
