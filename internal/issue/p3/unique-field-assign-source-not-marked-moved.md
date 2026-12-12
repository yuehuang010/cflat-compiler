# Unique-field consume: residue after MOVESINK

Filed 2026-10-15 from T227; rewritten 2026-11-19 after MOVESINK. P = struct with a destructor, S holds
`unique P* p`, `mvP(move P* p)` is a move sink.

Landed: T230 tracks paths rooted in a struct value local; MOVESINK tracks every other root - pointer
(`ps->p`, `o->inner.p`), parameter, `this->p` and bare `p` in a method (key "this.p"), static local,
global, constant-index element (`a[0].p`) - for `t.p = X` and `t.p = move X`: a later dereference is
refused "dereference of moved variable". Such an indirect path's mark is cleared by any later call
(except intrinsics / read-only callees) and any store of a non-null pointer or aggregate, unless the
store targets a local slot whose address was not captured before it and that is not the path's root
(nulldf::InterleaveIndirectClobbers). The SetNull lands at the end of the consuming statement, so its
own drop calls do not clear it (a later postfix call in the same statement, and a for-clause or loop /
if condition end, flush or drop it first); a store destination that may alias the source drops it
(NoteIndirectConsumeDestination). Legs: Test/errors/err_unique_field_consume_read.cb (MOVESINK block),
Test/test_move.cb `ms_*`. The 2026-10-15 `??` ruling leg conversion was already done
(coalesceJoinRightArmThenRead).

Open (measured on the MOVESINK exe, all PRE-EXISTING on master):
1. FIXED 2026-11-23 (NUFIELD 5673af676): move-sink field marks on a reachable root clear on a covering
   write (alias, root, reinit(ps)/reinit(&s), ps->reset(), rebind, a[i].p, param, this, static); two
   provably different identified objects never clobber each other. Legs test_move.cb ms_sk_*.
2. CLOSED (already fixed by NBORROW 57a203b37; verified 2026-12-07 by box 19 UQGLOB, legs err_unique_field_consume_read.cb
   nbGlobal*/static). Was: Implicit `t.p = g.p` / `t.p = s.p` from a global or static local is not refused with the q11
   "out of storage that outlives this function" diagnostic the sink form gets (`mvP(g.p)`); only a
   later deref is refused now.
3. Known conservative misses (no diagnostic; nulldf's may-re-initialize rule, kept by design per the
   NUFIELD review 2026-11-23): a call between consume and use, including the scope-end destructor of a
   destination declared inside the branch / loop body; a consume whose destination may alias the source;
   a dynamic-index element source. Since NUFIELD the same rule also covers field kills, so these crash at
   run time instead of being refused (master refused them via movedf): a call handed a pointer that may
   reach the root (`reinitQ(ps)` writing only a sibling field; same-statement `peekI(ps)`; `reinitQ(&s)`
   on a struct value local); a self rebind (`ps = q`, `ps = &s`); a dynamic index i != 0; a two-level
   load (`S** h = &p2; (*h)->p = ...`); `q`'s address escaping to a call (`setPtr(&q, &s2)`) before a
   `q->p` write. Repros: scratch/repro_keep/nufield/ (g1 j2 G1 R1 R2 R7 R8 X01 Y04b Y04c). Narrowing the
   call rule loses 14 of the 28 fixed item-1 cells - needs interprocedural effect analysis.
4. LIKELY CLOSED: NBORROW 57a203b37's subject says "operator calls re-initialize like postfix calls"; verify before any run.
   Was: A same-statement re-init through an overloaded OPERATOR call (not a postfix call) after the
   consume is not counted: only postfix call expressions drop the pending mark (possible false
   refusal; OBSERVED 2026-11-23 by NUFIELD: a re-init through an overloaded `+` result after the consume is
   refused on master and NUFIELD alike. Fix needs a seq mark at the ~20 TryBinaryOperatorOverload sites plus
   the unary and compound ones, not the single postfix site).
5. FIXED 2026-11-23 (NUFIELD 5673af676): a loop-condition consume (do-while / while / for) is live in the next
   body iteration; err_unique_field_consume_read.cb arms.

## Box 18 NBORROW 57a203b37 (2026-11-27)
Item 2 FIXED: implicit `t.p = g.p` / `t.p = s.p` (and brace field init) from a global or static-local root get the q11
"out of storage that outlives this function" refusal (RejectImplicitUniqueFieldConsumeOfGlobalRoot); `move g.p` stays
accepted; global-to-global / static-to-static stay legal (test_move uim_global). A static-local POINTER root `sp->p` is refused
too (sink-form parity); text fixed by DIAGLEAK 57a203b37 ("through static pointer 'sp'" / "reached through a pointer out of
static storage"). Still the old "outlives this function" text: the SINK form `mvP(sp->p)` (argument check never sees the
pointer flag; repro scratch/repro_keep/diagleak/rev_diagleak/c/n_sink.cb).
Item 4 FIXED: overloaded operator calls (binary, unary, compound, shift, direct C++ assign) drop the pending mark like a postfix
call (OperatorCallReinitScope -> DropIndirectNullSetsBefore). Consequence, same as the postfix rule in item 3: an operator handed
`ps` that writes nothing (`noop_op_sink`, `noop_op_setnull`) was refused on master and now crashes at run time - add to the
item 3 list of known conservative misses. Tripwires in err_unique_field_consume_read.cb.
Item 3 unchanged (interprocedural effect analysis).
