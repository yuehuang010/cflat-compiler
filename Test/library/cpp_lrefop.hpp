// Fixture for err_cpp_operator_ref_param_exact_type.cb and the LREFOP legs in test_cpp_interop.cb.
// A non-const lvalue reference parameter binds only an lvalue of exactly its referent type.
#pragma once

namespace lrefop {

struct LM {
    long v = 0;
    LM& operator-=(long& r) { v -= r; r = 9; return *this; }
    LM& operator<<(long& r) { r = 9; return *this; }
    LM& operator=(long& r) { r = 9; return *this; }
    LM& op2(long& r) { r = 9; return *this; }
};

struct LCC {
    long v = 0;
    LCC& operator-=(const long& r) { v -= r; return *this; }
};

struct LDD {
    double d = 0;
    LDD& operator+=(double& r) { r = 9; return *this; }
};

enum LE { LE_one = 1 };
struct LEH {
    LEH& operator-=(int& r) { r = 9; return *this; }
};

struct LBase { long v = 0; };
struct LDer : LBase { };

struct LBB {
    LBB& operator-=(LBase& b) { b.v = 9; return *this; }
};

struct LFM { long v = 0; };
inline LFM& operator-=(LFM& m, long& r) { m.v -= r; r = 9; return m; }

}
