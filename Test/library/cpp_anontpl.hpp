#pragma once
// ANONTPL: a function template in an unnamed namespace binds, deduced and explicit, from one import group.
namespace { template <class T> int asTf(T x) { return (int)x * 2; } template <class T, class U> int asTadd(T a, U b) { return (int)a + (int)b; } }
// ANONTPL: a named template and an unnamed-namespace overload in one header (one group) overload normally.
namespace { template <class T> int asTz(T* p) { return *p + 100; } }
template <class T> int asTz(T x) { return (int)x + 1; }
// ANONTPL: the call stays ordinary lookup only - no ADL into asq for asTa / asTb (clang: 1, 100, 2).
namespace asq { struct AsQ { int v; }; inline int asTa(AsQ) { return 77; } template <class T> int asTb(T) { return 88; } }
namespace { template <class T> int asTa(T* p) { return 100; } template <class T> int asTb(T* p) { return 101; } }
template <class T> int asTa(T x) { return 1; }
template <class T> int asTb(T x) { return 2; }
