# Forwarded closures: remaining refusals after FNWRAP

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): every remaining refusal was ruled to stay on 2026-12-05.

T525 fixed the wrong-code cells recorded here. FNWRAP also fixed the located refusals for a
function-pointer lvalue-reference result, by-value closure owners, closure moves after a holder
expires or on a disjoint branch, a `F&&` result that is the closure itself (`pass(f)`), and a
by-value closure result (`copy_return(f)`). Generated wrapper `closureKeptParams` metadata identifies
which arguments are retained, and live holder variables carry that evidence until their scope ends.

## 1. A moved or temporary closure into a result that keeps a reference

```cflat
std.cflat_t28.call5(std.cflat_t28.fwd(move f));
t28.holdptr(move f);
```

Still refused with `caller-owned C++ closure slot`. CFlat `move f` drains `f` into a temporary that
dies at the end of the statement, so a kept reference would dangle. Matching clang would need a
caller-frame temporary destroyed at the end of the full expression plus a rule for what `move` means
when the source stays alive. A lambda literal argument has no typed context and is refused earlier
(return type inference), so it never reaches this check.

## 2. Moving a closure while a live C++ result keeps its reference

```cflat
auto h = t28.holdfwd(f);
Lambda<int(int)> g = move f;
```

Still refused: `h` may call `f`, and `move` leaves `f` null. The wrapper's harvested
`closureKeptParams` fact is attached only when the result is a keeper, then checked against live
holder variables. An opaque callee with no visible body, virtual dispatch, function-pointer call,
or analysis that reaches the depth limit remains conservatively treated as a keeper. The declaration-
only `t525.holdopaque` case therefore remains refused.

A by-value owner such as `OwnedBox<F>` is accepted. A holder in a scope that has ended, or a holder
created in a disjoint branch, no longer blocks `move f`.

Found by: t28 sibling audit (2026-10-03); T56, T69, T419, T525 rounds; FNWRAP (2026-11-05).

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
