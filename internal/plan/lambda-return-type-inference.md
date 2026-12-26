# Lambda literal return-type inference

Status: ALL PHASES LANDED. Phase 1 (box 23 LAMRET, d673825f4, 2026-12-22): `auto f = () => ...` and immediately invoked literals.
The inferred type is a value type (C++ `auto`); `new T()`, a unique local and an all-owning `?:` give `move T*`; a one-line body whose
value cannot be returned by value stays void; a literal without a written type inside a typed outer literal infers its own type.
Known gaps: `Lambda<unique<A>()>` returning a `unique A*` local, and `z ?? (d > 0 ? new A() : p)`, crash as before; block bodies that
join `&global`, a string pointer or an immediately invoked literal say "a function that returns 'i8'" instead of naming the type.
Phases 2 and 3 landed (box 23 LAMGEN, f294cd9b3, 2026-12-22): lambdas and named functions bind `Lambda<U(int)>`, `Lambda<move U*(int)>`
and bare `F` parameters; an owning lambda picks the `move` slot beside a borrowing or bare one; an overloaded or defaulted function at a
bare `F` is one located error; C++ templates that return the closure they were given (`std.for_each`) give an owning Lambda.
Open: a `function<move int*(int)>` value converted to `Lambda<move int*(int)>` segfaults, and a `move` slot whose lambda returns a
borrowed pointer aborts at run time (both older); two closures with one C++ signature but different return ownership take the first one's
ownership; a closure-returning template re-parses its header on a warm compile; a C++ template returning a new C++ lambda is refused
(with a single closure class the text still says "returns a reference to the CFlat closure it was given"). Ruled 2026-12-05 (maintainer accepted the rule-issues pick). Issues:
`internal/issue/p3/cpp-forwarded-closure-refusals-after-t525.md`, `internal/issue/p3/cpp-capturing-closure-to-std-function.md`.

## Ruling

An inline lambda literal with no `Lambda<...>` / `function<...>` target takes its return type from its body, as C++ and C# do:
every `return` must give the same type after the literal rule (an unsuffixed literal follows generic deduction: int / long /
double), no `return` means void, a disagreement is an error naming both types.

## Today

A value-returning inline lambda needs a `Lambda<...>` or `function<...>` target to get a return type; at a deduced C++ `F&&`
parameter, a CFlat generic callable parameter or `auto` it is refused (CLOSURE run 2026-11-27, GENDEDUCE 2026-12-05).

## Phases (one branch each)

1. Inference pass over the lambda body (both passes: ForwardRefScanner sees the same type as MainListener), used only when no
   target type exists. Acceptance: `auto f = (int x) => { return x + 1; };` is `Lambda<int(int)>`; mixed returns refused.
2. CFlat generic callable parameters: `g<U>(Lambda<U(int)> f)` and bare-`F` callables deduce from the inferred signature.
3. C++ deduced `F&&` / `F` template parameters: the generated closure wrapper is spelled with the inferred signature; the
   safety refusals of the closure issues stay.

## Open questions

- Recursive lambdas and a lambda returning another lambda: refused until asked.
- Returns that differ only by ownership (owned vs borrowed pointer): which wins, or an error.
