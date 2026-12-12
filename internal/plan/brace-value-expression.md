# `T{...}` as a value expression

Status: PLANNED (ruled 2026-12-05, maintainer accepted the rule-issues pick). Not started. Issue:
`internal/issue/p3/function-slot-null-zero-spellings.md` (the open `rv.G{0}` item).

## Ruling

`T{...}` is a value expression for every class type - a CFlat struct, a generic instance, an imported C++ class, plain or
namespaced - meaning exactly the declaration form `T tmp{...}` as a temporary of the full expression. CFlat structs keep
named-field rules (`S{a = 1}`; positional stays refused as it is for `S v{1}`), C++ classes keep clang's brace rules. A use
site does not know CFlat vs C++ (bridge transparency 2026-09-17). No parser predicate (2026-08-27).

## Today (measured 2026-11-23 on master, FNBRACE phase A)

`T{...}` does not parse as an expression for ANY type: namespaced C++ `fnzero.G{0}`, plain C++ `G0{0}`, CFlat struct
`S{a = 1}`, generic `Box<int>{1}`, in statement / initializer (`auto g = T{..}`, `S v = S{..}`) / argument / return position.
Working forms: declarations `T v{..};`, `new T{..}`, bare `{..}` arguments and returns.

## Phases (one branch each)

1. Grammar. `braceConstruction : typeSpecifier '{' initializerList? ','? '}'` reachable from primaryExpression, rules only.
   Before any listener work, prove with a parse-only matrix that no existing statement changes meaning: an identifier
   directly followed by `{` must not already be legal in expression position (control-flow headers end in `)`, soft keywords
   that open a block, lambda bodies, `expect_error(...) {`, `lock(...) {`, `case X: {`). If one does, stop and report - the
   alternative is narrowed, never guarded. Acceptance: Release suite parses unchanged; ANTLR reports no new ambiguity.
2. C++ classes: lower as the declaration form's temporary (same request path as `T v{..}`), in initializer, argument, return,
   member-access (`T{..}.m()`) and discarded-statement position; destroyed at full-expression end, elided where the declaration
   form is. Acceptance: `rv.G{0}` and the FNBRACE cell list = clang++ -std=c++20.
3. CFlat structs and generic instances: named-field temporaries (`S{a = 1}`, `Box<int>{value = 1}`), ownership as for a
   call-result temporary. Acceptance: value and leak legs in Test/test_initializer_list.cb.
4. ForwardRefScanner: instantiate generics named only inside a brace value expression.

## Open questions

- Generic deduction from the brace form (`Box{value = 3}`) - follows the 2026-12-05 designated-deduction ruling in
  `internal/issue/p3/generic-literal-deduction-leftovers.md`, after phase 3.
- Primitive `int{3}` / pointer types: not ruled; refused until asked.
