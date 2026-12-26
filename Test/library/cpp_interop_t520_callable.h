#pragma once
#include "cpp_interop_twin.h"

namespace t520 {
template<class F> inline int invoke_variadic(F&& f) { return f(7, 8); }
using TwinAlias = cpptw::Twin;
}

// THINABI r1: a CFlat callback handed to a C++ function pointer `int (*)(T, int)` must receive T
// as clang lays it out: an empty class in no register, a 24-byte class indirectly, std::complex
// as a floating-point aggregate. The `thinabi_*` helpers call their pointer with fixed values.
#include <complex>
#include <functional>
#include <memory>
#include <string>
namespace thinabi {
struct Em {};
struct S8 { int a; int b; };
struct S24 { long long a; long long b; long long c; };
struct H2 { float x; float y; };
inline int em_call(int (*f)(Em, int), int k) { return f(Em{}, k); }
inline int two_call(int (*f)(S24, S8), int k) { return f(S24{1, 2, 3}, S8{k, 4}); }
inline int h2_call(int (*f)(H2, int), int k) { return f(H2{1.5f, 2.5f}, k); }
inline int cf_call(int (*f)(std::complex<float>, int), int k) { return f(std::complex<float>(1.5f, 2.5f), k); }
inline int cd_call(int (*f)(std::complex<double>, int), int k) { return f(std::complex<double>(1.5, 2.5), k); }
struct EmHolder { int (*f)(Em, int); int call(int k) { return f(Em{}, k); } };
inline int em_field(EmHolder h, int k) { return h.call(k); }
// THINABI r3: a C++ class by value beside a trivial class or std::complex in one callback.
inline std::string long_text() { return "a long string that certainly lives on the heap"; }
inline int str_s8_call(int (*f)(std::string, S8, int), int k) { return f(long_text(), S8{5, 6}, k); }
inline int up_s8_call(std::function<int(std::unique_ptr<int>, S8, int)> f, int k) {
    return f(std::make_unique<int>(4), S8{5, 6}, k);
}
inline int str_cf_call(int (*f)(std::string, std::complex<float>, int), int k) {
    return f(long_text(), std::complex<float>(1.5f, 2.5f), k);
}
// No function pointer type of this shape appears in the header, so clang gives no plan for it.
template <class F> int em_tpl(F f) { return f(Em{}, 3, 7); }
// THINABI r4: an alias slot, a unique_ptr reference slot, and a view beside a nontrivial class.
struct NT {
    int v;
    NT(int x) : v(x) {}
    NT(const NT& o) : v(o.v) {}
    ~NT() {}
    int get() const { return v; }
};
inline int s24_nt_call(int (*f)(S24, NT)) { return f(S24{1, 2, 3}, NT(4)); }
inline int up_ref_call(int (*f)(std::unique_ptr<int>&)) { auto p = std::make_unique<int>(4); return f(p); }
inline int up_val_call(std::function<int(std::unique_ptr<int>)> f) { return f(std::make_unique<int>(9)); }
// A view type named nowhere else: its layout is requested for the callback type alone.
template <class T> struct View2 { const T* p; long long n; };
inline int nt_view_call(int (*f)(NT, View2<char>, int), int k) { return f(NT(4), View2<char>{"ab", 2}, k); }
// Six doubles are no floating-point aggregate (clang passes a pointer); a float union is one.
struct Cx3 { _Complex double a, b, c; double last() const { return __imag__ c; } };
template <class F> int cx3_tpl(F f) { Cx3 v; __imag__ v.c = 5; return f(v, 7); }
union FloatU { float f; float g[2]; };
template <class F> int float_union_tpl(F f) { FloatU u; u.g[0] = 1; u.g[1] = 2; return f(u, 3); }
inline int cf_plain_call(std::function<int(std::complex<float>, int, int)> f) { return f({1.5f, 2.5f}, 7, 1); }
}
