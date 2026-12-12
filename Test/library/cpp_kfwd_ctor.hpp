#pragma once
// KFWD: a folded header const global passed to a forwarding constructor is the const LVALUE it names.
namespace kfwd {
inline const int pgci = 7;
struct KA { int v; template <class T> KA(T&&) : v(60) {} KA(const int&) : v(61) {} };
struct KB { int v; template <class T> KB(T&&) : v(60) {} };
struct KE { int v; KE(int&&) : v(63) {} KE(const int&) : v(61) {} };
template <class T> struct KT { int v; KT(T&&) : v(80) {} KT(const T&) : v(81) {} };
struct KN { int v; KN(char) : v(70) {} };
struct KP { int v; template <class T> KP(T&& t) : v(&t == &pgci ? 90 : 91) {} };
// BVALUE B8: a const double header global forwarded by reference is the header object as well.
inline const double pgcd = 7.0;
struct KDB { int v; template <class T> KDB(T&& t) : v(&t == &pgcd ? 90 : 91) {} };
}
// BRACEGL: a mutable scalar lvalue brace element binds as the lvalue it names (clang twin in the leg).
namespace bgl {
inline int hobj = 7;
struct KE { int v; KE(int&&) : v(63) {} KE(const int&) : v(61) {} };
struct KQ { int v; KQ(const int& t) : v(&t == &hobj ? 92 : 93) {} KQ(int&&) : v(94) {} };
template <class T> struct KT { int v; KT(T&&) : v(80) {} KT(const T&) : v(81) {} };
struct KV { int v; KV(int x) : v(x) {} };
struct KW { int v; KW(int& x) : v(0) { x = 9; } };
// BRACEGL r2: a forwarding template writes through its lvalue; KFS: short& beats the int promotion.
struct KF { int v; template <class T> KF(T&& t) : v(60) { t = t + 10; } };
struct KFS { int v; template <class T> KFS(T&&) : v(60) {} KFS(int) : v(61) {} };
}
// KMPAREN: paren-form `KM(x, {1,2})` ranks a forwarding `T&&` template by x's category (clang twin in the leg).
#include <initializer_list>
namespace kmp {
inline int hobj = 7;
struct KM { int v; template <class T> KM(T&&, std::initializer_list<int>) : v(40) {} KM(const int&, std::initializer_list<int>) : v(41) {} };
struct KMW { int v; template <class T> KMW(T&& t, std::initializer_list<int>) : v(40) { t = 5; } KMW(const int&, std::initializer_list<int>) : v(41) {} };
struct KMS { int s; int f; };
}
