#pragma once
#include "cpp_xhdr_unguarded.hpp"
// XHDR: a class, free function and method whose const int& sibling is a header global from another header.
namespace xhdr_ctor {
struct RI { int v; };
struct CI { int v; CI(RI a, const int& k, const int* p) : v((&k == p) * 100 + k + a.v - 1) {} };
inline int fbrace(RI a, const int& k, const int* p) { return (&k == p) * 100 + k + a.v - 1; }
struct CVE { int v; CVE(RI a, int e) : v(e + a.v - 1) {} };
struct MH { int m(RI a, const int& k, const int* p) { return (&k == p) * 100 + k + a.v - 1; } };
}
