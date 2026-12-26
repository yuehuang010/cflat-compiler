# `T{...}` as a value expression

Status: phases 1-2 LANDED for qualified / generic / member / root-qualified type names (branch fix/braceval, fix box 22,
2026-12-17); phases 3-4 (CFlat structs and generic instances, same names) landed as BRACECF. Plain-name `T{...}` waits for a maintainer ruling (see "Plain-name ambiguity"). Issue:
`internal/issue/p3/function-slot-null-zero-spellings.md`. A `T{...}` element of an enclosing brace list (aggregate
member, constructor argument, CFlat field) defers into the enclosing wrapper exactly as `T(...)` does there.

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

## Plain-name ambiguity (measured 2026-12-17, BRACEVAL)

The phase-1 rule as first written (`typeSpecifier '{' ...` in primaryExpression) changes existing meaning: block-scope and
for-init `T* name{...};` is valid both as a declaration and as `T * (name{...})`, and blockItem lists `statement` before
`declaration`, so ANTLR picks the expression. Measured flips: `S* p{a = 1};`, `S** p{};`, `for (S* p{}; ..)`,
`rv.G* p{};`, `a * b{1};`; corpus hit Test/errors/err_ptr_brace_init.cb:79. File scope and struct members are unaffected.
Option A (C++ [stmt.ambig] order: `declaration` before `statement` in blockItem and forCondition) changes 339 of 1676
corpus parse trees (e.g. `ba.dealloc(p1);` becomes a declaration) - rejected.
Option C, taken by the main session 2026-12-17 (reversible subset of the ruling): the type before the brace must be
qualified, generic, a member type or root-qualified (`braceConstructionType`); a declarator is never any of these, so the
conflict cannot arise. 0 of 1676 corpus trees change. Plain-name `G0{0}` / `S{a = 1}` stay unparsed until a maintainer
ruling.

## Open questions

- Generic deduction from the brace form (`Box{value = 3}`) - follows the 2026-12-05 designated-deduction ruling in
  `internal/issue/p3/generic-literal-deduction-leftovers.md`, after phase 3.
- Primitive `int{3}` / pointer types: not ruled; refused until asked.
