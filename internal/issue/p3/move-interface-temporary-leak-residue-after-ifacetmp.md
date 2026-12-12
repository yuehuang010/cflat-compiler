# move-interface-temporary-leak-residue-after-ifacetmp

Residue of box 19 IFACETMP (8c40a467a, landed 2026-12-06; closed p2 move-interface-temporaries-leak-in-discard-and-borrow), from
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

1. STOP (LATEIFACE 2026-12-07): the callee behind a function value is unknown at the call and may retain, so no proof of
   borrow exists; leaking is the safe answer (the pointer twin leaks too). Closing it needs a ruling (e.g. function types
   carrying a borrow contract). Was: Borrow through a function value: `{ function<int(IV)> fp = use; int x = fp(mk()); } rep("funcptr");` -> live 1 (the pointer
   twin also leaks; unknown callee).
2. CLOSED (Box 19 LATEIFACE 8c40a467a, landed 2026-12-07: fat interface temps use the pointer twin's deferred release gate;
   late borrow chains, overloads, methods, cross-file late callees freed; retaining late callees keep the value, asan-clean).
   Residue (= master): a mutually / self recursive late borrowing callee stays live 1 (the cycle is assumed to retain).
   Was: Callee defined AFTER the call site: `int late(IV v);` declared, `{ int x = late(mk()); }`, body below main -> live 1 (the
   pointer twin uses deferred release gates; the fat interface value needs the same gate).
3. `mk() as A` is unchanged (temporary not released).
4. CLOSED (Box 19 IFACERES 8c40a467a, landed 2026-12-06: owner nulled before delete / move sink / retaining callee; raw stores and
   returns are borrows - ruling (a)). Was: Named-local interface type switch plus `delete` in an arm destroys the object twice on master too (`--run` prints
   made=1 live=-1; the review measured rc 133 as an exe): `{ IV v = mk(); switch (v) { case A* a => delete a; default => {} } }`.
5. Conservative rule: a type-switch arm that conditionally consumes or escapes the binding leaks (= master), e.g. an arm with
   `if (c) delete a;`, or a consume inside a loop in iteration 0 (`c3 d1`).
6. A STORED lambda that captures the binding and reads it after the switch keeps it alive: c1 d0 (leak, no use-after-free).

Verified on master 8c40a467a with `--run`: item 1 live=1, item 2 live=1, item 4 live=-1. Expected for 1-3, 5, 6: live 0. Expected for 4: one free (or a refusal of `delete` on the binding of a named local).
Full probes: scratch/repro_keep/ifacetmp/scratch/ifacetmp/extra.cb and scratch/repro_keep/ifacetmp/scratch/briefs/ifacetmp_review_r2..r4.md.
