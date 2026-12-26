# C++ header global initializer residue after HDRGLOB

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): values are right; a non-inline global in a shared header is invalid C++, and two headers with one guard macro is a header bug.

HDRGLOB (483f3b83d, ruled 2026-10-25 follow clang) landed: every harvested header global's dynamic initializer runs once at
startup, owned by the first source-ordered import of its header, in import order. Residue (repros
scratch/repro_keep/hdrglob/):

- `if const` import order: IFCORDER (483f3b83d) discovers an arm whose condition names a const from an imported .cb at
  its source position. Still late (init order 234 vs clang 324, values right): a condition naming a ROOT const declared
  earlier in the same file (kept late on purpose - folding it before its own imports would let a same-named imported
  const win, repro K12). The namespace-qualified imported const `if const (A.K == 1)` (P13) was fixed by GLOBINIT
  (2c561d55b): init order 324 = clang, and `A.K` never folds when `A` names a value.
- A non-owner header global that needs destruction keeps clang's own emission instead of being stripped (stripping
  crashed the MS ABI atexit stub): inline ones are guard-merged and run once; a non-inline external one shared by two
  import groups is an ODR violation that fails to link (master too).
- Pre-existing: the same include-guard macro used by two different header files is not deduplicated.
