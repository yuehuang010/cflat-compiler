# CFlat `static` struct fields: shared storage

Status: phases 1-4 DONE (phase 1 ac2818e5f, phase 2 36214d1f5; phase 3 STATDYN 45f225c1f; phase 4 STATNEST r1-r5).
Phase 3: a static data member is one storage per owner (per instantiation) when the file-scope global path builds it with
the right value. A run-time initializer (scalar, pointer, plain struct) runs once before `main`, in declaration order,
through the GLOBDYN list. An owning type without a written constructor (`string`, `unique`, `list<T>`, a struct with a
destructor) follows the globals ruling, so what a global refuses the static refuses; these are the only new refusals.
Still per instance: a type with a written constructor (own, base or contained field) when default construction runs one or
the value is not proven to convert (same type, exact parameter type, non-zero literal of its kind); a `const` without an initializer;
a non-owning type whose default construction is not a constant (call, sibling, non-const global or const pointer / float
field default, `&&` / `||`, array of interface classes without a constant list); an interface class holding a struct array
field (owning: only with `default` / `{}`, BucketAllocator, which no global folds); C record / `function<>` / scalar `simd`
fields (`function<>` only with an initializer), a field list with a run-time value; a type owning only through `if const` with
unproven defaults; a non-owning array that is not all constants; `simd` other than none / `default`; a pointer from a
literal (`= 0`); interface / view not naming a file-scope object / array; an initializer naming an instance field, method
or `this`; a static that implements an interface field or shares a nested type's name; `function<>` values, function
pointers, `using` aliases; statics of `[cpp]` / winrt owners. A comma
declaration is decided as a whole. `lock` clause statics and field initializer lists of non-generic types are refused.
Imported types carry their traits in StructData.StaticTraits (in the --init cache).
Open: `thread_local static` (wanted?); static member functions are not part of this plan.

## Ruling

`static` on a CFlat struct data member gets the C++ / C# meaning: one storage per struct (per instantiation of a
generic struct), not a per-instance field. Read and written as `Spec.value` and through an instance (`a.value`);
the initializer runs once. No interim refusal - the spelling already parses and both parents give it this meaning.
Storage follows the globals ruling (owning types legal, implicit consume an error, `move` re-inits, no exit-time
destruction).

## Today (measured 2026-11-18, Release, macOS arm64)

`struct Spec { static int value = 7; int x = 0; }`: `static` is accepted and ignored. The field is per instance
(`a.value = 9` leaves `b.value == 7`), `sizeof(Spec) == 8`, and `Spec.value` is refused with "'value' does not
name a value here". C++ static data members of imported classes already work (STATMEM 289499697 folds scalar
constexpr / const statics; runtime reads go through the C++ symbol).

## Phases (one branch each)

1. Storage and access. A `static` data member is left out of the struct layout and emitted as one module global
   per struct, mangled under the owner. `Spec.value`, `a.value`, `p->value` and a bare `value` inside a member
   function read and write it. Constant initializer only. Both `ParseDeclarationSpecifiers` copies; any new
   `StructData` field goes through the `--init` cache round-trip in the same change. Acceptance: the repro reads
   `b.value == 9`, `Spec.value == 9`, `sizeof(Spec) == 4`.
2. Generic structs: one storage per instantiation (`Box<int>.count` and `Box<long>.count` are distinct), merged
   across modules that instantiate the same type.
3. DONE (STATDYN r1/r2): non-constant initializers and owning types under the globals ruling.
4. DONE (STATNEST r1): a static inside a nested struct (any depth, generic and namespaced owners, `using` aliases),
   LSP hover / go-to-definition / completion for statics. Open: `--symbol-dump` of a nested static not checked.
   DONE (STATNEST r2): nest statics emitted in source order across the nest (no per-instance exception); `O.n` and
   bare outer statics from nested bodies (innermost, then outward; a bare name now beats a same-named global);
   `B<bool>.I` spelled alone builds the instance first. Open: LSP bare outer static from a nested body.
   DONE (STATNEST r3): the bare-name walk stops at the first struct with ANY member of the name (inner method,
   field, nested type or static beats an outer static; the `static` method twin too). A nested struct's default
   constructor is queued with the nest's statics, so `int k = n + 1;` reads a bare outer or own static.
   DONE (STATNEST r4): nested constructors and bodies compile right after the nest's statics, before the outer's own,
   in the order of a nest without statics. A nested generic instance owns its statics; a refused nest drops its
   waiting members. r5: a waiting body reopens every enclosing generic instance, not only its own.
   Newly refused in a nested struct, as at top level: `static P p = { a = 5 };` on a plain type (a file-scope global
   refuses it too), `static int a[3];` and a static inside a `lock` clause; they were per object before.
   Open: an outer static's initializer now runs ahead of the nested bodies in compile order.
   Open: C++ base members (a `[cpp]` struct with a C++ base) not probed; `using` alias names are not in the walk.

## Open questions (ask before the phase that needs them)

- Phase 1: is `static` allowed on a `[cpp]` struct field, and does it then bind as a C++ static data member?
- Phase 1: `static const` / compile-time use (`if const (Spec.value > 0)`, array bound, value template argument)
  - in scope, or a later phase?
- Phase 3: when does a non-constant initializer run - before `main` in declaration order (C++), or on first use
  (C#)? The parents disagree; the skill's rule says C++ wins, not confirmed for this case.
  ANSWERED 2026-12-05 (ruling in internal/issue/p3/cpp-capturing-closure-to-std-function.md, plan
  global-dynamic-initializers.md): before `main`, in declaration order, as for file-scope globals.
- Phase 3: thread-local static members (`thread_local static`) - wanted?
- Static member FUNCTIONS are not part of this ruling.
