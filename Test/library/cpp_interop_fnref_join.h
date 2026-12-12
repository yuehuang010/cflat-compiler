#pragma once

/*
 * DIAGLEAK - two C++ functions with different signatures, for a conditional function element
 * that has no single C++ function reference type.
 */
namespace fnjoin {

inline int no_arg() { return 7; }
inline int one_arg(int x) { return x + 1; }
struct FnRef { int (&f)(int); int v; };

}
