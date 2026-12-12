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

## Box 18 NBORROW 57a203b37 (2026-11-27)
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

## Box 19 IFACEREACH (landed 8101973c9, 2026-12-05)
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
Open, PRE-EXISTING: an early `return r;` on trip 0 with a PRE-LOOP frame store returns the dead frame (prints 9 then rc 134 on
base and fix; the pre-loop leniency covers it). Refusing it while keeping safe pre-loop shapes needs induction-variable reasoning:
```cflat
import "cruntime.cb";
interface IShape { int area(); };
class Square : IShape { int s = 0; int area() { return s * s; } };
move IShape dfl()
{
    Square loc; loc.s = 3;
    IShape r = loc as IShape;
    for (int i = 0; i < 2; i++)
    {
        if (i == 0) { return r; }
        Square* h = new Square(); h.s = 9;
        r = h as IShape;
    }
    return r;
}
extern int main() { IShape v = dfl(); printf("%d\n", v.area()); delete v; return 0; }
```
