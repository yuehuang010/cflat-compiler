# C++ class converting ctor: global initializers refused

CONVREST (2026-11-19) fixed the mixed-pointee `?:` (composite pointer type, derived arm adjusted
before the PHI) and the `T**` source ([conv.qual]) of cpp-class-pointer-converting-ctor-remaining-sources.
One design item remains. Measured 2026-11-19 on the CONVREST exe (cold = warm).

Repro header (rv.h):

```cpp
struct RvFoo { int value = 3; };
struct RvR { int value; RvR(const RvFoo* p) : value(p ? p->value : 0) {} };
struct RvI { int value; RvI(int i) : value(i) {} };
struct RvPP { int value; RvPP(const RvFoo* const* p) : value(9) {} };
```

1. **Global converting initializer:** `RvFoo ga = default; RvR gr = &ga;` (clang 3), `RvI gi = 5;`
   (clang 5), `RvFoo* gfp = &ga; RvPP gq = &gfp;` (clang 9) are refused ("cannot initialize value of
   type 'RvR' with a pointer of type 'RvFoo*'" / "from a single scalar value"). Root cause: a CFlat
   global's initializer is evaluated in the throwaway `__global_init_tmp` function
   (MainListener_Declarations.cpp, `globalInitTempFn`) and must fold to a compile-time constant;
   there is no dynamic initializer for a CFlat-declared global. Even the spelled form
   `RvR gr = RvR(&ga);` is refused ("has an initializer that is not a compile-time constant").
   HDRGLOB's path initializes HARVESTED C++ header globals through clang and does not cover a
   CFlat declaration. Fix direction: a CFlat global dynamic-initializer path (ordered like C++
   dynamic initialization) - a design question for the global/static storage ruling, not a
   conversion gap.

Fixed by GLOBINIT (2c561d55b): an interface call with a CFlat struct prvalue holding a C++ class field
(`ih.n(mkH(fp))`) passes the owned call result in place, as a direct call does (CallInterfaceMethod;
values + counts = clang, 0 leaks; leg IFACEHOLD). Pre-existing, same on master: `ih.n(mkO(fp).h)` copies the
field where clang moves it; `ih.n(c ? h : h2)` with named holders is still refused "must have addressable storage".

RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PARENT MEANING, C++): item 1 is answered by the dynamic-initializer
ruling recorded in internal/issue/p3/cpp-capturing-closure-to-std-function.md - a file-scope global with a non-constant
initializer runs it once before `main` in declaration order; plan internal/plan/global-dynamic-initializers.md (phase 2 covers
`RvR gr = &ga;` 3, `RvI gi = 5;` 5, `RvPP gq = &gfp;` 9). Plan first; nothing else in this file was ruled.
