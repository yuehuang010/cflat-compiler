# Refuse a C++ wrapper whose body uses a declaration its request group does not reach (remaining)

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): a real build still refuses the bad wrapper, and a clean re-parse would break the one-parse compile budget.

## Fixed (CACHE-KEY)

The key defect is closed. Every request group built from a type owner now carries the dependency
groups of the request that registered that type (`cxxTypeOwnerDependencyGroups_`, written by
`NoteCxxTypeOwner`, read by `CollectCxxTypeOwnerGroups`), and the free-call wrapper
(`__cflat_free_*`) collects owners recursively. Measured on master e1c9f2121: `b * 4` on
`ckab.Box<ckal.Leaf>` (free operator template in one header, Leaf in another import line) was
keyed on the box header alone; two files pairing that header with two different `ckal::Leaf`
headers shared the key and the second printed garbage (clang 22.00). Legs: "CACHE-KEY" in
Test/test_cpp_interop_template.cb (int Leaf, 57150) and Test/test_cpp_interop_bridge.cb (double
Leaf, 44750). The originally filed `true == bits[0]` wrapper was already keyed sfinae + vector on
e1c9f2121.

## Fixed by CACHE2 (15d58fbbc, 2026-11-24): the refusal guard
CxxIncrementalGroup::UsesOutsideRequestIncludes refuses a wrapper (and the chunk-text functions it calls) whose body
uses a declaration the request's own includes do not reach, at RequestGeneratedCxxWrapperUncached and in
ReplayCxxDemandChunks (a refusal fails the whole replay, then the cache-bypassed retry runs). Negative-cached only when
no declaration of the name is reachable and the use is not an ADL result. Leg Test/errors/
err_cpp_wrapper_outside_request_includes.cb (master bound `pick(1.5)` to the unreached overload, 100; clang 1).
Residue (pre-existing class, CACHE2 review): accept/refuse can depend on what another compile left in the shared
cache - `xe2.cb` (leg shape) compiled after r1only + z fails its expect_error because analysis serves z's cached r2
and the guard only runs at link-time replay (master gave wrong values instead). Needs a ruling: re-resolving in a
clean TU costs a parse against the cold = 1 budget. Repros scratch/repro_keep/cache2/.

Also unrecorded: `cxxFunctionOwnerGroup_` keeps only the primary group of the request that
registered a free function. Import harvests (no dependency groups) register nearly all of them;
no repro of a function registered under a request with dependency groups.

## Carried from cpp-check-mode-cannot-repopulate-type-request-cache (closed by CACHE3 15d58fbbc)

CACHE3 made --check persist type-request entries (warm --check on test_cpp_interop.cb parses 3 headers, was 96) and
keys warm-served refusals by (failure scope, error location, mangled innermost instantiation, error line) so a warm
compile reports the cold diagnostics. Not done, out of that run's scope:
- re-keying the cache off the compiler build stamp (build-stamp ruling T397 governs);
- warm --check still runs clang in CxxRequestStage1 / EnsureCxxRequestPch; batching the stage-1 requests per import
  group was not attempted.
Repros: scratch/repro_keep/cache3/.


2026-12-16 (Fable ruling run): the "needs a ruling" line (re-resolve in a clean TU vs the cold = 1 parse budget) is a
request-cache and compile-time budget question, governed by the 2026-09-22 budget ruling and the T397 build-stamp ruling; it
was out of scope for that run (perf / cache items) and is NOT ruled here.
