// Fixture for err_cpp_ternary_mixed_type_ref_arg.cb: non-const lvalue reference parameters.
#pragma once
namespace ternmix {
struct M { int v = 0; M& operator+=(int& r) { v += r; r += 1; return *this; } };
inline int fi(int& r) { r += 100; return r; }
inline long fl(long& r) { r += 1000; return r; }
}
