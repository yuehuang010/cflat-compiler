# Member type paths (`Spec.name`): CFlat `static` fields (phases 2-3), unsigned `if const` statics

T37 (5837c4fa, 2026-10-05) made `Spec.name` name C++ member typedefs / nested types and CFlat struct `using`
members in every type position. MEMTYPE fixed the member-template path and non-generic closure aliases;
GENCB fixed closure aliases on generic owners; STATMEM fixed C++ static data members as value template
arguments. Items 1 and 2 remain; item 3 moved to p4.
Member-template and closure-alias coverage: `Test/test_generics.cb`, `Test/test_cpp_interop_template.cb`,
and `Test/library/cpp_t37_member_types.hpp`.

## 1. `static` on a CFlat struct field - phase 1 LANDED ac2818e5f (STATFLD)

Shared storage for non-generic structs with constant initializers. What still stays per instance (generic structs, owning
types, dynamic initializers) is phases 2 and 3 of `internal/plan/cflat-static-fields.md`.

## 2. `if const` on a C++ static above the int32 range - FIXED by IFC64 (stack71)

Wide C++ statics fold; a sign-sensitive operand folds only as a bare (parenthesis-transparent) leaf, else defers to codegen.
Still refused (clang accepts): `>>` on statics; `v > -1` style mixed-sign comparisons over unsigned statics.

## 3. A fixed-array bound that is not a compile-time constant is silently one element

MOVED 2026-11-18: the bug (compiler error until the feature is built) is
`internal/issue/p3/non-constant-array-bound-silently-one-element.md`; the feature (C VLA, optional) is
`internal/issue/p4/runtime-sized-arrays-vla.md`.
