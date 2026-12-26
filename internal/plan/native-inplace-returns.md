# Native in-place returns (INRET)

Issue: internal/issue/p3/self-pointer-struct-return-not-in-place.md, "Still open: function returns".
Ruling 2026-10-25: C++ guaranteed-elision semantics for every ctor- or dtor-bearing native struct;
plain data keeps the register return.

## ABI

A function whose return type `T` (by value: not pointer, alias, view) satisfies
`IsInPlaceConstructedStruct(T)` returns through a hidden sret pointer to the caller's final slot
(`void f(T* sret, ...)`), exactly the shape the lowered CFlat route (struct with a C++ field,
`IsLoweredCFlatOnlyStruct`) already uses. New predicate `ReturnsViaNativeSret(T)` (= in-place and
not on the C++ route); `ReturnsViaSretAbi(T)` = `ReturnsViaInPlaceSret(T) || ReturnsViaNativeSret(T)`.
`ReturnsViaInPlaceSret` itself is NOT widened: it also steers ctor ABI, field/array/new
construction, which INPLACE already handles natively (the box-22 spike widened it and crashed).

The result keeps CFlat by-value ownership (a produced temporary, never a C++-owned slot). Only a
prvalue (`return T(..)`, a sole call, a ternary of calls) builds in the slot, plus NRVO locals
(namedReturnElision_) not initialized by `move`; an NRVO local still takes the by-value path (a
self-store), so every return check runs on it. Every other operand (parameter, `move x`, field,
move-initialized local) keeps the by-value return stored into the slot, so dtor counts are master's.

## Places that must agree (all switch ReturnsViaInPlaceSret -> ReturnsViaSretAbi at RETURN sites)

- Recipe: ComputeCxxReturnAbiRecipe (declaration, definition, ForwardRefScanner signatures, default
  parameter wrappers, generic instances all go through CreateFunctionDeclaration -> this recipe).
- --init: the recipe is rebuilt from the cached signature by the same function
  (LLVMBackend.cpp restore, CodegenHelpers inferred recipe); InPlaceConstruct/InPlaceDecided are
  already serialized, so no new field.
- Function pointers / function<> / Lambda: GetFunctionPointerType-like builders
  (ControlFlowAndFunctions ~3486, Interfaces ~1903) and their indirect call (prepareCxxSret ~870).
- Interfaces: vtable thunks (Interfaces ~1572, ~1719) and interface dispatch.
- Return statement (Statements ~4570): `cxxSretReturn` arms the slot; prvalue `return T(..)` /
  `return mk()` build into it; `return local` moves once (or NRVO); ternary per arm.
- Caller (Overloads ~16714): a native sret call is handled like a native ctor result: armed
  declaration slot (`T r = mk()`) or adopted rettemp; a statement temp (`mk().heap`) is a produced
  temp destroyed at full-expression end; `r = mk()` takes a temp then move-assigns as today.
- Ledgers keyed on the call value (owned-return, launder, produced-temp, ProducingCallOf): the
  loaded result carries `cflat.native.ctor.result`, so ProducingCallOf finds the sret call.

## Out of scope (this round)

- Generic instances (`unique<T>`, `list<T>` elements, any `MangledBase(T) != T`):
  IsInPlaceConstructedStruct already answers false; they keep by-value returns.
- By-value parameters of in-place types (C++ constructs the parameter in place; CFlat copies).
- Copy-assignment `r = mk()` keeps C++ semantics (self pointer refers to the temp, as clang).
- Structs whose in-place answer is false because a member was a shell when the struct completed.

## Acceptance

Issue repro prints d=1 c=14; return T(..), T r = mk(), return local, nested return, method,
function pointer, Lambda, interface method, recursive returns keep `p == &obj.v` at -O0/-O2, warm
and --no-cache, --asan; dtor counts equal the clang++ twin; plain-data struct IR keeps the register
return. Legs: Test/test_basic.cb beside the INPLACE legs.
