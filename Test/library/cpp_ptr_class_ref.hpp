// RAWREF: a raw T* never binds a C++ class reference parameter (clang: no matching function).
struct PRTracked { int v; };
inline PRTracked* prt_ptr() { return nullptr; }
inline int take_either(const PRTracked& t) { return 1; }
inline int take_either(PRTracked&& t) { return 2; }
struct QI;
inline QI* qi_ptr() { return nullptr; }
inline int qi_free(QI& q) { return 3; }
struct PRK { int k; PRK(const PRTracked& t) : k(1) {} PRK(PRTracked&& t) : k(2) {} };
// RAWREF residue: an unnamed T* call result never binds a class reference either.
inline int take_both(const PRTracked& t) { return 1; }
inline int take_both(const void* p) { return 4; }
struct PRS { static int sm(const PRTracked& t) { return 5; } int m(const PRTracked& t) { return 6; } };
