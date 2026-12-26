# p3: Borrowed view fields can outlive their aggregate through a call

## Left after T472 round 3

T472 treats a direct `S[]` argument as borrowing, matching the rule for an `S[]` local. The callee's retention behavior is not
checked, so a callee may keep the view after the local aggregate releases its field at scope exit.

## Repros

- `scratch/rev_t472_r2/e8b_view_param_store.cb`: `keepV(a.hs[0].f)` stores the view globally. Master: `L=1 D=0 V=7`, ASAN clean. T472 r3: `L=0 D=0 V=3`, ASAN heap-use-after-free. Its local twin `e8L_byval_param_store_local.cb` is ASAN heap-use-after-free on master.
- `scratch/rev_t472_r2/e12_return_via_call.cb`: `idv(a.hs[0].f)` returns the borrowed view. Master: `L=1 D=0 V=12`, ASAN clean. T472 r3: `L=0 D=0 V=4467`, ASAN heap-use-after-free. Its local twin `e12L_return_via_call_local.cb` is ASAN heap-use-after-free on master.
- `e5_elem_ptr.cb` and `e8_byval_param_store.cb` are ASAN-clean on master and T472 r3. Their `S[]` local twins `e5L_elem_ptr_local.cb` and `e8L_byval_param_store_local.cb` are ASAN heap-use-after-free on master.

The e8b/e12 behavior is explicitly exempted by the T472 round-3 acceptance rule: direct borrowed arguments have the same lifetime boundary as `S[]` locals. The master field cases happen to leak and remain readable, while the local twins demonstrate the existing release/UAF behavior.

## Root cause

The compiler does not summarize whether a borrowing callee stores or returns its argument. T472 leaves the own bit armed for a direct borrowing argument, and the aggregate's scope-exit cleanup releases the backing block.

## Fix direction

Add a cached per-parameter retention summary or reject passing a possibly retained field view across a function boundary. Do not infer non-retention from the borrowing parameter annotation alone.

## Ruling 2026-12-16 (VIEWRET design pick)

RULED 2026-12-16 (Fable, delegated by the maintainer; PRECEDENT R17 2026-10-25 (maintainer) "a call result borrows from every
pointer argument unless the callee SUMMARY proves otherwise" - the summary mechanism is the ruled one; veto open): the
per-parameter retention summary. The callee summary gains "parameter N is stored into a place that outlives the call"; a call
that retains its view argument then has the effect of the direct store it performs, so `keepV(a)` is treated exactly as
`gv = a;` is today (the owner is disarmed; no release at scope exit). An unknown callee (function value, extern, interface
method) counts as retaining. Rejected: refusing every field-view argument at the call (it refuses read-only helpers such as
`t377ReadView(p)`), and inferring non-retention from the borrowing parameter alone (the hole this file records). Test
consequence: the local twin below prints `mode=1 D=0 V=7` like modes 2 and 3; the e8b / e12 field shapes follow. NOT decided:
whether the direct store itself should refuse instead of disarming (the pinned t472 "leaks 1" legs stay as they are).

Measured 2026-12-16 on master f68c2f7cd (-o; the scratch/rev_t472_r2 repros are gone, this is the local twin rebuilt):
```cflat
extern int printf(const char* fmt, ...);
int dtorCount = 0;
struct S { int id = 0; ~S() { dtorCount++; id = -7; } };
S[] gv = default;
void keepV(S[] v) { gv = v; }
S[] idv(S[] v) { return v; }
extern int main(int argc, char** argv) {
    int mode = argc;
    {
        S[] a = new S[1];
        a[0].id = 7;
        if (mode == 1) { keepV(a); }
        if (mode == 2) { gv = a; }
        if (mode == 3) { gv = idv(a); }
    }
    printf("mode=%d D=%d V=%d\n", mode, dtorCount, gv[0].id);
    return 0;
}
```
`mode=1 D=1 V=4` (the block was released, `gv` reads freed memory); `mode=2 D=0 V=7`; `mode=3 D=0 V=7`.

## Attempt notes, box 22 (2026-12-16, VIEWRET r1 Luna, r2 Haiku; parked)

Branch fix/viewret (WIP commit, do not land) judges a borrowed view argument at direct, function-value and interface call sites: a callee
that keeps the view disarms the owner, as `gv = a` does; callees not yet emitted are judged at module end through placeholder stores. It fixes
12 use-after-free shapes (local, transitive, loop, field, element, default argument, forward-declared, recursive, function value,
`keepV(idv(a))`). Not landable:
- `keepIf(a, false)` (the callee stores on one path only) now leaks where master releases: the keep summary is per callee, master's direct
  store is per path. Matching it needs a runtime keep flag at the call (decision: summary or runtime flag).
- t472 (field store through a pointer parameter, owner dies first) and t516 r3-r7 (pointer reassignment then move) flip from released to
  leaked: the ruling's "a field of a longer-lived object keeps the block" conflicts with t472, and the walk is alias-insensitive.
- `c = pick(a); keep(c)` stays wrong as on master: a local bound to a call result loses its owner link.
Next attempt: Opus, plan first; probes + runner + report in scratch/repro_keep/viewret/ (copy them into the issue if the folder goes).
