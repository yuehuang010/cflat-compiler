# CFlat structs with non-relocatable C++ fields: leftovers after T528

T528 fixed array element state after explicit move (R3: `_ = move arr[i]` leaves a valid moved-from element, clang counts). The T149 and T417 fix rounds resolved the dictionary value-copy, parameter-return cleanup, and trivial defaulted copy-assignment items. The active items in this file are:

## Member-initializer spelling gap

Step 1 LANDED (CTORINIT, 70aa66d09): `: field(value)` / `field()` on every plain struct and class constructor, generic ones and C++
class fields included. Step 2 LANDED (CTORIN2, 4e053130a): several arguments `k(a, 2)`, evaluated as the call `K(a, 2)`, and const
fields (a `const char*` field counts as one). Still refused, each with its own text (steps 3-5): an array from a value, union and
anonymous members, delegating `: P(a)`, a plain field of a `[cpp]` struct.

`new K(a, b)` does not go through the call path (tried in CTORIN2 r2: +58% compile instructions on 2000 `new`, and the name lookup
found a method named like the type). So `new K(mk(1), 2)` leaks the string temporary, a string literal can pick the pointer overload,
and an interpolated string or an int for a u32 finds no overload, while `K(..)` and a list entry are right.

RULED 2026-12-24 (Fable, delegated by the maintainer; PARENT MEANING C++ + SPIKE; veto open): ADD the C++ member initializer list on every struct and
class constructor: `P(int a) : x(a), y(a + 1) { }`. Each name is a field (any struct) or a base (`[cpp]` struct only, as today); a
named field is constructed directly from its arguments and its default is NOT evaluated; fields are initialized in DECLARATION
order whatever the list order; unnamed fields take their defaults; a name twice or an unknown name is an error. The spike shows a
real gap, not only a spelling: a C++ field that cannot be assigned has no way to take a constructor argument today, and a native
field is built twice. Rejected: leaving body assignment as the only spelling. Refuses or changes no program. Test consequence:
qa prints `4 5`; e3 prints `4 5 1/0/0/1`; e4 prints `4 5 c=1 d=1`. Plan first (grammar rule, both passes). NOT decided: the
brace form `x{a}`, delegating `: P(a)`, const / reference native fields.
```cflat
struct P { int x = 0; int y = 0; P(int a) : x(a), y(a + 1) { } };                        // qa: syntax error at ',' today
struct P1 { int x = 0; int y = 0; P1(int a) : x(a) { y = a + 1; } };                     // "a base initializer is only valid in a [cpp] struct"
struct N { h9.C a = h9.C(0); int y = 0; N(int v) { a = h9.C(v); y = v + 1; } };          // e3: refused, "clang: object of type 'h9::C' cannot be assigned"
struct K { int v = 0; K(int a) { kc++; v = a; } ~K() { kd++; } };
struct P2 { K k = K(0); int y = 0; P2(int a) { k = K(a); y = a + 1; } };                 // e4: `4 5 c=2 d=2`, C++ mem-init twin 1 / 1
// h9.hpp: namespace h9 { inline int cc=0, cp=0, mv=0, dd=0; struct C { int v; C(int a):v(a){cc++;} C(const C& o):v(o.v){cp++;}
//   C(C&& o):v(o.v){o.v=-1;mv++;} ~C(){dd++;} }; inline int cft(C c) { return c.v; } }
```
Measured 2026-12-24 on master 3d918ddb8 (Release, -o).

## Pointer-reached element discard (pre-existing)

`_ = move p[i]` through a raw pointer, a user raw-buffer field or a user generic buffer keeps master's
destroy-in-place; T528 changed only fixed-array and `T[]` view slots.

`*p = b` after release through a pointer remains untracked under the borrowed-pointer ruling.

## Memberwise-copy IR nit

`GetOrCreateMemberwiseCopy` adds a `%source` slot and recopies trivial fields for plain CFlat structs. Values match; the IR differs from the earlier output shape.
