// HREFPTR fixtures: C++ operators taking `int*&` / `const int*&` beside a same-type pointer lvalue `?:` operand.
#pragma once
namespace hrefptr {
struct PM { int v = 0; PM& operator+=(int*& r) { v += *r; r = nullptr; return *this; } };
struct PF { int v = 0; };
inline PF& operator+=(PF& c, int*& r) { c.v += *r; r = nullptr; return c; }
struct PS { int* p = nullptr; PS& operator=(int*& r) { p = r; r = nullptr; return *this; } };
struct PC { int v = 0; PC& operator+=(const int*& r) { v += *r; return *this; } };
}
