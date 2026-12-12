# Lambda literal return-type inference

Status: PLANNED (ruled 2026-12-05, maintainer accepted the rule-issues pick). Not started. Issues:
`internal/issue/p3/cpp-forwarded-closure-refusals-after-t525.md`, `internal/issue/p3/cpp-capturing-closure-to-std-function.md`,
`internal/issue/p3/generic-deduction-multi-arg-struct-and-callable.md` (lambda literal as callable).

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
