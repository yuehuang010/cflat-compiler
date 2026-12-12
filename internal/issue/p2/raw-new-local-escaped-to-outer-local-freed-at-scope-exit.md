# raw-new-local escape residue after RAWESC: chained store into a global from an inner scope

Box 19 RAWESC (f71830dec, 2026-12-07) fixed the canonical shapes: a raw `new` local copied into an outer local, a global, a
field, an out-param, through alias chains (`y = x; gl = y;`, `z = y = x`), through ?: / ?? joins, and through a call that may
return its argument (`h = id(x)`; only callees whose every return is nullptr / a direct new / a fresh-only call are trusted -
ReturnsFreshOnly, --init key "rfo"). Legs: Test/test_collection_leaks.cb RAWESC.

- Type: use-after-free (pre-existing; same on master before RAWESC)
- Severity: HIGH (silent dangling global), but the shape is covered by an earlier ruling - see the question below.

## Open: chained store keeps the inner-scope local as owner

```cflat
import "cruntime.cb";
struct N { int v = 7; };
N* gl = nullptr;
extern int main()
{
    { N* x = nullptr; gl = x = new N(); }
    printf("%d\n", gl->v);
    return 0;
}
```

`--asan`: heap-use-after-free at `gl->v` (verified on master f71830dec). The ruled chained raw-to-global assignment keeps the
LOCAL as owner (leg cpa_global_lhs_dtor_once in Test/test_collection_leaks.cb pins one destructor), so x frees the block at the
inner scope exit while gl still points at it. RAWESC excludes chained stores from its escape rule for that reason.

QUESTION FOR THE MAINTAINER (veto open): was the chained-store ruling meant to cover a local whose scope ends before the global
is read? Proposed: when the local's scope is narrower than the destination's lifetime, the chain is an escape (withhold the local's
release, as for `gl = x;`); same-scope chains keep the ruled single-destructor behaviour.

## Accepted costs of RAWESC (leaks where master freed; leak over UAF by design)

- An escape inside a for / while loop body leaks the escaped blocks rather than freeing them.
- `h = x; h = nullptr;` leaks x's block.
- A callee returning `p->next` (or anything not provably fresh) keeps every pointer argument of the result type alive: `h = f(x)` leaks x.
- A fresh-only callee defined AFTER the call site is not yet summarized, so its arguments are kept alive (leak).
