# Raw-local owner-bit leftovers (T207 review round 1, note 3)

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): the compiler refuses a raw pointer that is sometimes borrowed and sometimes owned; use separate variables.

## Fixed by NRAWOWN (2c0221a2b, 2026-11-24)
Item 2 (T207 r2): a local re-owned by `new` inside a braced block and consumed there owns for the rest of that block;
the borrow state is restored at every block exit and case label (18 shapes, legs Test/test_move.cb testNrawownInBlockSink).
Still refused: consume after the block, unbraced `if`, reborrow before the sink, store inside `?:`, a case label after
the store, a sink in a nested loop. Item 3 (loop `if (i == 0) owner = raw;`) still refused - not cheap. Item 1 stays.
FIXED box 19 NRAWSW (98b1f320e): a switch-body local whose declaration is jumped over is default-seeded (zero storage,
owner / drop flags clear) before dispatch; the skipped initializer still does not run. Master-equal and not in scope: a
nested `case` inside a compound under an outer case is not a dispatch entry; identifier labels parse but `goto` does not.

Bucket: p3. Found by the Opus review of T207 (scratch/briefs/t207_review1.md, branch
fix/t207-rawlaunder). All shapes behave the same on master and after T207; none is a regression.

- `raw = c ? p : nullptr; owner = raw;`, `raw = h.p` (h a local holding &s), and view->raw->owner
  are accepted on both; runtime-safe (no abort, dtor counts right) but not refused at compile time.
- (T207 r2 review) a local that starts owned, is borrowed, re-owned by `new` inside an inner block and consumed in that
  same block (`return raw;` / `owner = raw;` in the block) is refused (master compiled it, count 2). Matches the existing
  refusal for the same shape starting from nullptr; to accept, let the cross-block branch near
  MainListener_Expressions.cpp ~7524 treat the binding as owned for the rest of the current block.
## Left after T474 (conservative refusals; master aborted both at run time, 134)
- `for (..) { if (i == 0) owner = raw; raw = p; }` - the sink runs only on the first iteration; refused at the sink because
  the back-edge state (raw borrowed) reaches it on paper. Needs path sensitivity on the loop counter; accept only if cheap.
  The move form `if (i == 0) owner = move raw; raw = p;` (a17_cond) stays refused by the same rule.
