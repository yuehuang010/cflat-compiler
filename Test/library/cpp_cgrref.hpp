// CGRREF: a const global read is an lvalue, so `int&&` refuses it; by-value overloads still bind.
inline int cgrref_take_rref(int&& r) { r += 1; return r; }
inline int cgrref_take_crref(const int&& r) { return r; }
inline int cgrref_pair(int v) { return v; }
inline int cgrref_pair(int&& r) { return r + 100; }
struct CgrrefMethod { int m(int&& r) { return r + 1; } };
