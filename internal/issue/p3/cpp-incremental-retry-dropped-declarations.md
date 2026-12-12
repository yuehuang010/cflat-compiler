# Incremental C++ request retry after a failed chunk: DropBlamedDeclarations can keep poisoned or base-less declarations

Merged 2026-11-23 from: cpp-incremental-retry-after-failed-parse-crashes.md, cpp-tu-odr-split-intermittent-base-lost.md.
Shared site: the retry loop of `CxxIncrementalGroup::ParseRequest` and `DropBlamedDeclarations` (cflat/CxxIncrementalGroup.cpp; verbose "incremental request dropped declarations after"). Both are latent / not reproduced on demand; the first step of one run is a repro, then one guard on the retry (refuse or hard-diagnose a retry whose dropped part holds a generated `__cflat_user` record or a member poisoned by the failed attempt).

## From cpp-incremental-retry-after-failed-parse-crashes.md

# Incremental C++ retry after a failed parse can crash clang's GenModule

Bucket: p3 (latent crash; the one known trigger is closed). Found 2026-09-25 on
fix/cpp-implicit-ctor-adam (3da52cb5), analysed by a Fable advisor against the pinned LLVM 23.1.0
sources.

## Mechanism

IncrementalParser::ParseOrWrapTopLevelDecl checks hasErrorOccurred(), then runs
Local/GlobalInstantiations.perform() and HandleTranslationUnit. An error raised in that
post-check phase makes CodeGeneratorImpl::HandleTranslationUnit reset its module
(ModuleBuilder.cpp ~319) and IncrementalAction::GenModule dereferences the null module
(IncrementalAction.cpp ~116). A retry chunk whose kept declarations reference members poisoned by
the failed attempt hits this. Interpreter::Undo is not a fix (a failed parse registers no PTU).

## State

The known trigger (a member default-argument wrapper re-emitted by a later type request, then
DropBlamedDeclarations retry) is closed by 3da52cb5: every `__cflat_dflt_` name in a chunk is
looked up in the live TU and renamed, and a wrapper redefinition outside a wrapper batch is a
hard failure. Other DropBlamedDeclarations retries remain (libtorch t31 cold: 17 ordinary ones,
none crash). If one ever crashes: catch the condition before GenModule (e.g. check
hasErrorOccurred() after the parse returns and before code generation in cflat's own wrapper),
or turn that retry into a hard diagnostic naming the first clang error.

## Second trigger (closed 943ea9ab)

libtorch t14-t16 (first bad 9b825a07): a wrapper naming a protected nested type failed a type
request, and the retry's rename rebuilt bitcode from clang's per-chunk module, dropping bodies.
943ea9ab renames inside the harvested bitcode and builds no wrapper that names a non-public nested
type; guard legs 3637-3639 (cppexp::PrivLoader).

## Repro attempts (2026-11-10, a3retry; no crash, no fix)

Master exe, `CFLAT_CACHE_DIR` isolated, `-B -v`. Headers are in-repo shapes, not system headers.
None of the three entered DropBlamedDeclarations (0 "dropped declarations" lines), so none
exercised the trigger.

1. `template <class T> struct Box { T v; int plain(); int get() { return v.missing(); } int
   twice() { return get() * 2; } };` with `Box<int> b = default; b.twice()`: located error
   "member 'twice' of C++ class 'Box<int>' cannot be instantiated" (rc 1), no retry.
2. `template <class T> struct Sm { static const int k = T::nothing; int plain(); };` with
   `Sm<int> s = default; s.plain()`: "could not be instantiated: clang reported an invalid
   specialization" (rc 1), no retry.
3. `template <class T> struct Da { T v; int get(int k = T::missing()); };` with
   `Da<int> d = default; d.get()`: "clang: type 'int' cannot be used prior to '::'" (rc 1).

Retries on master are reached only from generated-code errors: test_cpp_interop.cb with -v
logs 71 "dropped declarations" lines (mostly "use of undeclared identifier 'a1'" and "no
matching constructor").

Lead, unverified: DropBlamedDeclarations (CxxIncrementalGroup.cpp ~622) drops a kept-or-blamed
segment for a failed member only when its text is `::m)`, `->m(` or `.m(`. The generated
static-variable use helper (LLVMBackend_CHeaderDemand.cpp ~2330) is `(void)&Marker::var;`, which
none of those match. A static member that fails, with its error blamed elsewhere in the chunk,
would then be kept and re-parsed against the poisoned member. Next attempt: force a retry whose
blamed segment is a sibling helper, not the static-var helper.

## From cpp-tu-odr-split-intermittent-base-lost.md

# Intermittent: a C++ TU sees a [cpp] struct without its C++ base (ODR split), freeing through the wrong delete

Summary: one test.sh Release run on master 3deaad3e (box 7 run 2, 2026-10-31) built a test_cpp_interop.bin that returns
3421 (leg ~15739, T320UniqN: `[cpp] struct T320UN : cppon.Cls` with its own operator new only, `unique<T320UN>` drop must
free through cppon::Cls::operator delete). In that binary the default_delete<T320UN> / ~T320UN code (C++ side) calls the
global ::operator delete(void*, size_t) and T320UN's D2 does not call cppon::Cls::~Cls, while the CFlat side and the
constructor do see the base: two C++ TUs disagreed about T320UN's declaration.
Not reproduced: the same exe, same source, cold fresh CFLAT_CACHE_BUILD_STAMP, warm bar stamp, warm + --error-on-cpp-reparse,
and a second full test.sh run all pass; an isolated repro passes cold and warm. The bad compile ran under parallel
test.sh load with the other C++ interop tests sharing the header/request cache.
Evidence: scratch/repro_keep/odr_t320/ (bad_rc93.bin, its compile log, bad.dis vs good.dis call-chain diff).
Fix direction: find where the C++ request for unique_ptr<T> / default_delete<T> gets the [cpp] struct prelude (incremental
executor TU vs request-cache entry); check that the prelude text for a [cpp] struct always includes its base list and that a
cache entry keyed without the base cannot be reused; loop the full test.sh interop tier under load to reproduce.
2026-11-01: second sample - the fix/mix18ctor torch bar (test.sh -j 4 under load ~6.5, another bar's Luna run in parallel) built a
test_cpp_interop.bin returning 3421 (rc 93) on every run; binary kept as scratch/repro_keep/odr_t320/bad2_mix18ctor_rc93.bin.
2026-11-01 Opus investigation (1 h, report scratch/repro_keep/odr_t320/odr_investigation_2026-11-01.md): no repro in 6 setups (fresh,
warm, full test.sh, shared-group siblings cold, err tests, aged markers). Only the cpp_interop_basic.h group companion defines ~T320UN, so
the bad compile saw T320UN without its base INSIDE that one group - not a cross-TU split. Both failing bars ran on a bloated local cache
(bar_wt.sh uses --init-local, 18 min prewarm vs 2 min clean). Hypothesis (unverified): a failed chunk attempt defines a [cpp] struct while
::cppon::Cls is not visible; the rollback keeps that class, the retry hits "redefinition of 'cf5x...'" (seen for enable_shared_from_this
structs), drops it and reuses the base-less class silently. Next: reproduce with the bloated cache + -v and grep "dropped declarations after"
/ "redefinition of 'cf6x54333230554e'"; candidate guard = refuse a retry whose dropped part holds a generated __cflat_user record.
