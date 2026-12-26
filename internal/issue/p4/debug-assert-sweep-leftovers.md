# Debug assertion sweep leftovers

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): only the unoptimized Debug compiler runs out of stack or time; the Release compiler is unaffected.

Remaining:

- `Test/test_cpp_interop.cb` Debug compilation exceeded 900 seconds three times after the mangle
  fix. The first attempt stopped near line 3820; later attempts reached line 8694 in the pointer
  overload negative cases before timeout. The final attempt used the parser code restored to its
  original state. A 25-second sample could not inspect the process under this sandbox.
Repro: run each Test/*.cb with x64/Debug/cflat -B (one at a time, gtimeout 900).
- 2026-11-01 sweep (macOS Debug, every Test/*.cb except test_cpp_interop): `Test/test_operators.cb`,
  `Test/test_collection_leaks.cb` and `Test/errors/err_ternary_nesting_depth.cb` overflow the 8 MB main-thread
  stack (`___chkstk_darwin` in `MainListener::ParsePostfixExpression` <- `ParseUnaryExpressionImpl`) before the
  `kMinStackHeadroomBytes` (256 KB non-Windows) recursion guard fires: unoptimized clang frames are far larger
  than Release ones. Release is fine. Fix direction: a Debug-only headroom like the Windows one, or run the
  compile on a thread with a larger stack - check test_operators still compiles under Debug either way.
- Tried 2026-11-01: a macOS `LINKER:-stack_size,0x4000000` (64 MB main stack, like Windows /STACK) fixes the Debug
  overflow of test_operators / test_collection_leaks, but REJECTED: err_ternary_nesting_depth is calibrated to the 8 MB
  stack (Release then compiles the 100-deep ternary and the expect_error fails), and Debug still SIGBUSes inside ANTLR's
  unguarded `TerminalNodeImpl::getText` recursion. A Debug-only fix must keep Release acceptance identical.

## Box 19 DBGSWEEP 5d2843616 (2026-11-29)
FIXED: the `err_cpp_header_leaves_scope_open` IncrementalParser EOF assert (removed sentinel forceEof in
CxxIncrementalGroup.cpp); lazy-core use-list asserts under `--check` (materialized_users / materialized_uses in
FunctionPointerTarget(s)FromStorage and PointerValueRootImpl; `--check` links C inline demand bodies only when some
are requested and skips C++ companion linking / routing / deferred gates); getTerminator on unterminated blocks
(getTerminatorOrNull at 8 sites); `cflat.const.cast` levels metadata i8 -> i32; RejectUnsizedCxxLayout before the
return-ABI alignment query (opaque virtual base). Debug sweep (rounds 1-3, scratch/repro_keep/dbgsweep/): top-level
Test/*.cb except test_cpp_interop 38/48 pass, Test/errors 990/995, examples 35/44 - every remaining failure is the
stack overflow below or Windows / sandbox / vcpkg only.
Stack overflow (macOS Debug) PARKED after two rounds: 1/2/4 MB headroom does not help; a 64 MB compile thread with
16/32/36 MiB caps fails because test_operators needs > 38 MB and the ternary depth test reaches ~39 MB in Debug -
no safe margin under the 8 MB-calibrated err_ternary_nesting_depth. Debug stack overflows: test_collection_leaks,
test_function_ptr, test_generics, test_math, test_operators, err_const_pointer_write, err_ternary_nesting_depth,
9 examples (cocoa_native_settings, fedit, fedit_jsx, gallery, map, mempress, charts, pead, chart_export).
Cost note (review): `--check` now materializes the core whenever any inline C signature is registered, used or not.
