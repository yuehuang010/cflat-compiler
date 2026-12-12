#pragma once
// A C++ function-template specialization named as a CFlat function value (`f<int>` into a
// function<...> slot). Value legs: Test/test_cpp_interop_bridge.cb (TVAL); refusals:
// Test/errors/err_cpp_template_value_refusals.cb.
namespace tval {
template <class T> T* first(T* p) { return p; }
template <class T> void store(T* p, T v) { *p = v; }
// Overloaded templates: the slot's type selects the specialization, as for a C++ pointer.
template <class T> int pick(T) { return 1; }
template <class T> int pick(T*) { return 2; }
template <class T, class U> long mix2(T a, U b) { return (long)a * 10 + (long)b; }
template <int N> int addn(int x) { return x + N; }
template <class T> T neg(T x) noexcept { return -x; }
struct Pt { int x; int y; };
template <class T> int sumxy(T p) { return p.x * 10 + p.y; }
// One static per specialization: a value and a call of the same specialization share it.
template <class T> int count_calls(T) { static int n = 0; return ++n; }
template <class T> long width(T) { return (long)sizeof(T); }
template <class T> int by_ref(T&& v) { return (int)v + 100; }
// The explicit argument's C++ identity: long is 1, long long 2 (one width on LP64).
inline int kind_code(long) { return 1; }
inline int kind_code(long long) { return 2; }
template <class T> int kind_of(T v) { return kind_code(v); }
// Address identity, compared inside C++: a CFlat value of f<args> is f<args>'s own address.
inline int is_neg_int(int (*p)(int)) { return p == &neg<int> ? 1 : 0; }
inline int is_mix2_ii(long (*p)(int, int)) { return p == &mix2<int, int> ? 1 : 0; }
// An instance member template is a bound method, never a plain function value.
struct Holder { int base = 3; template <class T> int get(T v) { return base + (int)v; } };
}
