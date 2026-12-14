# Pending-declaration flush re-checks every parked declaration on every flush (quadratic compile time)

Severity: p3 (compile-time performance; no wrong output). Found 2026-12-12 in the Mac/Windows perf pass.

`LLVMBackend::FlushPendingFunctionDeclarations` (cflat/LLVMBackend_ControlFlowAndFunctions.cpp) parks every
function declaration whose by-value return or parameter is still an opaque struct, and on EVERY flush re-runs
`FindIncompleteByValueAggregate` (type alias resolution + GetType per position) for every parked declaration,
re-parking the ones still incomplete. Parked declarations are mostly constructors / methods of structs defined
later in the file, so they stay parked until that struct body is reached.

Measured on macOS Release, `--check` (probe build, counters around the flush loop):

| File | flushes | re-checks | max parked | re-check cost |
|------|---------|-----------|------------|---------------|
| Test/test_basic.cb (18k lines, ~1000 forward-referenced structs) | 5691 | 2.49M | 1033 | ~415 ms of ~4.5 s |
| Test/test_generics.cb | 5794 | 2.65M | 871 | ~460 ms of ~3.6 s |

The cost is flushes x parked, so it grows quadratically with the number of forward-referenced aggregates.
The constant-factor part (vector regrowth after the move-out, an ExternAbiReturnShape copy per check) was
removed in the same pass; what remains is `FindIncompleteByValueAggregate` itself (~6% of the compile).

Repro: any file with many `struct S` uses ahead of their bodies, e.g. Test/test_basic.cb; profile with
`sample` (macOS) or wpr/xperf (Windows) and look under FlushPendingFunctionDeclarations.

## Fix direction

Skip the re-check while nothing it depends on can have changed. Recording the blocking `llvm::StructType*`
and skipping while it is still opaque is NOT exact on its own: a declaration can also complete when its type
name starts resolving differently (a later file-scope `using X = int;`, or a `dataStructures` entry getting a
different StructType - 11 direct `.StructType =` writers plus whole-StructData assignments). An exact fix needs
a type-mapping epoch bumped by every such writer (struct body completion, dataStructures insert/replace,
alias registration) and a per-declaration "checked at epoch" stamp; re-check only when the epoch moved.
Acceptance: emitted IR byte-identical on the suite, flush re-check count drops to roughly the number of
struct completions times the parked declarations blocked on them.
