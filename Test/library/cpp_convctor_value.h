// Converting-constructor plan, phase 2 (CONVCTOR2): trivially copyable C++ classes take CFlat's
// native value path, so a field store and a brace element convert through the C++ resolver.
#pragma once
namespace cvval {
struct P1 { int v = 0; P1() = default; P1(int x) : v(x + 100) {} };
struct Ex { int v = 0; Ex() = default; explicit Ex(int x) : v(x) {} };
struct Hold { P1 p; Ex e; int k = 0; };
// 0 converts to long and to void* alike: clang reports the conversion as ambiguous.
struct Amb { long v = 0; Amb() = default; Amb(long x) : v(x + 1) {} Amb(void*) : v(2) {} };
struct HoldAmb { Amb a; int k = 0; };
// Amb's twin for the store arm: nothing else constructs or assigns it (see the err test).
struct Amb2 { long v = 0; Amb2() = default; Amb2(long x) : v(x + 1) {} Amb2(void*) : v(2) {} };
struct HoldAmb2 { Amb2 a; int k = 0; };
}
