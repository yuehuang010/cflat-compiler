# Null spellings into function slots: open residue (typed null joins, literal-0 messages)

Pre-existing, all same on master (T185 Opus r1 + r2, 2026-10-14). Repros: scratch/repro_keep/t185_rv1/ (a21, r14, a17, a16), scratch/repro_keep/t185_rv2/.
T311 fixed the C `NULL` macro item (see Test/test_function_ptr.cb testFunctionSlotNullMacro).

Settled (refusal stands, no fix item):
- Literal 0 is not a null spelling for any function slot (ruling 2026-10-31; pointer-is-not-a-number 2026-09-26).
  Refused in declaration, assignment, parameter, return, default, generic and `?:` join forms. `#define ZERO 0` and `0L`
  macros stay refused for the same reason.
- RULED 2026-10-20 (T311(b)): a `Lambda<>` value does not convert implicitly to `function<>` (doc/LANGUAGE.md Function
  types), at a plain assignment or a `?:` join alike. The spelling is `k ? p.toFunction() : nullptr` (verified, runs).
- FIXED (ternary join, the 2026-10-20 / 2026-10-31 residue): `k ? inc : 0` and `k ? lam : nullptr` were refused with a generic
  "ternary branches have incompatible types 'pointer' and 'i8'". Now refused with the null-spelling message
  ("integer constant zero is not a null spelling for a function slot; use 'nullptr'") or the closure message
  ("a closure that may carry captured state cannot become a C function pointer 'function<T>'; call .toFunction() instead").
  Same refusals, only the wording changed. Legs: Test/errors/err_function_slot_literal_zero.cb (ternary blocks at the end),
  Test/errors/err_function_slot_ternary_closure.cb.
- FIXED (wording, ruled 2026-11-16 from precedent): literal 0 at a function<> parameter of an interface call (`i.run(0, 0)`) or a
  generic T = function<> call (`isNull<function<int(int)>>(0)`, `Box<function<..>>.set(0)`) reports the null-spelling message at the
  argument. Same refusals. Legs: Test/errors/err_function_slot_literal_zero.cb (last three blocks).

- FIXED (ruled 2026-11-18, C++ wins where C and C++ disagree): a data-pointer null cast `(void*)0`, `(int*)0`,
  `(int*)nullptr` is refused at a function<>, Lambda<>, C function-pointer slot (declaration, assignment, parameter,
  return, default, generic, field, `?:` join). Message: "a data-pointer null is not a null spelling for ...; use 'nullptr'".
  `nullptr`, the C `NULL` macro and any user macro expanding to a null pointer constant stay accepted. Legs:
  Test/errors/err_function_slot_literal_zero.cb (last nine blocks), Test/test_function_ptr.cb testFunctionSlotDataNullAccept.

FIXED (BRACEVAL, fix box 22, 2026-12-17; was open from ctor0fn review 1): `rv.G{0}` as an expression parses and takes the
declaration form's path, so it gets the same literal-0 refusal as `rv.G value{0};`; `fnzero.G{nullptr}` builds and runs.
Legs: Test/errors/err_function_slot_literal_zero.cb (last block), Test/test_cpp_interop.cb BRACEVAL block (3000-3017).
Still pending: plain-name `G{0}` (no qualifier, no type arguments) - grammar ambiguity with `T* p{..}` declarations,
waits for a maintainer ruling (internal/plan/brace-value-expression.md, "Plain-name ambiguity"); CFlat structs and
generics are phase 3/4 of that plan.

RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PARENT MEANING - C++ gives `T{...}` in expression position the
meaning "a temporary built like `T tmp{...}`" - plus the 2026-09-17 bridge transparency direction; proposed 2026-11-23): ACCEPT
`T{...}` as a value expression for every class type (CFlat struct, generic instance, imported C++ class), meaning exactly the
declaration form as a temporary; CFlat structs keep named-field rules; grammar by rules only, no predicate. Rejected: keeping it
unparsed and closing by design (C-like, declaration form only). New surface, so PLAN FIRST: internal/plan/brace-value-expression.md
(phases: grammar ambiguity proof, C++ classes, CFlat structs, scanner). Test consequence: `extern int main() { rv.G{0}; return 0;
}` compiles and the FNBRACE cells equal clang; no existing leg moves. NOT decided: `int{3}` / pointer types; deduction `Box{..}`.

Measured basis (box 16 resume 2026-11-23, FNBRACE Phase A on master; run stopped before any code): `T{...}` as a VALUE
expression does not parse for ANY type today - namespaced C++ `fnzero.G{0}`, plain C++ `G0{0}`, CFlat struct
`S{a = 1}`, generic `Box<int>{1}`, in statement / initializer (`auto g = T{..}`, `S v = S{..}`) / argument / return
position. Working forms: declarations `T v{..};`, `new T{..}`, bare `{..}` args / returns. So closing `rv.G{0}` means a
new language surface (C++ functional brace cast / compound-literal expression), which waited for the maintainer.
Pick as proposed: accept `T{...}` as a value expression for every class type (bridge transparency: a use site does not know CFlat
vs C++), meaning exactly the declaration form `T tmp{...}` as a temporary; CFlat structs keep named-field rules. Planned
grammar: `braceConstruction : typeSpecifier '{' initializerList ','? '}'` in primaryExpression (no predicate).
Other option: keep it unparsed (C-like; use the declaration form) and close this item by design.
