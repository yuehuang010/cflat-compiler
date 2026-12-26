# Paren-aggregate init moves a prvalue class argument into a member (clang elides it)

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): only extra moves are left; values are right and constructions and destructions balance.

Found 2026-10-15 by T252. `struct Cnt { int v; Cnt(int); Cnt(const Cnt&); Cnt(Cnt&&); }; struct CM { Cnt c; int k = 9; };`
`CM l = CM(Cnt(5), 3);` (and `new CM(Cnt(5), 3)`) counts made=1 copies=0 moves=0 under clang++ -std=c++20 but made=1
moves=1 in CFlat. CFlat materializes `Cnt(5)` as a temporary and passes it to the constructor wrapper as an xvalue,
so the member is move-constructed. Same on master for the local form. Lvalue members (copy count) match clang.
Fix direction: a prvalue class argument to an aggregate or constructor wrapper must be constructed in the callee's
parameter or member slot (guaranteed elision), not materialized and moved. Needs a design pass over wrapper argument
passing; not a one-site change.


Root cause (fix box 2026-11-08, Luna + Haiku rounds, no code landed): RequestCxxVariadicConstructor
(LLVMBackend_CxxRequestTypes.cpp) emits `::new (p0) CM(static_cast<Cnt&&>(p1), ...)`, and `Cnt(5)` is built by its
own wrapper call first, so the member is always move-constructed. The only C++-valid elision is a wrapper that
spells the member's constructor arguments (`::new (p0) CM(Cnt(p1), p2)`, zero moves per the clang oracle), which
needs deferred argument evaluation at every caller (declaration, `new`, brace, nested, expression, ternary phi).
Repro: `scratch/repro_keep/parenagg/min.cb` (5 with clang, 6 in CFlat).

Brace shapes (CONSTJOIN review, 2026-11-19; r/sig, sig = ctor e5 + copy e4 + move e3 + asg e1-e2 + dtor; values = clang):
`Holder{ mkc(5) }` (const T mkc()) 110006 vs clang 100005 (+1 copy); `CHHolder{ CHolder(mkc(5)) }` 102007 vs
101006 (+1 move); `Holder{ c ? mk(5) : ref(x) }` 11006 vs 10005 (+1 move). Same gap: `CHHolder{ CHolder(move k) }`
(k const) 12007 vs 11006 since CONSTJOIN r2 (copies k, then +1 move).

COPYCOUNT (2c561d55b, 2026-11-24): the sole brace element from a call (`Holder h{ mk(5) }`, `= { mk(5) }`,
`{ mkc(5) }`) now builds in place = clang (legs 13656-13657). Still open: paren `CM(mk(5))` 153/1012 vs clang 53/1001
(deferred argument evaluation at every caller - changes evaluation order); `CHHolder{ CHolder(mk(5)) }` 25/1023 vs
15/1012 (nested call capture in an aggregate prvalue); ternary elements `Holder{ t ? mk(5) : ref(x) }` 15/1013 vs 5/1002
(ResolveCxxDeferredCallArm takes only zero-argument CFlat callees); sole-element `Fac.make`, a member with a converting
ctor and a mixed-return overload set keep one extra move (COPYCOUNT review).

Box 18 AGGELIDE 98b1f320e (2026-11-28): `Holder{ mkc(5) }` was already at parity (COPYCOUNT leg 13657); the const call into a
by-value ctor param `CHHolder{ CHolder(mkc(5)) }` / `CHolder h{ mkc(5) }` 101002 = clang, and the nested capture
`CHHolder{ CHolder(mk(5)) }` 15/1012 = clang - CLOSED. A sole brace element takes the brace path for non-aggregate classes
too. Still open: paren `CM(mk(5))`, ternary elements, the extra-move sole elements (`Fac.make`, converting-ctor member,
mixed-return overload set).

Box 19 TERNELIDE 2db4babd0 + MIXRES3 2db4babd0 (2026-11-30): ternary brace elements (`Holder{ t ? mk(5) : ref(x) }`) and the
sole factory / converting-ctor-member elements build in the member = clang (CLOSED); a C++ ctor from a converted call or a mixed
`?:` builds its parameter in place in declarations, `new` and expression position (return, argument, assignment, `.v`). Still
open: paren `CM(mk(5))` for a non-converting class (eval order); a ctor arm taking a CFlat temp; eval-order-held cells; two
temp-arm ternaries in one brace; HolG2 (trivially copyable converting member); multi-arg / default-arg forms `W3(mkA(3), 2)`,
`WD(mkBV(9), 1)` keep one extra move (master-equal); member-call sole arg `W10(h.mk(9))`, same-class ternary
`W10(k ? mkBV(9) : mkBV(4))`, template ctor paren `WTT(mkA(3))` extra move; `W3 w{mkA(side(1)), side(2)}` eval order; a ternary
with an lvalue arm refused; parameter dtor runs inside the ctor wrapper before the expression temp (`WN(mkA(3)).v` trace 16740
vs clang 16074, counts equal, [expr.call]p7 implementation-defined); `takeWN(WN(mkA(3)))` one extra WN dtor (master-equal).
Corpus scratch/repro_keep/mixres3/scratch/ (rev_mixres3_opus_probe.sh), scratch/repro_keep/ternelide/scratch/.

Box 19 ELIDE2 5667ab77e (2026-12-03, Opus CLEAN): the member-call sole argument `W10(h.mk(9))` (20009/57; by-value / const / inherited
receiver, same-result overloaded mk) and the template ctor paren `WTT(mkA(3))` (5003/14; non-viable template ctor `WTC(T*)` 103/1674,
forwarding / variadic / default-arg template ctors) build in place = clang - CLOSED. Still open (one extra move, master-equal): the
multi-arg / default-arg forms `W3(mkA(3), 2)`, `WD(mkBV(9), 1)` (literal arguments carry no recorded type for the wrapper; ELIDE2 stop
rule), the brace form `W10{h.mk(9)}`, a pointer receiver `hp->mk`, a static member through an instance, a ternary whose arms are both
member calls, an mk overloaded with different result classes; the overloaded free factory `mko`. Probe scratch/repro_keep/elide2/ after
landing (scratch/review/elide2/probe.sh).

AGSMOVE (stack84 5721567a2, 2026-12-04): the ctor-prvalue paren cell is CLOSED - `CM(Cnt(5), 3)`, `new CM(Cnt(5), 3)`,
`Ags(Tr(3), 2)` (local, `new`, typed decl, nested, default member init, return, by-value args, ternary arms) build the member
in place = clang, when every argument is a literal / name / construction over those. Still open: call-result arguments
(`CM(mk(5))`, `W3(mkA(3), 2)`), side-effect arguments `Ags(Tr(f()), g())`, cast arguments `(int)2.0`, and an eager
construction after a deferred one (refused back to master's +1 move to keep clang's ctor order).
