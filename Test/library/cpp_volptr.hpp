// VOLPTR: a C++ `volatile T*` result converts only to a pointer whose pointee keeps volatile
// ([conv.qual]); `const void*`, `void*` and `T*` parameters drop it and are not viable.
#pragma once
namespace volptr {
inline volatile int vi = 1;
inline const volatile int cvi = 2;
inline volatile int* getv() { return &vi; }
inline const volatile int* getcv() { return &cvi; }
struct S { int a; };
inline volatile S vs{};
inline volatile S* gets() { return &vs; }

template <class U> int f(U**) { return 1; }
inline int f(const void*) { return 2; }
inline int takeConst(const void*) { return 2; }
inline int takeVoid(void*) { return 2; }
inline int takeInt(int*) { return 2; }
inline int takeS(const S*) { return 2; }
inline int takeCv(const volatile void*) { return 2; }
inline int takeV(volatile void*) { return 2; }
inline int takeVInt(volatile int*) { return 2; }
inline int pickV(const void*) { return 2; }
inline int pickV(const volatile void*) { return 3; }
inline int pickB(const void*) { return 2; }
inline int pickB(bool) { return 3; }
template <class U> int tpl(U*) { return 1; }
template <class U> int tplOr(U*) { return 1; }
inline int tplOr(const volatile void*) { return 2; }
template <class U> int deduced(U* p) { return sizeof(U) == sizeof(int) ? (int)*p + 3 : 0; }
struct W
{
    int m(const void*) { return 2; }
    int mv(const volatile void*) { return 4; }
};
}
