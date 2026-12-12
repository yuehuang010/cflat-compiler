# Dynamic initializers for file-scope globals

Status: PLANNED (ruled 2026-12-05, maintainer accepted the rule-issues pick). Not started. Issues:
`internal/issue/p3/cpp-capturing-closure-to-std-function.md` (file-scope `std.function`),
`internal/issue/p3/cpp-class-converting-ctor-global-init-and-interface-copy.md` item 1. Related plan:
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
