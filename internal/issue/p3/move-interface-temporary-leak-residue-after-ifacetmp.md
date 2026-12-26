# move-interface-temporary-leak-residue-after-ifacetmp

Residue of box 19 IFACETMP (e00e61cbb, landed 2026-12-06; closed p2 move-interface-temporaries-leak-in-discard-and-borrow), from
the IFACETMP report and Opus reviews r2-r4. All shapes below behave the same as master (leak, no double free) except item 4.

- Type: leak of a `move` interface temporary (item 4: double free)
- Severity: LOW (items 1-3, 5, 6), MEDIUM (item 4)

Shared prelude:
```cflat
import "cruntime.cb";
int gC = 0; int gD = 0;
interface IV { int val(); };
class A : IV { int val() { return 1; } ~A() { gD++; } };
move IV mk() { gC++; return new A(); }
int use(IV v) { return v.val(); }
void rep(const char* name) { printf("%s made=%d live=%d\n", name, gC, gC - gD); gC = 0; gD = 0; }
```

1. CLOSED (box 22 IFACEFP, per the 2026-12-16 ruling): an owned interface / pointer temporary passed to a non-move slot of a
   function value is released at statement end when the result cannot borrow and every target the value can hold is known
   and none is a sink (CreateIndirectCall). Residue (safe leak, = master): a function value received as a parameter (target set
   unknown) and a pointer-holding result keep the temporary. Was: STOP (LATEIFACE 2026-12-07): the callee behind a function value is unknown at the call and may retain, so no proof of
   borrow exists; leaking is the safe answer (the pointer twin leaks too). Closing it needs a ruling (e.g. function types
   carrying a borrow contract). Was: Borrow through a function value: `{ function<int(IV)> fp = use; int x = fp(mk()); } rep("funcptr");` -> live 1 (the pointer
   twin also leaks; unknown callee).
2. CLOSED (Box 19 LATEIFACE e00e61cbb, landed 2026-12-07: fat interface temps use the pointer twin's deferred release gate;
   late borrow chains, overloads, methods, cross-file late callees freed; retaining late callees keep the value, asan-clean).
   Residue (= master): a mutually / self recursive late borrowing callee stays live 1 (the cycle is assumed to retain).
   Was: Callee defined AFTER the call site: `int late(IV v);` declared, `{ int x = late(mk()); }`, body below main -> live 1 (the
   pointer twin uses deferred release gates; the fat interface value needs the same gate).
3. `mk() as A` is unchanged (temporary not released).
4. CLOSED (Box 19 IFACERES e00e61cbb, landed 2026-12-06: owner nulled before delete / move sink / retaining callee; raw stores and
   returns are borrows - ruling (a)). Was: Named-local interface type switch plus `delete` in an arm destroys the object twice on master too (`--run` prints
   made=1 live=-1; the review measured rc 133 as an exe): `{ IV v = mk(); switch (v) { case A* a => delete a; default => {} } }`.
5. Conservative rule: a type-switch arm that conditionally consumes or escapes the binding leaks (= master), e.g. an arm with
   `if (c) delete a;`, or a consume inside a loop in iteration 0 (`c3 d1`).
6. A STORED lambda that captures the binding and reads it after the switch keeps it alive: c1 d0 (leak, no use-after-free).

Verified on master e00e61cbb with `--run`: item 1 live=1, item 2 live=1, item 4 live=-1. Expected for 1-3, 5, 6: live 0. Expected for 4: one free (or a refusal of `delete` on the binding of a named local).
Full probes: scratch/repro_keep/ifacetmp/scratch/ifacetmp/extra.cb and scratch/repro_keep/ifacetmp/scratch/briefs/ifacetmp_review_r2..r4.md.

## Ruling 2026-12-16 (item 1, a temporary passed through a function value)

RULED 2026-12-16 (Fable, delegated by the maintainer; PRECEDENT 2026-08-22 (maintainer) "a borrowed pointer a callee stores past
its owner is the user's responsibility, as in C++" + the measured fact that `move` is part of the function-pointer type; veto
open): an owned temporary passed to a NON-`move` parameter of a function value is released at the end of the full expression,
like a C++ temporary; `fp(mk())` no longer leaks. No new function-type contract is needed: `function<int(IV)>` cannot hold a
sink. Rejected: the guaranteed leak on every such call (a leak is the compiler's own act; a retained borrow is the user's).
Test consequence: the `funcptr` line prints `made=1 live=0` (today live=1); the pointer twin the same. Changes a runtime
result. NOT decided: a DIRECT call whose callee summary shows retention (`keep(mk())` below keeps today's deferred release).

Measured 2026-12-16 on master f68c2f7cd (-o), with the declarations above plus
`int sink(move IV v) { return v.val(); }  IV kept = default;  int keep(IV v) { kept = v; return 2; }`:
`{ int x = use(mk()); } rep("direct");` -> `made=1 live=0`; `{ function<int(IV)> fp = use; int x = fp(mk()); } rep("funcptr");`
-> `made=1 live=1`; `{ int x = keep(mk()); } rep("direct-keep");` -> `made=1 live=1`. `function<int(IV)> fp = sink;` rc 1
"function 'sink' has no overload matching the 'move' modifiers of function pointer signature (IV) - 'move' is part of the
function-pointer type and must agree on both sides"; `function<int(move IV)> fp2 = use;` is refused the same way.

## Attempt 2026-12-16 (box 22 NATBATCH, Codex Luna; dropped at the three-attempt limit)

1. Registering pointer temporaries passed through indirect calls: the pointer twin still reads 0 destructor calls (wanted 1).
2. Releasing on the function signature's non-`move` flag alone: `test_move` aborts in `testTempUniqueFieldBorrowAccepts` (a result
   borrowed out of the temporary's unique field is freed too early).
3. Adding a pointer-derivation guard and an owning-field guard: the same fixture still fails.
So the release needs the rule direct calls use for a result that borrows from a temporary argument; start from that code, not from the
signature. Interface `function<>`, `Lambda<>` and the void / early-return paths were not reached.
