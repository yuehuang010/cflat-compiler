# C++ demand replay chunks: stored order and prefix of a recorded chunk

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): no program is known to reach it; new caches store dependencies first and a failed chunk is retried.

Merged 2026-11-23 from: cpp-demand-chunk-order-numbering-per-interpreter.md, cpp-default-wrapper-batch-chunk-stores-stripped-prefix.md.
Status 2026-11-23 (CACHEHYG 15d58fbbc): prefix half CLOSED (reviewed: the default-wrapper batch writer was removed in 93b361f67;
every demand-chunk writer stores whole prefix + offset; its source file was deleted in the fix). Numbering LANDED: a new
chunk is ordered above the highest replayed order (NoteReplayedDemandOrder); no repro reached the inverted-cache path in
22 probe compiles. Still open: the poisoned-instantiation entries a successful retry supersedes (see below).
Shared site: the demand replay chunk record built in `CxxIncrementalGroup::ParseRequest` (cflat/CxxIncrementalGroup.cpp, `replay.order = impl_->demandChunkSources.size() + 1;` and the `replay.prefixOffset` block right after it), replayed by `ReplayCxxDemandChunks` (LLVMBackend_CHeaderDemand.cpp / LLVMBackend_EmitAndLink.cpp), serialized in LLVMBackend_StateAndImports.cpp ("order", "prefixat").
Note 2026-11-23 (consolidation, grep only): no caller still passes `UnseenPrefixSource(wrappers)` without an offset - the three `UnseenPrefixSource` callers (LLVMBackend_CHeaderDemand.cpp x2, LLVMBackend_CxxRequestFunctions.cpp) all set `demandPrefixSource` / `demandPrefixOffset`. The stripped-prefix half may already be closed; confirm before building.

## From cpp-demand-chunk-order-numbering-per-interpreter.md

# C++ demand chunks are numbered per interpreter, so a cache can store a dependent chunk before its dependency

A new demand chunk's order is `demandChunkSources.size() + 1` (chunks in THIS interpreter + 1). A compile that
replays only part of a group's cached chunks numbers its new chunks below a dependency's stored order, and the
replay (stored lists merged, stable-sorted by order) then parses the dependent chunk first - e.g. a wrapper for
`std::cout << "x"` before the chunk that pulled in <iostream>. Mitigated 2026-10-02 (T3b, ReplayCxxDemandChunks
retries a failed chunk after the remaining ones, logged "out-of-order chunk(s) replayed late"), but an inverted
cache is never rewritten, so every warm compile of it pays the late replays (sub-ms each).

Also from the same review: a failed replay attempt keeps the include prelude, "poisoned" entries for failed
template instantiations, and emptied bodies on the explicit-instantiation path (same as a failed live request);
a header template that failed only because of the order could stay refused after its retry succeeds - not seen.

## Fix direction

Number a new chunk one above the highest order already replayed into the interpreter (or the live count, if
higher), so new caches always store dependencies first; keep the retry as the safety net. Consider clearing the
poisoned-instantiation entries a successful retry supersedes.

Found by: T3b review 2, fix timebox 2026-10-02.

## From cpp-default-wrapper-batch-chunk-stores-stripped-prefix.md

# C++ header default-wrapper batch chunk stores a stripped prefix (latent replay failure)

Found 2026-09-28 in the G1 cache-atomicity review (finding 6). No repro yet.

**Summary.** The header default-wrapper batch chunk (`cflat/LLVMBackend_CInterop.cpp` ~4498) still
stores `UnseenPrefixSource(wrappers)` without a `prefixOffset`. That is the D3 shape G1 fixed for demand
chunks: a chunk keeps only the prefix its own process had not seen yet, so a replay in another process
whose group saw a different history fails with "use of undeclared identifier '__cflat_user'" (or similar)
and forces a whole-compile bypass retry.

**Trigger.** Only when a group has seen wrapper units before its header harvest; not reproduced.

**Fix direction.** Store the whole prefix plus its offset, as `CxxIncrementalGroup::ParseRequest` does
after G1, and replay through `UnseenPrefixSource` at that offset. Pin with a check in the
`cxx_request_cache_consistency` test.sh stage.
