// CXXDIAG: C variadic tails of a non-template C++ function, member and extern "C" function, and a
// header template that forwards its argument to snprintf. Trivial classes and ints stay accepted.
#pragma once
#include <stdarg.h>
#include <stdio.h>

namespace cvt {
struct Owned { int value; Owned(int n) : value(n) {} Owned(const Owned& o) : value(o.value) {} ~Owned() {} };
struct Plain { int value; };
struct Pair { int a; int b; };
struct Wide { long long a; long long b; long long c; };
inline int vsum(int n, ...) { return n; }
inline int read_plain(int n, ...) { va_list a; va_start(a, n); Plain v = va_arg(a, Plain); va_end(a); return n + v.value; }
inline int read_pair(int n, ...) { va_list a; va_start(a, n); Pair v = va_arg(a, Pair); int t = va_arg(a, int); va_end(a); return n + v.a * 10 + v.b + t; }
inline int read_wide(int n, ...) { va_list a; va_start(a, n); Wide v = va_arg(a, Wide); int t = va_arg(a, int); va_end(a); return n + (int)(v.a * 100 + v.b * 10 + v.c) + t; }
inline int read_int(int n, ...) { va_list a; va_start(a, n); int v = va_arg(a, int); va_end(a); return n + v; }
inline int read_double(int n, ...) { va_list a; va_start(a, n); double v = va_arg(a, double); va_end(a); return n + (int)(v * 10); }
inline int read_ptr(int n, ...) { va_list a; va_start(a, n); int* v = va_arg(a, int*); va_end(a); return n + (v ? *v : 0); }
using PlainVarFn = int (*)(int, ...);
inline int read_owned(int n, ...) { return n; }
inline PlainVarFn read_plain_fn = &read_plain;
inline PlainVarFn read_owned_fn = &read_owned;
inline PlainVarFn read_int_fn = &read_int;
inline PlainVarFn read_double_fn = &read_double;
inline PlainVarFn read_ptr_fn = &read_ptr;
inline PlainVarFn read_pair_fn = &read_pair;
inline PlainVarFn read_wide_fn = &read_wide;
struct PairHolder { PlainVarFn fn; };
struct WideHolder { PlainVarFn fn; };
inline PairHolder pair_holder = { &read_pair };
inline WideHolder wide_holder = { &read_wide };
struct VM { int k = 1; int sum(int n, ...) const { return n + k; } };
extern "C" inline int cvsum(int n, ...) { return n; }
template <class T> inline int fmt(char* b, T v) { return snprintf(b, 32, "%d", v); }
struct OtherOwned {
    int value;
    OtherOwned(int n) : value(n) {}
    OtherOwned(const OtherOwned& other) : value(other.value) {}
    ~OtherOwned() {}
};
template <class T, class U>
inline int fmt2(char* buffer, T first, U second)
{
    return snprintf(buffer, 32, "%d %d", first, second);
}
template <class T, class U>
inline int fmt2reverse(char* buffer, T first, U second)
{
    return snprintf(buffer, 32, "%d %d", second, first);
}
}
extern "C" inline int cvt_vararg_c_plain(int n, ...) { va_list a; va_start(a, n); cvt::Plain v = va_arg(a, cvt::Plain); va_end(a); return n + v.value; }
extern "C" inline int cvt_vararg_c_int(int n, ...) { va_list a; va_start(a, n); int v = va_arg(a, int); va_end(a); return n + v; }
extern "C" inline int cvt_vararg_c_double(int n, ...) { va_list a; va_start(a, n); double v = va_arg(a, double); va_end(a); return n + (int)(v * 10); }
extern "C" inline int cvt_vararg_c_ptr(int n, ...) { va_list a; va_start(a, n); int* v = va_arg(a, int*); va_end(a); return n + (v ? *v : 0); }
// CXXDIAG macro: function-like C macros expanded into CFlat calls; diagnostics report the use site.
#define VMAC_NAMED(fmt, ...) printf(fmt, __VA_ARGS__)
#define VMAC_OUTER(x) VMAC_NAMED("%d", x)
// LOGVAR: variadic-only and named-prefix macro shapes for CFlat macro templates.
#define LOG(...) printf(__VA_ARGS__)
#define LOG2(fmt, ...) printf(fmt, __VA_ARGS__)
#define LOGZ(fmt, ...) printf(fmt __VA_OPT__(,) __VA_ARGS__)
// LOGVAR: wraps a C variadic with no v* twin; the call arity decides the argument list.
#define VWRAP(...) cvt_vararg_c_int(__VA_ARGS__)
