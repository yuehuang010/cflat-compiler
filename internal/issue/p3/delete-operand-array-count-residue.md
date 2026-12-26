# Delete operand array count: residue after DELELEM

Residue of p2 delete-of-pointer-array-element-uses-array-count (landed box 22 DELELEM, 2026-12-16). Both PRE-EXISTING on master (item 2, the `delete k ? a : b` / `delete p ?? q` use-after-free, fixed by DELRES box 22).
Prelude: `import "cruntime.cb"; int g = 0; struct M { int v = 0; ~M() { g++; v = 7; } };`

1. FIXED for locals (box 22 DELPP) and across calls (box 23 DELPPABI): a depth > 1 pointer has an own count and a pointee count;
   the one hidden i64 of a `move M**` parameter / return carries either (>= 0 own, <= -2 pointee coded -2 - n, -1 unknown).
   STILL OPEN, all PRE-EXISTING, pointee count lost (1 dtor, clang 3): `M* q = *p; delete q` after a crossing; `gp = &ga` with a
   global array; a ternary of `&a` / `&b` or of a call result; `s + move q` and `s << move q` operator arguments; the Thread.start
   ctx; `*pp = new M[3]`; `delete *p` directly after a cast from `move void*`. `M*** u = &pp; *u = new M*[2];` keeps pp's old
   pointee count: 6 dtors, clang 4, ASan overflow.
   Diagnostic gap: `M** pp = &a; f(move pp);` hands a stack address to an owning parameter and aborts; the direct `f(&a)` is refused.
3. Field arrays lose their count in the owner's destructor: `struct K { M* one = default; M[] arr = default; ~K() { delete one;
   delete arr; } }; { K k; k.arr = new M[3]; k.one = new M(); }` gives g=2 (expected 4); `delete this->arr`, `delete move arr`
   too (`M[] p = move k.arr; delete p;` keeps the count: g=3 on master).
   No field count slot exists (StoreRawArrayLength), needs a per-field count.
Probes: scratch/repro_keep/delelem/rev/ (r1 review, r2 deref).
