# Non-incremental C++ request mode still refuses what the incremental executor binds

**Summary.** Keep `CFLAT_CPP_INCREMENTAL=0`; the fallback must bind what the default incremental executor binds.
Both fallback crashes are fixed (GEP APInt width compare, landed 33e7a93c; Clang CodeGen over an error expression in a
constructor member initializer), so only refusals remain - p3 per the ruling.

**Switch.** `UseCxxIncrementalRequests()` in `cflat/LLVMBackend_CInteropShared.h` reads `CFLAT_CPP_INCREMENTAL`: unset
enables the incremental executor; `0`, `off`, or `false` disables it. Not documented in `doc/CACHING.md` or `doc/CLI.md`.
No suite leg runs the fallback.

**Repro.** Fresh `CFLAT_CACHE_DIR`, `-i Test/library`, `-o`, `CFLAT_CPP_INCREMENTAL=0`.

Fixed by NOINC (fix box 16), each measured on master and on the fix:
- calloc: a fallback request TU walks its whole include graph, so every type request re-harvested libc's `::calloc`
  (out of the import's scope, size_t spelled `unsigned long`) and the next `calloc((i64)n, ...)` call in core/list.cb
  was ambiguous with core's `calloc(win_usize, win_usize)`. Fallback requests now drop plain free functions their
  headers declare (an incremental chunk never re-harvests them), after the PCH-retry judgement.
- `struct Holder { std.unique_ptr<cppon.Cls> p = default; }` + `h.p = std.unique_ptr<cppon.Cls>(new cppon.Cls(7));`:
  "selected deleted operator '='" (the inline move assignment had no emitted body). Assignment now requests a refused
  operator= body on use in the fallback (EnsureCxxAssignmentProjected), named-variable and struct-field paths.
- `[cpp] struct E : std.enable_shared_from_this<E>`: "base ... is not a C++ class". Two causes: the extractor's
  operator= overload probe (AssignmentSelectsConstRef) left a protected-access error as the TU's first clang error
  (now suppressDiagnostics), and the fallback ODR-used the protected destructor (now skipped).

Fixture first stops (rc 1 = compile refused), master -> fix:
- `Test/test_cpp_interop_bridge.cb`: calloc (list.cb:48, reported as bridge 48,31) -> 1013 -> 3504 (below).
- `Test/test_cpp_interop_template.cb`: 423 enable_shared_from_this -> 431 (below).
- `Test/test_cpp_interop.cb`: calloc (reported as application.cb 48,31) -> 282 (below).

Fixed by NOINC2 (15d58fbbc, 2026-11-24), each measured on master and the fix under noinc: the four 2026-11-19 open
items. Eager broken inline bodies (interop 282) are tolerated in the one-shot import and requests; a free function or a
polymorphic class whose final overrider reaches a tolerated broken body is refused with clang's text (never emitted as
an empty body); CRTP over the incomplete [cpp] struct (template 431) binds; one-shot wrapper TUs declare the [cpp]
structs they name (bridge 3504, make_shared + shared_from_this); static_assert text keeps the "clang: " prefix.

## Open (measured 2026-11-24 on the NOINC2 exe, fresh cache, -o)

- `std::map<int,S>` over a CRTP [cpp] struct (`makem`): "no matching function for call to '__construct_at'" under
  noinc; default mode recovers through the incremental dropped-declaration retry, which the one-shot path lacks.
- Fixture first stops under noinc (each the same or later than master noinc, which stops earlier):
  `Test/test_cpp_interop_template.cb` 628,28 "unknown generic function 'T358Gate'";
  `Test/test_cpp_interop_bridge.cb` 4047,4 "no operator '!=' for type 'cpptw.PrivateIterSeq<int.Iter<false>>'"
  (master noinc: "cannot range-for ... begin");
  `Test/test_cpp_interop.cb` 2987,22 "(t138.P<int, int>) struct and class is not initialized on the stack.", then
  3696,14 (t161.Tpl<int>.m).
- Wording: a static member reaching a broken body says "member 'sbad' of C++ class 'rb.KS' cannot be instantiated ...
  (clang: ...)" under noinc vs "clang: ..." by default (accepted by review: binding it would leave the emptied body
  callable); in a multi-error header the refusal cause can name a different broken body than default mode does.
- Errors raised during template instantiation inside header bodies are tolerated for the import only, not for
  requests.

RULED 2026-10-31 (maintainer): KEEP the non-incremental switch; the divergence is a real defect to FIX, not a path to
delete - the fallback must bind what the incremental executor binds. Severity: p3 while the fallback only refuses; a
CRASH in the fallback is p2.

## Box 19 NOINC3 re-measure (2026-12-06, stack180, not landed)
Full fixtures in no-inc mode hit a 60 s timeout before a first diagnostic, so whole-fixture first stops are unmeasured. Reduced stops
(incremental passes each): T358Gate<> direct construction "unknown generic function" (one-line fix in ParseGenericCall classification,
guarded by !UseCxxIncrementalRequests(), kept as scratch/repro_keep/noinc3/noinc3_t358gate.patch, not landed); then T358GP<> "type was
not present in request result" (one-shot request keeps the <> spelling but returns no record; 3 attempts failed); PrivateIterSeq<int>
range loop "no operator '!=' ... Iter<false>" (clang 6); std::map<int, CrtpFieldSelf> "no matching function for call to
'__construct_at'" (clang 73). Probes scratch/repro_keep/noinc3/scratch/.
