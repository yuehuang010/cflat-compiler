# Interface return call-borrow: what remains after T522

T522 (ruling 2026-10-25, Rust lifetime elision) closed every dangle in the former p2
`iface-return-dangle-via-calls-aggregates-and-rebinds.md`. Legs: `Test/errors/err_iface_return_call_borrow.cb`
(refusals), `testInterfaceReturnCallBorrowAcceptSet` in `Test/test_interface.cb` (accepted controls).
Callee summaries are definition-order independent (calls to bodies emitted later are decided at
module end, compositionally) and recursive groups are summarized to a fixed point.

## Ruling-allowed refusal

- Variable-index overwrite loop `s[1] = alias; for (j) s[j] = &g; return s[1];`: a may-write with no
  kill. Master refuses it too; the ruling lets it stay refused.

## Pre-existing, separate mechanism

- `T* get(T* p) { T x; p = &x; return p; }` returns its own frame through a reassigned parameter
  (repro `scratch/rev_t522_sol_cases/param_rebind.cb`, stack-use-after-return on master too). This
  needs the callee's own pointer-return check, not the call-borrow rule.
- A pointer hidden behind an explicit cast (`h.c = (char*)&x;` in a `char*` field, then cast back and returned as an interface) is outside the tracked model: explicit casts erase the type that type narrowing relies on (repro `scratch/rev_t522r4_sol_cases/erased_char_local.cb`; dangles on master too).
- A ternary of two pointer locals returned as an interface (`return k==0 ? a : b;`) dangles on master
  and after T522; the same values returned without the ternary are refused (T522 review 8).
- Loop-carried closure copy whose last value is a global (`for (...) f = pick ? fl : fg;` then return
  through `f`) is refused: the static analysis cannot know which copy was last (by design, T522 review 7).
- Over-strict, not unsafe: a callee returning a field of a by-value struct parameter is not narrowed to
  that parameter, so `IN take2(N* q, BigH b) { return b.h; }` called as `take2(&loc, b)` and a method
  `m.holdB(b)` on a stack-local receiver are refused even when the field holds `&g` (T522 r12/review 10).

## Box 18 NBORROW 98b1f320e (2026-11-27)
FIXED: a `?:` / `??` of pointer locals returned as an interface now follows the non-ternary verdict (each arm judged, worst
wins; frame arms "cannot return local value ... as interface", owner arms "borrow of a local owner"); `T* get(T* p) { T x;
p = &x; return p; }` and its interface / one-path / alias / array twins refused "cannot return the address of a local through
'p'" (reaching-store walk, Statements.cpp ReachingPointerSlotStores; cap hit -> master's accept). Legs
err_iface_return_call_borrow.cb nbTern* / nbCoalesce* / nbParamRebind* / nbRaw*, accept set testInterfaceReturnCallBorrowAcceptSet.
Newly refused by parity: `p = o; gA = move o; return p;` through a parameter (local twin already refused; the owner-alias
rule does not see the later move).
Still open (master = fix): explicit cast `return a as IThing` and `IThing r = a; return r;` dangle; raw owner-borrow alias
`T* q = o; return q;` dangles (needs a ruling); the loop-carried closure, ruling-allowed loop refusal and over-strict
by-value struct field param entries above are unchanged. Corpus: scratch/repro_keep/nborrow/.

## Box 19 IFACECAST 9bf3a9c03 (2026-12-05)
FIXED: `return a as IThing` / `IThing r = a; return r;` over a frame object (local, array element, struct field, call-written
slot, `passp(&x)`, two-hop `**pa`, `h.p = &x`) refused with the frame-dangle text like `return a;`; param / global / heap /
`move new` returns stay accepted. Legs err_iface_return_call_borrow.cb (IFACECAST blocks), test_interface accept controls.
Left (low, = the plain `return a;` form on master; main-session decision 2026-12-05: accept for parity, fix both together):
RefuseInterfaceReturnPointerRoot judges a pointer slot by EVERY store, not the reaching ones, so
`Thing* a = &x; a = &gThing; return a as IThing;` and a loop storing `&x` then `&gThing` are refused (master accepted the `as`
and the `IThing r = a; ... r = a; return r;` loop form). Fix direction: make that slot check use ReachingPointerSlotStores, which
also un-refuses plain `return a;`. Raw owner-borrow alias `T* q = o; return q;` still needs a ruling. Corpus
scratch/repro_keep/ifacecast/.

## Box 19 IFACEREACH (landed 9e1e9910c, 2026-12-05)
FIXED: interface / box / raw T* returns are judged by the stores that reach the return on the complete CFG: a frame address
overwritten on every path before the return is accepted; a frame address reaching a return inside a loop via the back edge
(`while (k) { if (k) return a; a = &x; }`, `r = a` / `IThing t = a; r = t;` box copies, do-while, copy chains) is refused;
loop-free functions are unchanged in cost (re-timed 800 / 400-return files, within noise).
Open, PRE-EXISTING (MEDIUM hole, wrong code): a one-iteration loop with two writers, one frame and one global, whose order
depends on a per-iteration condition, returns the frame address (prints 2):
```cflat
// prints 2 (dead frame), should be refused
import "cruntime.cb";
interface IThing { int value(); };
class Thing : IThing { int n = 0; int value() { return n; } };
struct Holder { Thing** pp = nullptr; };
Thing gThing = default;
void clobber(int n) { int[64] junk = default; for (int i = 0; i < 64; i++) junk[i] = n + i; }
IThing f(int n) { Thing loc = default; loc.n = 2; IThing i = gThing as IThing; for (int j = 0; j < n; j++) { int m = j; if (m == 0) { i = &loc; } if (m != 0) { i = &gThing; } } return i; }
extern int main() { gThing.n = 5; IThing r = f(1); clobber(1000); printf("%d\n", r.value()); return 0; }
// same with: if (j == 1) { i = &gThing; } if (j == 0) { i = &loc; }
```
A single-writer `for (j < n) i = &loc;` is refused. The two-writer forms pass the loop leniency because one writer stores a
global. Fix direction: apply that leniency only when the non-frame writer post-dominates the frame writer within the iteration.
LOW (refused on both exes): correlated conditions on a `Thing*` local (`if (c == 99) a = &x; if (c != 99) return a;`) are not
modelled at return-emission time. Verdict + corpus: scratch/repro_keep/ifacereach/scratch/briefs/ifacereach_review_opus3.md.

## Box 19 IFACE1TRIP (stack126, 2026-12-05)
CLOSED: the one-trip two-writer loop hole above. An in-loop frame store is accepted only when a non-frame store post-dominates
it within the same iteration (a guard counts only when the overwrite's block post-dominates the guard's taken successor);
pre-loop frame stores keep the old loop-writer leniency. Guard facts memoized per store (N=300 guarded loops = base time).
Conservative by ruling-class (Rust NLL refuses alike, no trip-count reasoning): a constant `j < 2` loop overwriting on its last
trip (KC3/KC8), a guard variable written in an inner loop, an overwrite inside a `for (b2 < 1)` inner loop, and an overwrite
skipped by `continue` on the first trip are refused though safe (base accepted).
## Box 23 IFACETRIP (886a69584, 2026-12-22)
CLOSED: an early `return r;` inside a loop that is reachable on the FIRST trip from a pre-loop frame store is refused. The walk
(`InterfaceFrameWalk`, LLVMBackend_MoveDataflow.cpp) knows local integers, floats and null / non-null pointers, enum members and
const globals. It only adds refusals to the older rule.
Accepted cost (safe, refused): a first-trip guard that is a helper call, a mutable global or a struct field; code correct only by
counting trips (Rust NLL refuses alike).
Open, PRE-EXISTING, needs a ruling (each refusal also hits ordinary loops). All start with `Square loc; IShape r = loc as IShape;`
and return the dead frame box when the loop stores nothing:
- zero trips, return after the loop: `for (int i = 0; i < n; i++) { r = heap(); } return r;` with n = 0.
- break before the store: `while (true) { if (unknown()) break; r = heap(); } return r;`, also with the outer loop returning `r`.
- a ternary return inside the loop: `return n > 0 ? r : r;` (the plain `return r;` is refused).

RULED 2026-12-24 (Fable, delegated by the maintainer; PRECEDENT 2026-08-22 (maintainer) "keep and strengthen guards for ...
returning a pointer / alias to a frame-local owner", sibling shapes already refused; veto open): REFUSE all three. A frame-rooted
interface value stored before a loop may not be returned when some path reaches the return with no later non-frame store: the
loop running zero times, a `break` before the store, and a `?:` return inside the loop (judged arm by arm like the plain return).
No trip counting, as Rust. The IFACETRIP refusals already landed (E17, E18) stand. Refuses a running program: one that is correct
only because its loop always runs; the rewrite is to start `r` from the heap / global value or from `nullptr`. Worth it: the
pointer twin (a8) and the `if` twin (a5) are refused today, only the interface loop path is lenient, and it returns a dead frame.
Test consequence: a1, a2, a9 become err_ legs in Test/errors/err_iface_return_call_borrow.cb with the existing "cannot return
local value ... as interface" text; a4 and a7 stay accepted. Flipping Test legs not counted (no build in the ruling run): the fix
run lists them first. NOT decided: a store hidden behind a helper call or a mutable global guard (stays the accepted cost above).
```cflat
import "cruntime.cb";
interface IShape { int area(); };
class Square : IShape { int n = 4; int area() { return n; } };
Square gS = default;
IShape heap() { return gS as IShape; }
int unknown() { return 1; }
// each f starts: Square loc = default; IShape r = loc as IShape;       main: IShape r = f(0); printf("%d\n", r.area());
// a1  for (int i = 0; i < n; i++) { r = heap(); } return r;                                   rc 0, returns the frame box
// a2  while (true) { if (unknown() != 0) break; r = heap(); } return r;                       rc 0, returns the frame box
// a9  for (int i = 0; i < 3; i++) { if (i == n) return n > 0 ? r : r; r = heap(); } return heap();   rc 0, frame box
// a6  same with a plain `return r;`                                                           rc 1 (refused)
// a5  if (n > 0) { r = heap(); } return r;                                                    rc 1 (refused)
// a4  for (int i = 0; i < 3; i++) { r = heap(); if (i == n) return r; } return heap();        rc 0, safe
// a7  int i = 0; do { r = heap(); i++; } while (i < n); return r;                             rc 0, safe
// a8  Square* r = &loc; for (int i = 0; i < n; i++) { r = &gS; } return r;                    rc 1 "cannot return the address of a local through 'r'"
```
Measured 2026-12-24 on master 3d918ddb8 (Release, -o).

## Ruling 2026-12-16 (`T* q = o; return q;`)

RULED 2026-12-16 (Fable, delegated by the maintainer; PRECEDENT 2026-08-22 (maintainer) "keep and strengthen guards for ...
returning a pointer / alias to a frame-local owner"; veto open): REFUSE. A raw pointer whose REACHING store borrows a local owner
that is destroyed at scope exit (`unique T* o`, an owning struct local) may not be returned, as pointer or as interface, with
the "borrow of a local owner" text; the walk is the reaching-store one that already refuses `T x; T* q = &x; return q;`. The
2026-09-24 "laundering via a local stays accepted" line is about C++ reference results and does not cover an owner the compiler
itself frees. Rejected: accepting it as user responsibility (the release is the compiler's insert). Test consequence: one err_
leg in Test/errors/err_iface_return_call_borrow.cb; `return o;` and `return move o;` stay accepted. Turns a compiling program
into an error (one that returns freed memory today). NOT decided: `q` stored into a heap aggregate or a global before the return.

Measured 2026-12-16 on master f68c2f7cd (-o):
```cflat
extern int printf(const char* fmt, ...);
struct Th { int v = 3; ~Th() { v = -1; } };
Th* f1() { unique Th* o = new Th(); Th* q = o; return q; }     // accepted today; main prints 4 (freed memory), expected 3
Th* f2() { unique Th* o = new Th(); return o; }                // accepted, prints 3
Th* f3() { Th x; Th* q = &x; return q; }                       // rc 1 "cannot return the address of a local through 'q' ..."
extern int main() { Th* p = f1(); printf("%d\n", p->v); return 0; }
```

## After OWNRET (2026-12-16, review repros in scratch/repro_keep/ownret/rev/r1/p/ and p4/)

- p08b_giveup14 (step cap): the walk gives up and ACCEPTS when a function's path states pass 2048 + 4 per block; p08b itself is refused now (facts on values no later test reads are dropped), but about 11+ independent two-way tests on values a later test re-reads, before the return, still reach the cap.
- CLOSED by ZEROTRIP (ad79392dc) - p07_innerscope (owner freed before the return): `{ unique Th* o = new Th(); q = o; } return q;` is accepted; the inner scope's destructor frees o before the return and the walk only asks about owners live at the return.
- `o = nullptr;` / `o = new Th();` on a unique local after `q = o;`: accepted, but the store frees what q points to; the walk counts the store as ending the borrow.
- c01_rebound_false (c02 hole): `T x = f(a); if (zero == 1) { x = mk(3); } x.u = nr(9);` is accepted (a copy re-bound on some path counts as owning) and frees a.u.
- c02_nullstore (c02 hole): `T x = f(a); x.u = nullptr;` is accepted and frees a.u (no ruling for the null store yet).
- c03_ptr_to_copy (c02 hole): `T x = f(a); T* px = &x; px->u = nr(9);` is accepted; the store through a pointer to the alias copy is not seen.
- Shared budget starvation (review 2026-12-16, master accepts too): walks run in return order on one function budget, so an expensive
  walk for a safe return (o1 followed through 14 independent tests, ~16k states) spends it and a cheap unsafe `return q2` a few blocks
  from the entry is accepted. Repro scratch/repro_keep/ownret/rev/r1/p4/n12_starve.cb (control n12c_starvectl.cb, refused). Fix: a
  minimum share per origin, or let each walk finish the returns it reaches within a few steps.

## Box 23 ZEROTRIP (ad79392dc, 2026-12-24)
CLOSED: the zero-trip / break-before-store / ternary-in-loop interface returns (a1, a2, a9 above) and the return of a borrow of an
owner whose inner scope ended (`{ unique T* o = new T(); q = o; } return q;`, pointer, struct field, interface, `o as I`, get()).
Three legs of test_interface.cb start `r` from nullptr by the ruling. Of 950 generated programs that run clean on master, 946 stay accepted; the other 4 are the cost below.
Accepted cost (safe, refused; assumption, veto open): the owner's own destructor hands the object on and a borrow is returned; the
function-level twin was refused before. Workaround: hand the object on before the scope ends.
```cflat
struct Commit { unique N* c; ~Commit() { gP = move c; } };
N* f() { N* q = nullptr; { Commit r = default; r.c = new N(); q = r.c; } return q; }
```
Still accepted and dangling, as on master before (when unsure the walk accepts):
- any call that gets the owner's address after the borrow, also a read-only one: `{ H h; h.p = new K(); q = h.p; h.size(); } return q;`
- `q = o; o = new N();` in the block; `return c ? q : &g;` after the owner ended; an element of an inner list that has ended.
- `continue` before the store; a zero-trip inner loop inside a constant outer loop, returned after both.
