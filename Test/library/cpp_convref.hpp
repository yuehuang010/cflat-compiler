// CONVREF fixture: a class argument at a non-const scalar `T&` parameter converts through
// `operator T&()` by binding the returned reference; a by-value `operator T()` cannot bind.
#pragma once
namespace convref {
inline int ffRef(long& r) { r = 9; return 1; }
inline int ffConst(const long& r) { return (int)r; }
struct CN { long x = 3; operator long&() { return x; } };
struct CC { mutable long x = 3; operator long&() const { return x; } };
struct CK { long x = 3; operator const long&() const { return x; } };
struct CV { long x = 3; operator long() const { return x; } };
struct CE { long x = 3; explicit operator long&() { return x; } };
struct CD : CN {};
struct CB { long x = 3; operator long&() { return x; } operator const long&() const { return x; } };
struct T {
    int op(long& r) { r = 9; return 1; }
    T& operator-=(long& r) { r = 9; return *this; }
    int opc(const long& r) { return (int)r; }
};
struct IH {
    int setr(int& r) { r = 9; return 1; }
    int ov(int& r) { r = 9; return 1; }
    int ov(long r) { return 2; }
};
struct CI { int v = 4; operator int() const { return v; } };
struct CRI { int store = 3; operator const int&() const { return store; } };
// ALIASCONV: class arguments at a native `alias int` / `alias long` parameter.
struct IN { int store = 3; operator int&() { return store; } };
struct IC { mutable int store = 3; operator int&() const { return store; } };
struct IV { int store = 3; operator int() const { return store; } };
struct IK { int store = 3; operator const int&() const { return store; } };
struct GidR { int value = 3; operator int&() { return value; } };
template<class T> struct GidBox { int value = 4; operator int&() { return value; } };
}
