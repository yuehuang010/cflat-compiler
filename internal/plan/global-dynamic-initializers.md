# Dynamic initializers for file-scope globals

Status: PHASE 1 LANDED (box 23 GLOBDYN, c12d29f7b, 2026-12-22): scalars, pointers and CFlat structs without a destructor.
An initializer that does not fold is lowered as the local `T g = expr;` in an init function; init functions and C++ class
globals run in one declaration-ordered list. A namespace initializer that reads its own name is refused, as for a local.
Open: `S g = 0;` stays refused until the constant-zero question of `converting-constructors.md` is ruled (patch ready:
scratch/box23/held/zero_ctor.patch). Known gaps: with `-g` the init functions have no line table; a folding initializer above
a later inner const reads the inner one (`int h = lim2 * 2;`, C++ reads the outer). 
Phase 2 LANDED (box 23 GLOBCXX, fac74be99, 2026-12-22): by-value globals of an imported C++ class take every initializer a local takes
(converting value, constructor call, brace list, `= default`, CFlat function into `std.function`), built once in place before `main`.
A reference member binds a global object, or a number / pointer that gets static storage; a brace list that would bind it to a
temporary is refused (clang decides it for an omitted member with a default). Still refused: arrays whose elements need a constructor
at run time, `std.initializer_list`, and `thread_local` class globals with an initializer. Known gaps, older than the phase: an
anonymous struct / union member ahead of a reference member reads 0; `RH b = {a.r, 1};` and `RH g = {*p, 1};` are refused; a
`std::function` reference member whose signature has a reference parameter, a pointer to const, a function pointer or another
`std::function` is refused at its read (REFMEM, 8b417300c): the closure type cannot name that C++ class.
Phase 3 LANDED (GLOBOWN round 1, steps A-D on fix/globown): owning globals and statics (`string`, `unique T*`, `unique<T>`,
destructor structs) from a call, `new`, a constructor, a concatenation, designated or container brace lists, and owning
fixed arrays (positional) run once before `main`, in declaration order. Still refused: an inferred view of owning elements
(`string[] v = {...}`), a positional struct list with a run-time value (`N g = {seed()}`), a plain CFlat struct designated
list with a run-time value, and a `unique<T>[N]` brace list with call elements (the local refuses it too).
Ruled 2026-12-05 (maintainer accepted the rule-issues pick). Issues:
`internal/issue/p3/cpp-capturing-closure-to-std-function.md` (file-scope `std.function`),
`internal/issue/p4/cpp-class-converting-ctor-global-init-and-interface-copy.md` item 1. Related plan:
`cflat-static-fields.md` phase 3 (its "when does a non-constant initializer run" question is answered here: before `main`).

## Ruling

A file-scope CFlat global whose initializer is not a compile-time constant gets a dynamic initializer that runs once before
`main`, in declaration order, an imported file's globals before its importer's (C++ meaning). Constant initializers still
fold. Nothing is destroyed at exit (2026-08-11 globals ruling). First-use initialization (C#) and constant-only globals
(Rust / C) were rejected.

## Today (measured 2026-11-19, CONVREST exe)

A CFlat global's initializer is evaluated in the throwaway `__global_init_tmp` function and must fold to a constant; `RvR gr =
&ga;`, `RvI gi = 5;`, `RvR gr = RvR(&ga);` and a file-scope `std.function` are refused ("not a compile-time constant" /
"cannot initialize value of type ..."). Imported C++ header globals already run their own C++ initializers.

## Phases (one branch each)

1. One module initializer function per source file, called from the entry path before `main` (AOT and `--run`), running the
   non-foldable global initializers in declaration order; imports first. Scalars, pointers and CFlat structs. Acceptance:
   `int g = compute();` reads the computed value in `main`; order legs across two imports.
2. C++ class globals: constructor, converting constructor and `std.function` initializers through the existing construction
   paths (`RvI gi = 5;` 5, `RvR gr = &ga;` 3, `RvPP gq = &gfp;` 9 = clang); assignment to such a global inside a function.
3. Owning types under the globals ruling (implicit consume is an error, `move g` re-initializes), `static` locals and static
   struct fields (static-fields plan phase 3).
4. Cache: a dynamic initializer in a core / imported file survives the `--init` bitcode round-trip; LSP re-analysis resets it.

## Open questions

- `thread_local` globals with a dynamic initializer.
- A global initializer that calls a function reading a global declared later (C++: zero-initialized read; CFlat today refuses
  the direct forward reference) - keep the refusal for direct references, document the indirect case.
- Windows / Linux entry paths (`program`, threads spawned before `main` returns) - list them in phase 1.
