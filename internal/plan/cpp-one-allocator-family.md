# One allocation family for CFlat and C++ new/delete

Status: PLANNED (ruled 2026-11-04, maintainer); phase 0 measured on macOS 2026-12-23, Windows open. Until it lands, the two families stay separate and mixing them for
scalar / CFlat types is a documented error (p3/run-cxx-runtime-link-and-exit-gaps).

## Ruling

The maintainer wants ONE `new`/`delete` family, so C++ code works inside a `program` construct: a C++ `new` executed on
a program thread allocates from that program's allocator, exactly like a CFlat `new` there, and a pointer allocated by
either language can be released by the other. Two families are the interim state, not the design.

## Today

- CFlat `operator new(i64)` / `operator delete(void*)` and the aligned pair live in `cflat/core/memory.cb`. They
  dispatch through `thread_local IAllocator __active_allocator` (null = malloc/free), then the `__try_owner_dealloc`
  hook (cross-program frees) and the HeapAudit hooks. `program` installs a per-thread BlockAllocator
  (`cflat/core/program.cb`) and frees it at program exit.
- C++ code calls the replaceable global allocation functions (`_Znwm`, `_ZdlPv`, ... on Itanium; `??2@YAPEAX_K@Z`,
  `??3@YAXPEAX@Z`, ... on MSVC), which resolve to libc++ / the MSVC CRT and go straight to malloc. A C++ allocation on
  a program thread bypasses the program allocator.
- C++ CLASS types already pair: CFlat `new C()` / `delete` of a C++ class call its operator new / delete (class
  operator pairing, 767ae268).
- Measured mismatch (WINRUN, box 7): C++ `new int` freed by CFlat `delete` works in the -o exe but corrupts the heap
  under Windows --run; CFlat `new int` freed by C++ `delete` corrupts the heap in the Windows exe too. Root cause of
  the exe case not yet known (two CRT heaps in one image is the first suspect).

## Direction

C++ allows a program to REPLACE the global allocation functions ([new.delete]; one definition per program, it beats
the library's). When the image contains C++ code, the compiler emits the replaceable family - plain, array, sized,
aligned, nothrow, aligned-nothrow, in the target's mangling - forwarding to CFlat's `operator new` / `operator delete`
and the aligned pair. C++ semantics kept: failure calls the new_handler loop then throws `std::bad_alloc` (nothrow
forms return null), size 0 returns a unique non-null pointer, sized delete ignores the size unless the allocator uses
it. CFlat's own `new`/`delete` do not change.

## Phases

0. Spike (no code kept). Matrix per platform (macOS -o, macOS --run, Windows -o, Windows --run): which family each
   C++ allocation site binds to; whether a main-image replacement wins for allocations made INSIDE libc++.dylib on
   macOS (weak-def coalescing) and inside the /MT CRT on Windows; why CFlat `new` -> C++ `delete` corrupts the Windows
   exe. Exit: the matrix in this file and a yes/no on "a replacement reaches library-internal allocations".
1. Replacement definitions, no `program` yet. Emit the family when a C++ TU or header import is present; forward to
   memory.cb. Cross-language scalar `new`/`delete` in both directions becomes legal: legs in test_cpp_interop flip
   from documented-error to value legs; the LANGUAGE.md "two families" line becomes "one family". Windows --run stops
   binding the operator new family to the host static runtime (WINRUN2) and binds the image's definitions.
2. Free routing (RULED 2026-12-24: address-range ownership, see "Rulings 2026-12-24"). Once both languages share the dispatch, a pointer can be freed under a
   different active allocator than the one that allocated it: C++ static-init memory (malloc, before any program)
   freed on a program thread, a C++-internal cache filled on one program thread and freed on another. Today only
   `__try_owner_dealloc` covers cross-program frees. Candidates: an allocator `owns(ptr)` query by address range
   (BlockAllocator knows its blocks), or an allocator-side header (NOT ruled in - see the 2026-09-04 note in
   delete-form-static-analysis.md). Pick one with the maintainer.
3. `program` teardown vs escaped C++ allocations (RULED 2026-12-24: retire, do not release, see "Rulings 2026-12-24"). The program allocator is freed at program
   exit, but C++ can park program-thread allocations in storage that outlives the program: function-local statics,
   libc++ locale / iostream caches, a C++ global container. Candidates: route allocations made under a C++ static-init
   guard (`__cxa_guard_acquire` window, MSVC `_Init_thread_header`) to malloc; or keep the allocator's blocks alive
   while any C++ static holds them; or refuse/document C++ statics initialized on a program thread. CFlat's own globals
   follow the Rust ruling (no exit-time destruction), which does not settle this.
4. Gates and measurement. A `program` leg (extend Test/test_allocators.cb or test_cpp_interop, no new test file) that
   runs `std::vector<int>` / `std::string` work inside a program body and proves the program allocator served it (its
   stats or HeapAudit) with no leak and no double free at exit; std_full tier-2 and test_libs parity unchanged (the
   extra dispatch must not move the C++ ratios); HeapAudit must not report libc++ static-lifetime allocations as leaks.
   Windows test.bat + macOS test.sh green.

## Out of scope

- `new T[n]` / `delete[]` across languages for non-trivially-destructible T: the C++ array cookie and CFlat's hidden
  count (`move T*` slot) differ. Stays a documented error unless phase 0 shows the layouts already agree.
- `malloc` / `free` mixed with `new` / `delete` in either language - undefined, as in C++.
- `--run` with `program` (refused: --run is single-threaded).

## Phase 0 results (macOS, 2026-12-23)

Probes: scratch/spike/ (gitignored). "today" = no replacement; "repl" = counting replacement of all 18
functions, brought in with `import cpp "repl.cpp";`. Windows: not measured. A header-inline `new int` / `delete`
pair shows 0 calls because clang elides it. Rechecked with an independent program: std::locale and
std::runtime_error internals reach the replacement in the -o exe and do not under --run.

Site (-o unless noted)    | today -o binds to                   | repl -o            | repl --run
new int / delete (.cpp)   | libc++abi operator new (lldb stub)  | new 1, delete 1    | new 1, delete 1
new T[] / delete[] (.cpp) | operator new[] stub                 | new[] 1, delete[] 1| same
aligned / nothrow (.cpp)  | stub (size, align_val_t) / nothrow  | align 1 / nothrow 1 | same
header vector<int>, shared_ptr | not measured               | new 1, sized 1     | same
libc++.1 internals        | not measured                        | 46/2/1/5 (libc++.1)| 0 (host)
throw (exception object)  | __cxa_allocate_exception stub       | 0                  | 0
std::thread state         | not measured                        | 3 (1 in libc++.1)  | 2
third-party dylib new     | import __Znwm from libc++ (nm -m)   | 1 (counted)        | refused (LogError)

Q2, replacement reaches library-internal allocations?
- -o: YES (libc++.1 callers and the dylib hit the image's definition; exe exports all 18, WEAK_DEFINES set).
- --run: NO for library-internal (0 counts); YES for the image's own calls. Host operator new is private.

Q3, cross-language, today (8 pairs x 4 modes, matrix5_master.tsv): all compile and exit 0, no crash.
--heap-audit: CFlat new -> C++ delete (scalar, array, aligned) gives one false LEAK each; the rest 0.

Q4, program bodies:
- Today: C++ allocations go to malloc, not the program allocator (p6_today). Default program allocator is
  MallocAllocator (passthrough). Statics survive exit.
- Forwarding repl (p7_fwd, -o): C++ allocations are counted by the program allocator; thread and early-ctor
  cases fine; --asan fine; --heap-audit: one false LEAK (400 B static vector freed at exit).
- Forwarding repl + explicit BlockAllocator (p8*):
  (1) BlockAllocator refuses size > 64 B (block_allocator.cb:97): CFlat new char[200] returns null silently;
      C++ string(100) throws bad_alloc in the program (first p8 run exit -1; cause inferred).
  (2) Program-thread static freed at process exit after its allocator is gone: abort "pointer being freed was
      not allocated" (p8b, rc 134).
  (3) Main-thread malloc block freed on the program thread: BlockAllocator.dealloc ignores it
      (block_allocator.cb:131-150), rc 0 (p8a).

Phase 1 must emit (macOS only):
- The 18 symbols: __Znwm __ZnwmRKSt9nothrow_t __ZnwmSt11align_val_t __ZnwmSt11align_val_tRKSt9nothrow_t
  __Znam __ZnamRKSt9nothrow_t __ZnamSt11align_val_t __ZnamSt11align_val_tRKSt9nothrow_t __ZdlPv
  __ZdlPvRKSt9nothrow_t __ZdlPvSt11align_val_t __ZdlPvm __ZdlPvmSt11align_val_t __ZdaPv __ZdaPvRKSt9nothrow_t
  __ZdaPvSt11align_val_t __ZdaPvm __ZdaPvmSt11align_val_t. Strong, default visibility.
- clang keeps replaceable operator new external even under a hidden pragma; visibility("hidden") is rejected
  against libc++'s declaration. No dead-strip or export-list flags exist in cflat/*.cpp (their effect unmeasured).
- Aligned pair: cflat binds operator new(i64, i32), clang expects (i64, i64) ("not bound", p2_v.log:30-35).
- Forward to memory.cb's bodies, never to C++ new.

Risks, in order: (1) program-thread blocks outlive their allocator (p8b, phase 3); (2) BlockAllocator 64 B cap
turns big C++ allocations into null / bad_alloc (p8); (3) --run splits the families; (4) mis-routed free: silent
leak or abort (p8a, p8b, phase 2); (5) HeapAudit false leaks for statics (p7 audit); (6) a dropped export
silently disables interposition; (7) aligned signature mismatch.

Facts for the open rulings (no decision):
- Phase 2: both mis-free directions measured (p8a, p8b). MallocAllocator hides both (p7). __try_owner_dealloc
  is set only by arena_allocator.cb and bucket_allocator.cb; BlockAllocator frees by address range.
- Phase 3: program-thread statics survive with MallocAllocator (p7), abort with BlockAllocator (p8b), and
  HeapAudit reports them as leaks (p7 audit).

Not measured: Windows; .c files; dyld-time frees; -dead_strip / export-list effects; --run image sites without
repl; libc++ internals without repl; Bucket/Arena as program allocators; aligned forwarding in a program;
--run with --asan / --heap-audit. --run + program runs (rc 0) though doc/CLI.md says rejected.

## Rulings 2026-12-24 (phases 2 and 3)

Phase 2, free routing. RULED 2026-12-24 (Fable, delegated by the maintainer; DEFAULT - no layout / ABI change; the 2026-09-04 note keeps the header out; veto open):
a free finds its allocator BY ADDRESS RANGE. `delete` first asks the thread's active allocator whether it owns the pointer, then the
registered allocators through the existing `__try_owner_dealloc` hook (BlockAllocator registers its ranges like arena and bucket do),
and a pointer nobody owns goes to malloc's `free`. Rejected: a per-allocation header (changes every block's layout, and malloc blocks
made before any program have none). Cost: one range test per free, only while a non-malloc allocator is active or registered; the
default MallocAllocator path is unchanged. Test consequence: p8a (main-thread malloc block freed on a program thread) is freed by
malloc instead of silently ignored. NOT decided: BlockAllocator's 64 B cap (C++ `string(100)` throws bad_alloc there), Windows.

Phase 3, teardown. RULED 2026-12-24 (Fable, delegated by the maintainer; COMPILER SAFETY - the release at program exit is the compiler's act; veto open):
a program allocator that still holds LIVE C++-FAMILY allocations at program exit is RETIRED, not released - its blocks stay mapped
until the process ends and its range stays registered, so a later `delete` of such a pointer (a static destructor, another thread)
is a no-op and a later read is valid. Each allocator counts live allocations that entered through the C++ replacement functions; a
count of zero releases the allocator as today, and CFlat-only programs do not change. Rejected: routing static-init guard windows to
malloc (misses libc++.1 internal caches and a C++ global container grown on a program thread, needs per-platform guard hooks);
refusing C++ statics on a program thread (libc++ makes them itself). Cost: a program whose C++ code parks or leaks one block keeps
its allocator's memory. Test consequence: p8b (rc 134 today with BlockAllocator) exits 0. NOT decided: HeapAudit wording for
blocks in a retired allocator (phase 4 already demands no false LEAK), Windows.
