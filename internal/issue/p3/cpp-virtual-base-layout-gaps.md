# C++ classes with a virtual base: layout refused, so everything reached through the base is unusable (plan P4)

Merged 2026-11-23 from: cpp-inherited-operator-diamond-and-protected-access.md, cpp-inherited-member-access-and-virtual-base-diagnostics.md, cpp-using-declaration-member-access-gaps.md, cpp-const-object-nonconst-member-call-writes-readonly.md.
Shared site: `FlattenCxxLayout` + `rec.layoutRefusal = "uses virtual inheritance, ..."` (cflat/CClangExtract.cpp), the opaque-shell gate `RejectUnsupportedCxxLayout` (LLVMBackend_CRecords.cpp / LLVMBackend_VariablesAndIR.cpp). One fix: virtual-base layout (vbase offset lookup, construction order) per the P4 plan; every member below is a consumer of that refusal.
Related: `new VB()` / `VB v;` RULED 2026-10-25 stays refused - record in internal/fix-issue-lessons.md "Design records 2026-11-27"; read it before starting P4.

## From cpp-inherited-operator-diamond-and-protected-access.md

# C++ virtual inheritance in imported classes

Virtual inheritance is refused with "virtual inheritance not supported yet". This remains
a known limitation; the non-virtual diamond lookup and protected operator access items from
this issue were fixed in the T456 worktree.

## From cpp-inherited-member-access-and-virtual-base-diagnostics.md

Bucket: P (plan: virtual-base layout)

# C++ class with a virtual base: refused, so members inherited through it are unusable

Found 2026-09-27 by the fix/inherited-static review (pre-existing on master).
A class with a virtual base is refused ("layout cannot be reproduced", LLVMBackend_CInterop.cpp
~14229), so an inherited operator through a virtual base is unusable; clang accepts.
Repro: scratch/rev_ih/rev_ih_edges.h (`I1` / `I2 : virtual I1` / `V : I2`, `V + V`).
Virtual-base layout support (vbase offset lookup, construction order) is the real gap - plan-sized.
(The private/protected-base "'K' is not a member" message half was fixed on fix/inherited-members.)

## From cpp-using-declaration-member-access-gaps.md

# C++ using-declaration over virtual base remains unsupported

The C++ record flattener refuses records with virtual bases. Clang accepts a virtual base
field re-exposed by `using`, but CFlat does not yet model the virtual-base storage layout.

Repro: `scratch/repro_keep/t99/rev_t99_r3_virtual_base.cb` and its `.cpp` oracle
(`virtual_base`, clang++ -std=c++20 result 13).

Root cause: `FlattenCxxLayout` returns false when the record has virtual bases because the
current flattened layout computes base offsets only for non-virtual subobjects. Resolving a
using-shadow target to a field slot does not provide the runtime virtual-base offset needed by
the flattened representation.

Fix direction: handle virtual-base layout and member access as part of the P4 virtual-base
layout plan. Keep this item active until that layout work lands.

## From cpp-const-object-nonconst-member-call-writes-readonly.md

# P2: Remaining const C++ receiver gaps

## Active gaps

- Virtual-base const/non-const twin resolution: member lookup still misses the twin, and the virtual-base layout is rejected before lookup.

## T225 disposition

Fixed: loop back-edge const-pointer dataflow now marks a local C++ record pointer maybe-const before loop receiver resolution when a loop assignment can supply a const pointee. Verified for `while`, `do/while`, classic `for`, conditional pointer joins, and const-pointer return expressions. The virtual-base item remains active because CFlat rejects virtual inheritance during layout import, before member lookup; lifting that layout refusal is separate work.

## W13 disposition

Fixed in `fix/cpp-const-receiver-leftovers` (2026-09-30):

- `const auto` copies of nontrivial C++ records now mark the slot on the `TryDeclareForeignCxxAutoLocal` path, so template members resolve against the const receiver.
- CFlat file-scope `const` C++ records and fixed arrays now carry const receiver state.
- Passing `const C++ record*` to a selected mutable C++ record-pointer parameter is rejected, including forwarding from a const-pointer parameter. C++ signature mapping now records const pointees on free and member parameters.

The W13 value legs and gate results are recorded in `scratch/briefs/w13_report.md` in the worktree. The loop back-edge and virtual-base items remain open.

## W6 round 2 disposition

Fixed in W6 (2026-09-30): elided `const auto` template call, static/instance `mix` through an object, shared receiver-kind routing for template calls, address-of a const slot / const array element, `const C*` parameter and struct field. The const-copy slot marker, file-scope const records and const-pointer argument conversion were resolved in W13. Probes are archived in the main checkout at `scratch/repro_keep/w6/`.
