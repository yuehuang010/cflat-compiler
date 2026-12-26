#pragma once
// Pointer-to-base binding fixture (B2ADJ). A derived pointer handed to a C++ parameter of a
// base pointer type is converted to the base subobject, whichever base it is. Every callee
// returns -7 for a null pointer, so a null that became an address shows up as a wrong value.
#include <vector>
#include <map>
#include <functional>
namespace b2a
{
struct Base1 { int a = 1; virtual ~Base1() {} };
struct Base2 { int b = 2; virtual ~Base2() {} };
struct Base3 { int c = 4; virtual ~Base3() {} };
struct Pair : Base1, Base2 { int d = 3; };
struct Chain : Pair { int e = 5; };
struct Triple : Base1, Base2, Base3 { int f = 6; };
struct VirtualPair : Base1, virtual Base2 { int g = 7; };
inline VirtualPair* makeVirtualPair() { static VirtualPair v; return &v; }
struct Lg { int v = 9; };
inline int liveCount = 0;
struct Counted : Base1, Base2 { int h = 8; Counted() { liveCount++; } ~Counted() { liveCount--; } };
inline int live() { return liveCount; }
inline int val(Base2* p) { return p ? p->b : -7; }
inline int cref(Base2* const& p) { return p ? p->b : -7; }
inline int rref(Base2*&& p) { return p ? p->b : -7; }
inline int mref(Base2*& p) { return p ? p->b : -7; }
inline int ccref(const Base2* const& p) { return p ? p->b : -7; }
template <class T> inline int tcref(T* const& p) { return p ? p->b : -7; }
inline int val1(Base1* p) { return p ? p->a : -7; }
inline int cref1(Base1* const& p) { return p ? p->a : -7; }
inline int rref1(Base1*&& p) { return p ? p->a : -7; }
inline int val3(Base3* p) { return p ? p->c : -7; }
inline int cref3(Base3* const& p) { return p ? p->c : -7; }
inline int rref3(Base3*&& p) { return p ? p->c : -7; }
inline Base2* asBase2(Pair* p) { return p; }
inline int overloaded(Lg*&& p) { return 100 + p->v; }
inline int overloaded(Lg&& l) { return 200 + l.v; }
inline int classPointer(Lg* p) { return p->v; }
struct Holder { int mval(Base2* q) { return q ? q->b : -7; } int mcref(Base2* const& q) { return q ? q->b : -7; } };
struct Holder2 { Pair* p = nullptr; };
struct Ctor { int v; Ctor(Base2* q) : v(q ? q->b : -7) {} };
struct Fn { int operator()(Base2* q) const { return q ? q->b : -7; } };
// B2ADJ r2: a private base (refused as a pointer argument), a Base2** taker (DD** refused),
// and a Base1* overload beside const void* (a move into it must not re-rank).
class PrivateBase : public Base1, private Base2 { public: int z = 4; };
inline int ptrptr(Base2** const& p) { return p != nullptr && *p != nullptr ? (*p)->b : -7; }
inline int ko5(Base1* const& p) { return p != nullptr ? p->a : -7; }
inline int ko5(const void* p) { return 50; }
}
