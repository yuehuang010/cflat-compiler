# Delete operand array count: residue after DELELEM

Residue of p2 delete-of-pointer-array-element-uses-array-count (landed box 22 DELELEM, 2026-12-16). Both PRE-EXISTING on master (item 2, the `delete k ? a : b` / `delete p ?? q` use-after-free, fixed by DELRES box 22).
Prelude: `import "cruntime.cb"; int g = 0; struct M { int v = 0; ~M() { g++; v = 7; } };`

1. FIXED (box 22 DELPP): own count and pointee count split; `delete *pp` after `pp = new M*[3]; pp[0] = new M()` runs 1 dtor,
   `pp = &a` keeps a's count; locals, copies, `move pp` locally. STILL OPEN (= master): across a `move M**` parameter / return /
   function<> the single ABI count slot is read as the pointee count, so `dmown(move pp)` after `pp = new M*[3]` still runs
   3 dtors on one M (ASan overflow); needs the own/pointee split carried across the ABI. Repros: scratch/repro_keep/delpp/d4.cb. Was: `*pp` count slot is ambiguous. `M** pp = new M*[3]; pp[0] = new M(); delete *pp;` heap-overflows (array dtor with pp's own count 3
   on the pointee). `M* a = new M[3]; M** pp = &a; delete *pp;` needs a's count (3 dtors, correct): `M** pp = &a` copies a's
   raw_array_count into pp's slot, so the slot means "count of *pp" after `&a` and "count of pp" after `new M*[3]`. DELELEM keeps
   master's behaviour for `*pp` (whole-variable deref). Fix: split the slot (pointee count vs own count) or stop propagating at `&a`
   and carry the pointee count separately.
3. Field arrays lose their count in the owner's destructor: `struct K { M* one = default; M[] arr = default; ~K() { delete one;
   delete arr; } }; { K k; k.arr = new M[3]; k.one = new M(); }` gives g=2 (expected 4); `delete this->arr`, `delete move arr`
   too (`M[] p = move k.arr; delete p;` keeps the count: g=3 on master).
   No field count slot exists (StoreRawArrayLength), needs a per-field count.
Probes: scratch/repro_keep/delelem/rev/ (r1 review, r2 deref).
