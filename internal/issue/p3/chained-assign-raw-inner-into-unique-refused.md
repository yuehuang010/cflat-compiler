Bucket: p3 (usable-surface gap) + one silent leak (see item 2)

# Chained assignment - remaining parameter ownership gap

Status 2026-12-06: the RULED 2026-12-05 model below is fully built. (a) a pointer parameter adopts (2026-11-18); (b) raw fields /
globals never own (by design, the split-form leaks below are the user's leak), and the chain `outer = h.raw = new PS()` follows its
split form - CLOSED (Box 19 CHAINRAW 8101973c9: raw field / global middle chain 1 / 1 -> 1 / 0, HolderD twin 1 / 1, no double free).
Still open (the one bug the ruling leaves): a by-value lambda capture of an adopted parameter drops the adoption and leaks:
```cflat
import "cruntime.cb";
int constructs = 0; int destructs = 0;
struct PS { int value = 7; PS() { constructs = constructs + 1; } ~PS() { destructs = destructs + 1; } };
int use(PS* p) { return p->value; }
void f(PS* p) { p = new PS(); Lambda<int()> l = () => { return use(p); }; int x = l(); }
extern int main() { PS x; f(&x); printf("%d / %d\n", constructs, destructs); return 0; }
```
master 8c40a467a (`--run`) prints 2 / 0; expected 2 / 1 (the adopted object released at f's exit; `x` dies after the print).
Without the lambda (`int x = use(p);`) it prints 2 / 1.

History (pre-ruling text, kept as record):

2. Parameter destination leak (master has the same behavior):
   `void f(PS* raw, bool c) { PS* other = new PS(); raw = (c ? new PS() : other); }`
   With c true this frees `other` but not the fresh block (2 constructs, 1 destruct). The plain
   `void f(PS* raw) { raw = new PS(); }` also leaks (1 construct, 0 destructs). This is not chain-specific:
   argument slots carry no owner bit, and the statement store excludes stack arguments from adoption
   (`FindStackArgumentByStorage`), so there is nothing to adopt the fresh block into. Fixing it needs
   an owner bit on argument slots, or a refusal of a fresh-object store into a borrowed parameter.
   This remains a design call and is out of scope for the chain fix.
   Same family, parameter middle: `unique PS* a = nullptr; PS* e = nullptr; a = prm = e = new PS();`
   is refused as a chain (`prm` is a borrowed parameter), while `e = new PS(); prm = e; a = prm;` is
   accepted (constructs 2, destructs 2). The chain stays refused until argument slots carry an owner bit.
   Same family, raw field / global middle (split form leaks on master and the branch): with c true,
   `PS* outer = nullptr; h.raw = (c ? new PS() : nullptr); outer = h.raw;` (h a local struct with
   `PS* raw`) and `g = (c ? new PS() : nullptr); outer = g;` (g a global `PS*`) each leave 1 construct,
   0 destructs. The chain forms `outer = h.raw = (...)` and `outer = g = (...)` are balanced (1 construct,
   1 destruct): the chain hands the fresh object to the raw outer, the split copy does not. Minimal repro:
   ```
   int constructs = 0; int destructs = 0;
   struct PS { int value = 7; PS() { constructs = constructs + 1; } ~PS() { destructs = destructs + 1; } };
   struct Holder { PS* raw = nullptr; };
   PS* g = nullptr;
   int main(int argc, char** argv)
   {
       bool c = argc > 1;
       { Holder h; PS* outer = nullptr; h.raw = (c ? new PS() : nullptr); outer = h.raw; }
       printf("field constructs=%d destructs=%d\n", constructs, destructs);   // run with an argument: 1 / 0
       { PS* outer = nullptr; g = (c ? new PS() : nullptr); outer = g; }
       g = nullptr;
       printf("global constructs=%d destructs=%d\n", constructs, destructs); // 2 / 0 after both blocks
       return 0;
   }
   ```
   Owner bit on raw field/global slots is the same design call as above; not fixed by the chain work.

   OPEN 2026-11-18 (put to the maintainer, not ruled): first reply "destructor of ptr should check if not null", then
   "need more information". The crux given back: non-null is not owned - a raw field can hold a fresh object
   (`h.raw = new PS()`) or a borrow (`h.raw = &other`), so a destructor that deletes on non-null double frees the
   borrow. Candidates for fields / globals: a runtime owned flag beside the pointer; a compile-time rule that a
   field which ever receives a fresh object is owning everywhere (that is `unique`); C manual delete. A borrowed
   parameter receiving a fresh object always leaks (no caller can see it). The main session's pick, not accepted:
   refuse the fresh store into a parameter, fields and globals stay manual.

   MEASURED 2026-11-18 (master, Release, --run; PS counts constructs / destructs as in the repro above):
   ```
   { PS* a = new PS(); }                                        1 / 1   local adopts
   { PS x; PS* a = &x; a = new PS(); }                          2 / 2   local that began as a borrow adopts
   { Holder h; h.raw = new PS(); }                              1 / 0   field: nobody frees
   { PS* a = new PS(); Holder h; h.raw = a; }                   1 / 0   local gives the object up, field never frees
   { Holder h; h.raw = new PS(); PS* p = move h.raw; delete p; } 1 / 1  manual release (the spelling master asks for)
   struct HolderD { PS* raw; ~HolderD() { if (raw != nullptr) { delete raw; } } }  1 / 1  user destructor
   { g = new PS(); }                                            1 / 0   global: nobody frees
   void prm(PS* raw) { raw = new PS(); }  called with &x        2 / 1   parameter: fresh object leaks
   void prmdel(PS* raw) { raw = new PS(); delete raw; }         2 / 2   manual delete on the parameter works
   ```
   `delete h.raw;` from outside Holder is already refused: "cannot delete field 'Holder.raw' from outside
   'Holder'. Extract it first with 'T* p = move expr; delete p;' so the ownership transfer is explicit."

   RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PRECEDENT "memory safety is OWNERSHIP at function boundaries"
   (design direction) + PARENT MEANING, C++ raw members + COMPILER SAFETY for the chain): the model is the 2026-11-18 proposal
   below, both halves. (a) stands as implemented: a pointer parameter is a local that starts as a borrow and adopts a fresh
   object. (b) a RAW field and a RAW global NEVER own implicitly - no owner flag, no compiler-inserted delete, no layout change;
   the owner is spelled: a `unique` field / global, the struct's destructor, or a `move` extraction. `h.raw = new PS();` with
   nobody freeing is the user's leak (rows 3, 4, 7 stay 1 / 0), not a compile error. The chain `outer = h.raw = new PS()`
   follows its SPLIT form: `outer` becomes a borrow of the field and releases nothing (1 / 0 instead of today's 1 / 1) - the
   release through `outer` is a compiler-inserted free that double-frees as soon as the struct's destructor or a later `move
   h.raw` also frees. Rejected: delete-on-non-null (double frees `h.raw = &x`), a runtime owned flag in the struct (layout
   change, breaks C / C++ records), refusing `h.raw = new PS()` (valid C++ program). Test consequence: one leg changes
   meaning - the chain with a raw field in the middle goes 1 / 1 -> 1 / 0 with the split-form twin beside it, and a
   destructor-owning twin (HolderD) stays 1 / 1 with no double free. NOT decided: a diagnostic for a raw field that is
   assigned `new` and never freed (not owed); the by-value lambda capture residue of (a) (2 / 1) stays a bug.
   Probe 2026-12-05 on master 8101973c9 (counting PS ctor / dtor; `struct HolderD { PS* raw = nullptr; ~HolderD() { if (raw !=
   nullptr) { delete raw; } } }`): `PS* outer = nullptr; Holder h; outer = h.raw = new PS();` 1 / 1; split `h.raw = new PS();
   outer = h.raw;` 1 / 0; the chain with `HolderD h` aborts at scope exit (exit code 133, the object is freed twice).

   Proposal as written 2026-11-18 (main session, PARENT MEANING + COMPILER SAFETY; replaces the earlier pick): (a) a pointer
   parameter is a local that starts as a borrow, so a fresh object stored into it is adopted and released at
   function exit exactly as the local in row 2 - no refusal, because row 9 is a valid program; `prm` prints 2 / 2.
   (b) raw fields and globals stay manual as C++: no owner flag, no implicit delete; the owner is the struct's
   destructor, a `move` extraction, or a `unique` field. Rejected: delete-on-non-null (double frees a borrow such
   as `h.raw = &x`), a runtime owned flag (changes struct layout, breaks C / C++ interop records). Not decided:
   whether the chain `outer = h.raw = new PS()` should keep freeing through `outer` (1 / 1 today) or match the
   split form (1 / 0) under the chain = split ruling of the CHAINTERN run.

   IMPLEMENTED 2026-11-18 (this commit): implements PROPOSED (a) -
   a plain pointer parameter adopts an owned store behind a runtime flag that is false at entry. Rows 8 and 10
   become balanced, row 9 stays 2 / 2, the parameter-middle chain is accepted as its split form. Reviewed by the
   main session: 32 edge shapes balanced (branches, loops, switch, early return, back to a borrow, delete and
   re-store, move into a sink or a unique, method, generic); test.sh Release 1998 passed, 0 failed. Residue: a
   by-value lambda capture of an adopted parameter drops the adoption, so `p = new PS(); l = () => { use(p); };`
   leaks (2 / 1) - chosen over the double free the local twin has on master. Three legs changed meaning:
   test_move "chainleak parameter true" 32 -> 33, and err_unique_borrow_into_unique t250MidParam /
   t250DeclParamMid now expect "use of moved variable 'p'".

   SPIKE 2026-11-18 (fields and globals, counts are lower bounds - brace-init stores not probed): refusing every
   owning store into a raw field or global flips 16 Test + 18 example files and 25 core sites (threadpool,
   thread, json, xml, wstring, fft, parallel, spatial) and would refuse the manual-release and user-destructor
   rows. Refusing only `new` into a field of a struct with no user destructor flips 8 Test files + 9 core sites.
   An inferred owning field finds 49 fields with mixed owning and borrowed stores, 19 owning-only fields whose
   struct destructor likely deletes them already (double free), and needs whole-program inference that the
   precompiled core bitcode cannot give. None was built. Related, measured on master: a function returning a
   fresh object into a raw local (`PS* q = make();`) is also never released (1 / 0).
