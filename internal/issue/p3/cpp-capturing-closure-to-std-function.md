# Capturing closures passed to C++: remaining refusals after FNWRAP

N50 added the generated `__cflat_closure<R (*)(A...)>` wrapper. FNWRAP fixed the concrete
capture-triviality false refusals for a copied typed `auto` closure and a typed closure in a field;
both preserve their signature and match clang's `apply_n(F&&)` pick and value. FNWRAP r3 also
lands scalar, pointer, struct, string, alias and move-parameter closure signatures, and by-reference
captures passed to a callee that does not keep a reference to the closure. Typed locals, call results,
`std.function`, and deduced callable arguments remain covered by their existing legs.

Remaining limitations (each one is a kept refusal, with the clang result it differs from):

- A value with no static closure signature cannot cross to a deduced C++ callable parameter. The
  target signature can still guide conversion into `std.function`.
- A typed closure that may own a non-trivial capture (for example a string) is refused when it is
  copied into C++ implicitly, from a field, an array element, an `auto` copy or a call result, and
  needs an explicit `move s`. Clang accepts these with `apply_n(F&&)` on an lvalue (value 7); CFlat
  refuses at the implicit copy site because it has no proof that the C++ callee copies nothing
  owning. The proof walks the slot's root local: every write that may reach the closure bytes must
  store a capture-free or trivially-capturing env. A slot reached through a loaded pointer
  (`p->fn`), a parameter, or a variable index (`arr[i]`) has no such proof and is always refused,
  whatever it captures. A trivially-capturing closure in a field or constant element is accepted.
  Tests: err_cpp_closure_fnwrap_refusals.cb.
- A by-reference capture (a struct captured by a lambda) is refused when the C++ callee keeps a
  reference to the closure (`closureKeptParams`, for example `t28.holdfwd`), because the captured
  local may leave scope while C++ still holds the closure. A non-retaining `apply_n(F&&)` and a
  by-value owner such as `holdowned(f)` (clang 20) are accepted in scope. A closure result
  (`copy_return(f)`, `cref(f)`) keeps the argument's capture names as bond sources, so returning it
  from the capturing frame is refused as for the native `return f`. A record result such as
  `OwnedBox<F>` carries no bond; no escape route was found for it (its type cannot be named as a
  return type and its copy assignment is deleted), so it is not refused.
- A unique capture cannot be copied into `std::function`; clang rejects that shape because the
  lambda copy constructor is deleted. A by-reference capture of a move-only value is also refused
  for a non-copying callee such as `apply_n(F&&)`, which clang accepts; the existing legs pin that refusal.
  `std::move_only_function` remains outside this issue's scope.
- Global `std.function` initialization from a function or a non-constant value: landed (box 23 GLOBCXX, fac74be99).
  Inline value-returning lambdas still need a `Lambda<...>` or `function<...>` target to infer the
  return type.

Found by: N50 and FNWRAP (2026-11-05); FNWRAP r3 and r4 (2026-11-06).

## Box 18 CLOSURE run (2026-11-27): nothing was fixable before the 2026-12-05 rulings
Measured (master = fix, clang++ -std=c++20 oracle; corpus scratch/repro_keep/closure/closure_tmp/, report
scratch/repro_keep/closure/briefs/closure_report.md). Every open item is a kept refusal pinned by
err_cpp_forwarded_closure_dangles.cb / err_cpp_closure_fnwrap_refusals.cb, or needed a surface answer (given 2026-12-05 below):
moved temp into a keeping result (caller-frame temp rule), `move f` while a keeper holds it (clang accepts because it
does not null), owning capture implicitly copied into C++ (no-implicit-copy ruling), return-type inference of an inline
literal at a deduced `F&&` parameter, file-scope `std.function` dynamic init (also `gf = addone;`, misleading
"pointer of type" message). Rulings 2026-12-05 below.

RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PRECEDENT 2026-09-24 &ref() gate (frame-rooted results), the
explicit-move ruling (`move f` nulls its source) and 2026-09-30 "no implicit copy of non-trivial types"): the three safety
refusals STAY, by design - a moved temporary into a result that keeps a reference, `move f` while a keeper holds it (clang
accepts only because C++ move does not empty the source), an owning capture implicitly copied into C++. No leg moves;
err_cpp_forwarded_closure_dangles.cb / err_cpp_closure_fnwrap_refusals.cb keep pinning them.

RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PARENT MEANING, C++ and C# both deduce a lambda's return type from
its body): an inline lambda literal with no `Lambda<...>` / `function<...>` target (a deduced C++ `F&&` parameter, a CFlat
generic callable parameter, `auto`) takes its return type from its return statements - all must agree after the usual literal
rule, none means void, a disagreement is an error naming both types. Rejected: keeping "needs a target" (the spelling parses and
both parents give it a meaning). PLAN FIRST: internal/plan/lambda-return-type-inference.md. Test consequence: the literal-at-`F&&`
cells of the CLOSURE corpus and the GENDEDUCE "lambda literal as callable" residue become value legs. NOT decided: recursive
lambdas; a lambda whose returns differ only by ownership (owned vs borrowed).

RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PARENT MEANING, C++ over C# / C - the static-fields plan, ruled
2026-11-18, already expects non-constant initializers and asked exactly this): a file-scope CFlat global whose initializer is
not a compile-time constant (`std.function<int(int)> gf = addone;`, `RvI gi = 5;`, `RvR gr = &ga;`, a call) gets a DYNAMIC
initializer that runs once before `main`, in declaration order, an imported file's globals before its importer's; a constant
initializer still folds. Nothing is destroyed at exit (2026-08-11 globals ruling, item 4). Rejected: constant-only globals
(Rust / C; today's "must be a compile-time constant" refusal); first-use initialization (C#). PLAN FIRST:
internal/plan/global-dynamic-initializers.md. Test consequence: the file-scope `std.function` cells and item 1 of
cpp-class-converting-ctor-global-init-and-interface-copy.md (clang 3 / 5 / 9) become value legs; `gf = addone;` inside a function
on a default-initialized global is a bug to fix with it (misleading "pointer of type" text). NOT decided: thread_local globals;
a global initializer that reads a LATER global (stays the existing forward-reference error).
