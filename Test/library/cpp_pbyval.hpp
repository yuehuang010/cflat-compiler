// By-value vs const T& / T&& overload pairs for the lvalue tie (clang ambiguous) and the rvalue rows.
inline int pbyvalV(int) { return 1; }
inline int pbyvalV(const int&) { return 2; }
inline int pbyvalM(int) { return 1; }
inline int pbyvalM(int&) { return 2; }
inline int pbyvalR(int) { return 1; }
inline int pbyvalR(int&&) { return 2; }
inline int pbyvalE(int) { return 1; }
inline int pbyvalE(int&&) { return 2; }
inline int pbyvalL(const int&) { return 2; }
inline int pbyvalL(long) { return 1; }
inline int pbyvalX(const int&) { return 2; }
inline int pbyvalX(int&&) { return 1; }
enum PbyE { PbyE0, PbyE1 };
enum class PbyS { S0, S1 };
inline int pbyvalC(char) { return 1; }
inline int pbyvalC(const char&) { return 2; }
inline int pbyvalD(double) { return 1; }
inline int pbyvalD(const double&) { return 2; }
inline int pbyvalEn(PbyE) { return 1; }
inline int pbyvalEn(const PbyE&) { return 2; }
inline int pbyvalSc(PbyS) { return 1; }
inline int pbyvalSc(const PbyS&) { return 2; }
struct PbyCtor {
    int v;
    PbyCtor(int x) : v(x) {}
    PbyCtor(const int& x) : v(x + 10) {}
};
