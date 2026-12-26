# Ternary move-join leftovers (lowered-struct, [cpp] struct and C++ class shapes)

Re-measured 2026-11-19 (TERNLEFT) against clang++ -std=c++20. Types: `cppbv.CntA` / `cppbv.TernaryCnt`
(Test/library/cpp_t231_byvalue.hpp, counted ctors/copies/moves/dtors), `struct H { cppbv.CntA c = cppbv.CntA(0); }`
(a lowered CFlat struct), `[cpp] struct LU { int x = 0; cppbv.CntA item; LU(int v) { x = v; } ~LU() { lu_d++; } }`.
Closed by TERNLEFT (legs 99600-99625, 8306-8313): lowered `z = k ? move a : move b` (was +1 move/dtor, the
flat_host shape), by-value parameters moved by a `?:` arm (were never destroyed), discarded mixed joins of a
lowered host or an imported class (no temp; `h1` kept 21 instead of clang's -1), lowered [cpp] `auto r = k ? LU(4) :
LU(5)` (+1 move/dtor) and `return k ? LU(4) : LU(5)` (refused). `b4_r_c1_rev` (`C h(bool k) { const C a; C b;
C c = k ? move b : move a; return c; }`, `z = h(k)`) now matches clang (z=22, 1 copy, 0 moves, 1 move-assign).

## Open
Re-measured 2026-11-19 (TERNREST, probes scratch/ternrest_tmp/ in the ternrest worktree). Closed by TERNREST
(legs 99653-99704): nested discarded joins of an imported class (`k ? move h1 : (k ? h2 : move h3);`, any depth),
nested all-move lowered assignments and discards (`z = k ? move h1 : (k ? move h2 : move h3)`, no inner temp),
discarded unmoved place arms that are no named variable (`*pc`, `p->f`, `a[i]`, implicit-this field; lowered and
imported), [cpp] struct `auto r = k ? move a : LU(5)` (was refused) and the discarded `k ? move a : LU(5);` (was a
byte move). Oracle for the [cpp] struct cells: the class as CFlat declares it to clang (deleted copy, member-wise
move ctor, user dtor; [cpp] struct ruling: no implicit copy), not a plain C++ struct with an implicit copy.
- Argument order (counts only, no leak): `int Take2(HT a, HT b)`, `struct HT { cppbv.CntA c; cppbv.TCopy t; }`,
  `h2.t.v = -2000` (its copy throws), `Take2(h2, k ? MkHT() : move h1)` under a C++ catch. CFlat evaluates the join
  (k=1: builds `MkHT()`, CntA c=3 d=4; k=0: moves `h1`, mv=1) before copying `h2`; clang copies `h2` first, throws,
  never evaluates arg 2 (c=2 d=3, mv=0). Root cause: by-value argument materialization runs after later arguments.
- Source reads after a join stay as master: imported classes allow `a.v` after `z = k ? move a : b` (frozen T263/T288
  legs read it, clang allows it); a lowered host refuses it like a direct move.
- Const by-value parameter (`void f(const rv.C a)`): CFlat keeps no const on by-value params, so `z = k ? move a :
  move b` moves `a`; clang copies. Needs const carried on parameter signatures.
- `_ = move w.lu` on a [cpp] struct FIELD (as for a [cpp] local) destroys in place, no move ctor (item.v 0); clang moves
  into a temp. movedCxxPlace excludes IsCppStructName on purpose (CFlat release design). Same on master.
## Out of scope here (unchanged, not re-measured)
- By-value first-argument unwind leak (`take2T` with the FIRST argument's copy throwing), master the same.
- `rq.cref(k ? mkC(1) : mkC(2))` one extra move+destroy vs clang; the direct `rq.cref(mkC(1))` has the same
  mismatch (CFlat-return materialization, not ternary-only).

## TERNLEFT5 (2026-11-22)
Tuple-element class joins remain open. Exact repro from `scratch/briefs/rev_tupown3_cpp_tuple_join_copies.cb`:

```cflat
cppbv.TernaryCnt h1 = cppbv.TernaryCnt(21);
cppbv.TernaryCnt h2 = cppbv.TernaryCnt(22);
cppbv.TernaryCnt h3 = cppbv.TernaryCnt(23);
const cppbv.TernaryCnt* pc = &h2;
cppbv.TernaryCnt x = cppbv.TernaryCnt(24);
cppbv.TernaryCnt* px = &x;
(cppbv.TernaryCnt, int) t = (k ? move h1 : (k ? *pc : move h3), 4);
(cppbv.TernaryCnt, int) u = (k ? *px : cppbv.TernaryCnt(9), 4);
auto ta = (k ? move h1 : (k ? *pc : move h3), 4);
auto ua = (k ? *px : cppbv.TernaryCnt(9), 4);
```

Against declarations initialized directly from the same joins, the first tuple copies `h1` at `k=1`
(`0/1/0/5`, h1 stays 21) where clang/declaration move it (`0/0/1/5`, h1 becomes -1). The second tuple
adds one copy and destructor at each selector: k=0 tuple `1/1/0/6` vs declaration `1/0/0/5`; k=1
tuple `0/2/0/6` vs declaration `0/1/0/5`. A prototype construction into the parsed typed field removed
one temporary destructor but still copied that field when the tuple literal initialized its declared
storage. Fixing the full path requires threading the final tuple destination through declaration
initialization. The inferred `auto` forms above also need an element destination before tuple type
inference and remain open with this design work.

## Return of a pointer / conversion-operator class join (ruled 2026-11-23: stays refused)
RULED 2026-11-23 (main session, PRECEDENT 2026-09-24 &ref() gate "refuse when the receiver or any pointer / reference
argument is frame-rooted; over-refusal accepted, escape is `alias`"; maintainer may veto): `return k ? px : PC(y);`
STAYS REFUSED - a conversion-operator result on a frame-owned receiver is a borrow of that receiver, the same as
`HG(4).get()`. Rejected: exempting conversion operators (TERNLEFT5 r2, a real dangling return for `HT`). No leg
flips; the user writes `return k ? px : y;` or converts before the join. This section is a record, not open work.

With `struct T { int v; }; struct PC { T* p; PC(T* q) : p(q) {} operator T*() const { return p; } };`,
`T* f(bool k, T* px, T* y) { return k ? px : PC(y); }` is refused ("cannot return the address of a '?:' arm" /
points into this function's own frame); clang accepts (PC returns the parameter). It cannot be told apart from
`struct HT { T t; operator T*() { return &t; } }; return k ? y : HT(4);`, which really returns a pointer into a dead
temporary (and `return k ? y : h;` into a local), the same way `h.get()` / `HG(4).get()` member calls are refused
(IsFrameOwnedBorrowingMemberCall, MainListener_Statements.cpp). TERNLEFT5 r2 tried exempting every conversion
operator there and was backed out as a safety hole. Accepting the PC form needs a ruling on borrowed results of
conversion operators on frame-owned receivers.

## Box 18 TERNARY 98b1f320e (2026-11-27)
FIXED: TernaryCnt call-argument joins ts1/ts3/ts4/ts7 (were refused) and ts2/cr3 (wrong counts) - legs 93133-93140;
TERNLEFT5 typed tuple elements (15 of 17 forms copied / extra dtor) now build in place - legs 93141-93163;
parenthesized call-base arms `(mk()).a` - legs 93175-93179; const by-value parameter pinned 93171-93174.
Still open (measured, master = fix): `auto` tuple forms copy (needs an element destination before inference - design);
`_ = move w.lu` on a [cpp] field (CFlat release design, needs a ruling); mv12 (`T&&` param) and cr1 refused;
a `?:` as the parenthesized base `((j ? mkH(3) : mkH(4))).a` refused. Take2 argument order is not join-specific (plain
by-value calls order the same). Corpus: scratch/repro_keep/ternary/ (tern_matrix.md, briefs/ternary_report.md, rev_ternary/).

## Box 18 TERNARY2 98b1f320e (2026-11-28)

FIXED: mv12 `rrefTc(k ? move h1 : mkTc(5))` into a `T&&` param binds the join temp like `const T&` (+ r6-r19 neighbours);
a parenthesized `?:` call base `((j ? mkH(3) : mkH(4))).a` is accepted when every leaf call is proven to return a class by
value (CallLeafJoinIsPrvalue) - reference-returning leaves (q13, q3) keep master's refusal (guard
Test/errors/err_cpp_ternary_ref_leaf_paren_base.cb); z8 `move ((j ? refH() : refH2())).a` into `T&&` = clang; the Take2
argument order for DIRECT native callees (a by-value lvalue argument with an observable copy is copied before later
arguments run) - legs 93180-93194. Still open: interface and function-pointer callees copy late (53 vs clang 23, separate
argument loops ~12083 / ~11195); q13 / q3 / q7 refused (need the leaf's return category feeding the join, clang moves);
declaration forms `T z = mk().t` / `auto z = mk().t` copy (p4, p12-p14, v4, q12, p24-p26); overload sets and last-use moves
keep the late copy; the second by-value copy throwing leaks the first (a5, out of scope above); lowered `k ? move h1 : h3`
argument refused (a7). Corpus scratch/repro_keep/ternary2/.

## Box 18 TERNARY3 98b1f320e (2026-11-28)

FIXED: interface and function-value callees copy a by-value argument with an observable copy before later arguments
run (shared helpers with the TERNARY2 direct-callee rule; receiver side effect, then copy, then later argument = clang;
throwing copies destroy what clang does) - legs 93195-93202; q13 / q3 / q7: a parenthesized `?:` call base with
reference / place leaves - leaf value categories decide whether the join is a prvalue, a member through an all-owned-temp
join moves, a reference to a live object is never moved from or destroyed; declaration (qk), `auto` and return forms move
like clang - legs 93203-93212. The TERNARY2 stopgap guard Test/errors/err_cpp_ternary_ref_leaf_paren_base.cb is deleted
(main-session decision: superseded by legs 93203 / 93204, the exact guard expression with clang's counts). Still open
(master-equal): a later argument throwing before the member moves into the parameter (114/1014 vs clang 103/1003);
`rv3.C z = ((j ? mkH(4) : refH())).a;` with no outer `?:` copies; an xvalue leaf `((j ? mkHH(6).h : refH())).a` copies and
`(j ? mkHH(6).h : mkH(4))` is refused; refused where clang accepts: a `T&&` leaf, the assignment form `z = k ? ((...)).a :
C(2)`, a native CFlat struct place leaf; function value `f3(rv3.C(9), h2, Mut(&h2))` one extra move (1115 vs 1104); CFlat
struct ctor `WC(h2, Mut(&h2))` and generic callee `TakeG<T>(HT a, T x)` copy late (53), `new WC(h2, ...)` refused; the
earlier declaration forms, overload sets / last-use moves, a5, a7. Corpus scratch/repro_keep/ternary3/.

## Box 19 TERNARY4 98b1f320e (2026-11-28)

FIXED: CFlat struct constructors (direct and `new`) and generic callees copy a lowered-holder lvalue argument before later
arguments run; `T&&` and `mk().h` xvalue leaves of a `?:` join move; a member of an owned temporary initializes or assigns
a C++ class by move. Legs 93213-93237, refusals in Test/errors/err_cpp_ternary_mixed_ownership.cb.
Still open (types and helpers in Test/library/cpp_t231_byvalue.hpp; counts against clang++ -std=c++20):
- Refused again, as before the run: `new WC(move h2, Side())` (an explicit `move` into `new` with a later call; needs an
  early-move argument slot for a CFlat constructor parameter). The direct-call twins of that shape copy or move late.
- A native CFlat struct place leaf is refused ("'?:' arms handle ownership differently"); needs a ruling.
- Both leaves `T&&` with no outer `?:` stay refused; joins with a `const T&&` leaf, or only `T&&` leaves, under a member
  chain (`.h.a`) keep the pre-run copy or refusal.
- `TakeTT<T>(T a, ...)` copies the first argument late.
- One extra move on `((j ? rrefH() : mkH(4))).a`-style assignment (r9); `rrefH().a` copies where clang copies or moves
  differently (r11 / r12); a discarded join (xm7) differs from clang.
- A throwing second by-value copy leaks the first (a5); field defaults and static locals initialized from `mk().a` copy.
Corpus: scratch/repro_keep/ternary4/.
TUPJOIN 5d2843616 passes lowered holder prvalue arguments through a function pointer, Lambda and closure like the
direct call. Left, pre-existing: a temp leaks when a later argument's copy throws; a member of a call result is copied
instead of moved; `move Mk()` through a function value is refused. Corpus scratch/repro_keep/tupjoin/.
PRVMEMBER 5d2843616 moves a member of a CFlat-holder prvalue into a by-value call argument (xvalue, like clang); PRVDECL
5d2843616 does the same for declaration init, return, assignment and brace elements (per-case clang table TupJPrvIs).
Left, pre-existing: a throwing later copy loses destructors on unwind; event order with a later prvalue argument; a
ternary arm copies; PRVARR 5d2843616 moves an array element of a prvalue member (`HT x = MkA(9).a[1];`,
`return MkA(9).a[1];`, C++ holder, `?:` of two holders) and destroys it once, like clang; default member init `HT h = Mk(9).h;`
differs from clang; `MO x = w.m;` copies a `[unique]` field out of a named lvalue. Corpus scratch/repro_keep/prvmember/,
scratch/repro_keep/prvdecl/.

## Box 19 TERNRES re-measure (2026-12-06, stack181)
The queue-row residue (argument order, const leaf in nested join, [cpp] mixed return, no-move discard of place + prvalue, const
by-value params) all match clang and master now - no code change. Still open: auto tuple joins (`ta` k1 h1 / `ua` copy counts differ
from clang; needs the tuple-element-destination-before-inference design) and `_ = move w.lu` on a [cpp] field (cflat v0 0/0/0/2,
clang v-1 0/0/1/2) - proposed rule for a ruling: materialize and destroy the moved temporary, leaving the field moved-from, as for a
local. Table: scratch/repro_keep/ternres/scratch/briefs/ternres_report.md.

## Rulings 2026-12-16 (Fable, delegated by the maintainer; the three items still marked "needs a ruling")

1. Conversion-operator join `return k ? px : PC(y);`: already RULED 2026-11-23 (stays refused); nothing added, the veto is open.

2. `_ = move w.lu` on a `[cpp]` struct field. RULED 2026-12-24, see "Rulings 2026-12-24" below. Was PROPOSED 2026-12-16 (Fable, PRECEDENT 2026-09-27 rule A (maintainer) "a struct with
C++ fields is lowered like C++: member-wise specials"): move-construct a temporary through the member-wise move constructor,
destroy it at once, leave the field in the C++ moved-from state and destroy it once with its owner - clang's `v=-1, 0/0/1/2`.
Left as a question because it narrows the 2026-10-31 maintainer ruling "value-type destructors ALWAYS run on the zero-filled
source", which is what master does here (`v0, 0/0/0/2; lu=2`): the `[cpp]` struct's own destructor and its C++ member's destructor
both run a second time on zeroed bytes. Question: "`_ = move w.lu;` where `lu` is a `[cpp] struct` holding a C++ class: today
CFlat destroys the field now, zero-fills it, and runs both destructors again on the zeroed object at scope end (C++ member
destructor on an object that was never re-constructed). clang's twin `{ auto t = std::move(w.lu); }` moves out, destroys the
temporary, and destroys the moved-from field once. Rust has no twin (a moved field is not dropped). (A) `[cpp]` structs follow
clang: 1 move, 2 destructors, field reads as moved-from (Recommended). (B) Keep the zero-fill rule for every CFlat-declared
struct. Not in question: native structs (2026-10-31 stands), and a plain C++ class field, which already follows clang."
Measured 2026-12-16 on master f68c2f7cd for a C++ class field of a NATIVE struct (`struct W { h9.C lu = h9.C(0); }`, counting
class h9::C): `_ = move w.lu;` gives ctor/copy/move/dtor 0/0/1/1 at the statement and 0/0/0/1 at scope end = clang.

3. A native CFlat struct place leaf under a member access, `cft((j ? MkN(4) : nl).a)`. DROPPED 2026-12-24 (stays refused), see
"Rulings 2026-12-24" below. Was PROPOSED 2026-12-16 (Fable, PRECEDENT
2026-09-21 #1 (maintainer) "a ternary collapses to the selected arm", extended from two lvalues to a prvalue + a place): ACCEPT,
each arm meaning what it means written alone - the prvalue arm's member is moved out and the temporary destroyed, the place arm's
member is read in place; no whole-struct temporary copy of the place arm. Left as a question because the refusal is the
2026-09-03 maintainer ruling "a mixed owning / borrow `?:` join is a compile error". Question: "`struct N { CppClass a; }`,
`N nl;`, `take((j ? MkN(4) : nl).a)` with `take(CppClass)`: today refused ('?:' arms handle ownership differently). clang
copies `nl` into a temporary N and moves `.a` out of it. (A) Accept with selected-arm meaning: `MkN(4).a` or `nl.a` as if
written alone (Recommended; one copy fewer than clang on the place arm). (B) Accept with clang's counts (whole-N temporary).
(C) Keep refusing; the user writes an `if`. Specific to a member read of a join of one temporary and one named struct;
pointer joins (unique vs raw) stay refused either way."
Measured 2026-12-16 on master f68c2f7cd, counting class C (ctor/copy/move/dtor), `struct N { h9.C a = h9.C(0); }`:
join `cft((j ? MkN(4) : nl).a)` rc 1 "the '?:' arms handle ownership differently: 'MkN(4)' owns its value, and 'nl' only uses an
existing value ..."; alone `cft(MkN(4).a)` r=4 2/0/1/3; alone `cft(nl.a)` r=90 1/1/0/2. clang++ -std=c++20: join j=true r=4
2/0/1/3, join j=false r=90 1/1/1/3, alone forms 2/0/1/3 and 1/1/0/2.

## Rulings 2026-12-24 (items 2 and 3)

Item 2. RULED 2026-12-24 (Fable, delegated by the maintainer; COMPILER SAFETY, under 2026-09-27 rule A (maintainer); veto open): option A - `_ = move w.lu` on a `[cpp]`
struct field or local moves through the member-wise move constructor into a temporary, destroys the temporary, and leaves the
source in the C++ moved-from state to be destroyed once with its owner: clang's `v=-1, 0/0/1/2`. Master destroys the object in
place, zero-fills it and runs the C++ member's destructor AGAIN on zero bytes it never constructed, which is not a valid state for
every C++ class. The 2026-10-31 ruling is kept, not narrowed: the source's destructor still always runs; only bitwise move +
zero-fill is not used where a C++ member needs its move constructor (rule A). Changes a running program: counts only (one move
more, `item.v` -1 instead of 0). Native structs unchanged. Test consequence: one value leg in test_cpp_interop.cb. Ready to build.

Item 3. RULED 2026-12-24 (Fable, delegated by the maintainer; PRECEDENT 2026-09-03 (maintainer) "a mixed owning / borrow ?: join is a compile error"; veto open): STAYS
REFUSED; the 2026-12-16 proposal to accept it is dropped. Measured on master d6465c93a: the plain declaration `N x = j ? MkN(4) :
nl;` is refused with the same text, so the member form is no special case, and 2026-09-21 #1 covers two lvalues only. The
accepted spelling exists and has clang's counts: `int s = j ? cft(MkN(4).a) : cft(nl.a);` rc 0, j=true r=4 2/0/1/3. No program
changes, no leg moves. NOT decided: mixed value joins of copyable structs in general (would need the maintainer to narrow 2026-09-03).

## Cast join through a parenthesised deref (after TERNCAST, box 22)
`M* pc = &c; (*pc).w = (W)(j == 1 ? a.w : b.w);` (W { D d }, D with copy()) still double-frees, master too. `pc.w = (W)(...)` and
`c.w = (W)(...)` are fixed: the TERNCAST cast check finds the destination by its leading variable name, and `(*pc)` has none.
Probe: scratch/repro_keep/terncast/rev/tc/ (p.sh prelude).

## Box 23 RULCXX note on item 2 (2026-12-24)
Item 2 (`_ = move w.lu` moves out of a [cpp] field) is still OPEN. A first version was taken out: ParseMoveExpression zeroes the source
BEFORE the discard moves out of it (MainListener_NewDeleteMove.cpp), so the old contents were never destroyed (shared_ptr member:
use_count 2 2, wanted 1 1; a unique field leaked). Right order: move-construct the temporary from the live source, then destroy it;
the slotMove path stores the value back first. Same for `_ = move *p` and `_ = move a[i]`. A leg must check the contents, not only counts.
