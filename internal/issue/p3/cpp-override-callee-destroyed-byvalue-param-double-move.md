# CFlat call into a C++ callee-destroyed by-value class parameter skips the move ctor

The [cpp] override half is fixed. OVRMOVE (2026-11-19) and then OVRDBL (box 19, 5d2843616) did it:
C++ dispatch into an override now enters a cloned body entry that does not destroy the parameter
(`CloneOverrideBodyKeepingParams`, gated per override by `CxxOverrideHasNonDestroyingEntry`). The
repro below now gives 108/1/0/2, matching clang. The T331 33101/33102 and T340 34003 Windows pins
were removed in the same change.

## Left: caller side (pre-existing, every CFlat call site)

When a CFlat caller passes `move x` into a C++ callee-destroyed by-value parameter, it relocates the
object without running the move ctor. Values are value/moves/copies/dtors on macOS arm64, using
`[[clang::trivial_abi]]` `rv.T`:
- free `rv.sinkT(move x)`: CFlat 7 0 0 1, clang 107 1 0 1.
- base dispatch `b->take(move x)`: 8 0 0 1 after OVRDBL, clang 108 1 0 1. Before OVRDBL it was
  108 1 0 2; that 108 came only from the twin's spurious forwarding move.
- The same gap explains these in-body cells: copy to a C++ sink, move to a C++ sink, and a
  conditional move. In each, the fix gives clang's values minus exactly one move, at the body's
  own call into `sinkT`.

Corpus and matrix: scratch/repro_keep/ovrdbl/scratch/rev_ovrdbl/ (probe.sh, rv.hpp, cases.txt).
Review notes: scratch/repro_keep/ovrdbl/scratch/briefs/ovrdbl_review1.md.

The caller sites that key on the type-level convention:
- LLVMBackend_ControlFlowAndFunctions.cpp:886
- LLVMBackend_Overloads.cpp 11733-11883 and 12155
- MainListener_Statements.cpp:8058
- MainListener_Conditional.cpp 4744-4799
- MainListener_Declarations.cpp:4527
- function and method values

These line numbers date from 2026-11-19, so re-grep them before use.

## Also left (pre-existing)

- `override rv.T give(rv.T r) { return r; }` crashes the compiler (rc 133) on master too (W_give
  in the corpus).
- Quality: for a callee-destroyed but trivially destructible class (every POD class on MS ABI),
  `CloneOverrideBodyKeepingParams` clones an identical body. Reusing the original would avoid the
  duplicate.

## MS ABI scope (inferred from clang Sema, not measured)

Under the MS ABI, clang's `isParamDestroyedInCallee()` is true for EVERY record, trivial ones
included. So on Windows the caller-side gap above affects every by-value class argument passed to
C++, not only `trivial_abi` ones.
