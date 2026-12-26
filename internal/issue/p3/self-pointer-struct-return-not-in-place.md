# Self-pointing struct returned by value dangles (no in-place return construction)

**RULED 2026-10-25 (maintainer): C++ guaranteed-elision semantics, scope = every ctor- or dtor-bearing native struct.** A native struct with a user-written ctor body or a destructor is returned by value via sret into the caller's final slot and constructed IN PLACE by `new T()` (heap slot) so `&this->field` stored in the ctor survives. Plain data structs (no user ctor body, no dtor) keep the register / value return. Plan-sized rollout, not a point fix (T510 r3 crashed doing it globally: core unique<T> ctor, duplicate destructor, list.add ASAN) - write internal/plan/ first. Acceptance unchanged: repro prints d=1 c=14; test_move --asan -g clean; T498Res/T510Res may move back off the global pool.

Residue of T510 (p2 landed without it). RULING NEEDED before a fix: return ABI for native structs.

## Repro (master and after T510)

```cflat
extern int printf(char* f, ...);
int d = 0;
struct B { int value = 7; int* heap = nullptr; B() { heap = &value; } ~B() { d = d + 1; } };
B mk2() { return B(); }
int fRec(int* p, int n) { if (n == 0) return 0; return *p + fRec(p, n - 1); }
int main() { int c = fRec(mk2().heap, 2); printf("d=%d c=%d\n", d, c); return 0; }
```

clang++ -std=c++20 twin prints d=1 c=14. cflat prints garbage for c (d=1). `fBox(mk2().heap)` happens to
read 7 only because its frame does not overwrite the dead slot.

## Root cause

`B()` stores `heap = &value` into its own local alloca, then returns the aggregate by value (`load %B` /
`ret %B`, no sret). `mk2()` forwards it; the caller extracts `heap` from the copy, which points into the dead
`B()` frame. C++ guarantees prvalue elision and returns a class with a non-trivial destructor indirectly
(sret into the caller's slot), so `&value` is the final object's address.

## Fix direction / ruling question

Return dtor-bearing (or all non-trivial) native structs via in-place sret like C++. T510 r3 tried this
globally for raw-pointer-field structs: core unique<T> ctor crash, duplicate destructor, then an ASAN
heap-use-after-free in list.add (Test/test_move.cb --asan -g). Needs a ruling on the native return ABI
(scope: dtor-bearing only vs every struct with a user ctor) and a planned rollout, not a point fix.
Acceptance: the repro prints d=1 c=14; test_move --asan -g clean.

## FIXED (box 22 INPLACE): `new T()` also copies (2026-10-25)

Fixed: `new T(..)` and `new T[n]` construct in the heap slot (sret ctor ABI for ctor- or dtor-bearing native structs).


`new T()` constructs T in the constructor's frame and copies the value into the heap allocation, so a constructor that
stores `&this->field` leaves the heap object pointing into a dead frame (clang constructs in place). The T498Res/T510Res
test_move fixtures relied on this and read stale stack memory (passed on arm64 by luck, garbage on Windows); 2940475db
moved them to global pools. The same ruling (in-place construction for dtor-bearing / self-pointing structs) covers
`new T()`.

## FIXED (box 22 INPLACE): field-default self address (FIELDINIT, 2026-10-29)

Fixed: declarations, `= default`, field defaults, nested members and array elements build in the destination slot;
Test/test_basic.cb "in-place ..." legs pin the addresses.


`struct S { int* q = &pp.k; P pp = default; };` then `S x = default; x.pp.k = 3; *x.q` reads the stale 6 (clang++ 3): the default
constructor builds a temporary and copies it into x, so an address taken in a field default (also `&s.a.b`, `&pp.v[1]`, a transparent
anonymous member `&o.as_int`) or a C++ member ctor storing `this` inside a native aggregate points at the dead temporary. In-place
default construction (sret / destination slot) fixes both. Legs that pin only value-at-default / non-null until then:
Test/test_basic.cb TFieldInitMemberAddress*, Test/test_c_interop.cb TFieldInitAnonAddr.

## FIXED (box 22 INPLACE) except returns: optimized builds print garbage (2026-12-16, box 22)

Fixed for every construction site in the probe (local and `new`, field default, ctor body, dtor, nested, array element,
`this` stored in a global); test_basic runs at -O1/-O2. Still open: the function-return rows below.


`struct FA { int* p = &v; int v = 3; }; FA a = default; printf("%d\n", *a.p);` prints 3 without `-O` (the dead frame is still intact) and
garbage at `-O1` / `-O2`, for a local and for `new FA()`. `Test/test_basic.cb -O2` stops with rc 133 after "typed local self address
initializer" for the same reason, so that fixture cannot run optimized until this lands.

Probe of `p == &obj.v` (0 = dangling) on f0fcc096d - every row is 0: field default, struct and class with a ctor body, with a dtor, as a
nested field, as array elements, each for a local and for `new`. Storing `this` in a global keeps the dead frame too, for a local and for `new`.

```cflat
import "cruntime.cb";
void* last = nullptr;
struct E { int v = 3; E() { last = (void*)this; } };
extern int main() { E* he = new E(); printf("%d\n", last == (void*)he); delete he; return 0; }   // prints 0, C++ prints 1
```

The scope for construction therefore has to include a struct whose only "constructor" is a field default that takes an address.

## FIXED (box 22 INRET): function returns

A function returning an in-place type returns through a native hidden result slot (plan internal/plan/native-inplace-returns.md):
`return T(..)`, `T r = mk()`, return of a local (NRVO), nested / recursive / method / function<> / Lambda / interface returns and
the repro's `mk2().heap` keep the self pointer; dtor counts unchanged. Still open: by-value PARAMETERS of in-place types (copied,
C++ constructs in place), `B r = c ? B(4) : B(5)` declarations, generic instance types, and the transitive out-of-order chain
below.

## FIXED (box 22 INPARAM): by-value parameters

A by-value parameter of an in-place type is passed as a pointer to a caller-owned slot; a prvalue argument (`take(B(4))`,
`take(mk())`) is constructed in that slot, so the callee sees its self pointer (direct, method, generic, interface calls).
Destructor count and order equal master (prvalue destroyed once where master destroyed the temporary; named-local args
copied as before). The parameter now IS the temporary, so a callee write is visible to its destructor (C++ behaviour).
Still by value (copy, as master): `function<>` / Lambda calls (thin pointers are C-callable, the C ABI stays by value),
`[unique]` types and `unique<T>` (by-value ABI kept: pointer form broke definition/call agreement and the move ledger).

## FIXED (box 22 INPTERD): explicit-type ternary declarations

`B r = c ? B(4) : B(5);` (also call arms, mixed, nested, in a loop) builds the selected arm in r's slot; dtor counts
unchanged. `auto r = c ? B(4) : B(5);` (also call / mixed / nested arms) builds in place since box 22 INPAUTO (arm type resolved
type-only before the arms are emitted). Still open: arms that are not a single call
(nested call inside an arm, lvalue arm) - copied as before.

## FIXED (box 22 INPLACE2): generic instances

A generic instance whose template has a ctor body or a dtor is in-place (decided from the template once the body is
complete, before any ctor is declared): direct, `new`, return, ternary return, nested member. Core `unique<T>` stays by-value
(in-place changes the uninitialized-local diagnostic: `unique PTagged quv; quv.kind();` says null, not uninitialized,
err_iface_field_missing.cb). `B r = c ? B(4) : B(5)` declarations: 3 Luna attempts failed (arm claim via helper,
ReturnsViaSretAbi, forwarded sret destination for every arm - self still 0 at -O0); still open.

## Was open: function returns (box 22 notes)

`return T(..)`, `T r = mk()` and the repro's `mk2().heap` still copy the ctor's result out of the callee frame (garbage
at -O1/-O2). An attempt needs: a native sret recipe for EVERY function returning an in-place type (IsInPlaceConstructedStruct),
agreed by declaration, definition, function pointers / Lambda / interface vtables / indirect calls; the return statement
arming the caller's slot (prvalue `return T(..)` and NRVO-free `return local` copy); ownership ledgers keyed on the call
value (owned-return, launder, produced-temp) seeing the slot instead. The box-22 spike that routed returns through
ReturnsViaInPlaceSret (the C++ route) crashed new/nested/return shapes (rc 139/133), so a native recipe is the way in.
Generic instances (unique<T>, list<T> elements) also keep the by-value ctor ABI.

2026-12-22 (SELFNEST eae2af028): a by-value struct field with a constructor is built in its slot (sibling defaults, generic
members, `[cpp]` structs, brace defaults, any declaration order). Still copied: `H mk() { H x; return x; }` with a `[cpp]` H (no NRVO,
counts are right), a ternary field default `M o = a > 1 ? M(7) : M(8);`.

## Ruling 2026-12-24: a field given in braces does not evaluate its default (FLDINCR assumption, box 23)

RULED 2026-12-24 (Fable, delegated by the maintainer; PARENT MEANING C++ aggregate initialization + SPIKE; veto open): in a brace initializer a field that is GIVEN
(`{.a = f()}` / `{a = f()}`) is built from the given value only; its default (a written constructor call, `new T()`, any
expression) is NOT evaluated, on every path, not only when something else forces field-by-field building. Fields not given take
their defaults in declaration order. Rejected: construct the default, then replace it (C# object-initializer order; it runs a
constructor the program did not ask for, and for a raw pointer default it leaks the first object). Changes a running program:
constructor / destructor counts and side effects of the skipped default. Test consequence: legs that pin the extra construction
move to clang's counts.
LANDED 75ac23840 (box 23 BRACEDEF): the probe prints clang's counts; 1010 generated programs against clang++ twins / master. The
rule looks at the brace list's OWN type: with a written constructor (any arguments) construct-then-replace stays where a bare
`new T()` default or a member's constructor is the only effect. Assumption (main session, veto open): legs moved by exactly the
default objects no longer built; what still differs from clang there is CFlat's older drop of replaced / moved-out values.
Still open (same before the fix): braces over a struct IMPORTED from another .cb skip that struct's own no-arg constructor when a
default is not a constant (`3 1` below; `3 5` with all of it in one file):
```cflat
// lib.cb: int f() { return 1; }  struct B { int v = 1; int w = f(); B() { w = 5; } };
import "cruntime.cb"; import "lib.cb";
extern int main() { B b = { v = 3 }; printf("%d %d\n", b.v, b.w); return 0; }
```
