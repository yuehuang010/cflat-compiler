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

## Box 22 CHAINESC (2026-12-16): chains into anything but a global pointer variable are fixed

`o.p = x = new N();` follows the escape rule of `o.p = x;`: x keeps its release only on proof that the destination dies with it. The
global pointer variable above is unchanged, because the leg pins it; it still waits for the maintainer's answer to the question above.
Other shapes that are still a use-after-free (on master before CHAINESC too):

- (Fixed by HOLDESC, see below: a same-scope holder or block that escapes after the chain.)
- Split and static forms: `x = id(t); d = x;`, `x = c ? a : b; d = x;`, `return c ? (x = new N()) : nullptr;`,
  `static N* t = c ? (x = new N()) : nullptr;`.

Accepted cost, leaks where the block used to be freed: a longer-lived destination that is cleared or restored before x's scope ends, and
same-scope destinations without proof (a getter's result, a container of pointers, a callee defined later in the file, a user-written
container, a pointer repointed in a loop at another same-scope object).

Compile time: the second look at chains in a loop is quadratic in the number of chains through one repointed pointer in one loop (4800
chains: 12 s, 8.5 s before); it does not show below a thousand.

## Box 23 HOLDESC (8c8c6ded2, 2026-12-25): a holder that escapes after the chain keeps the block

`l.head = a = new N(); l.head.next = b = new N(); return l;` and its relatives (returned, copied out, published, freed by the holder's
destructor or by a callee) are right for chains up to seven levels. Legs: Test/test_collection_leaks.cb HOLDESC. Still a use after
free or double free, on master before HOLDESC too:

- The holder reached through a second pointer: `L* p = &l; ... return *p;`, or drained through `p`.
- Two fields of one holder naming the same block, the holder's destructor deleting through one of them; a destructor that only reads
  the field after the block was freed.
- The parent chosen by a ternary: `(on ? a : o).next = b = new N(); gp = a;`.
- `gp = a = new N();` with a chain below `a` (the global pointer question above).

Accepted cost, leaks where the block used to be freed (or leaked less): a holder cleared before its scope ends; the pointer kept in an
iterator struct, a local list, a callback, an interface or a constructor that does not outlive the block; a node unlinked by hand; `a`
rebound before the chains; doubly linked lists (`a.next = b = ..; b.prev = a`), which leaked before and leak one more.

Also on master before and after: a holder with a `string` field leaks one node when the function only reads the list:

```cflat
struct N { int v = 0; N* next = nullptr; };
struct L { N* head = nullptr; string name = default; };
int sum(N* h) { int s = 0; for (N* p = h; p != nullptr; p = p.next) { s = s * 10 + p.v; } return s; }
int f() { L l = default; N* a = nullptr; l.head = a = new N(); a.v = 1; N* b = nullptr; l.head.next = b = new N(); b.v = 2; return sum(l.head); }
extern int main() { printf("%d\n", f()); return 0; }
```

Without the `name` field both nodes are freed (checked with a counting destructor).

## Accepted costs of RAWESC (leaks where master freed; leak over UAF by design)

- An escape inside a for / while loop body leaks the escaped blocks rather than freeing them.
- `h = x; h = nullptr;` leaks x's block.
- A callee returning `p->next` (or anything not provably fresh) keeps every pointer argument of the result type alive: `h = f(x)` leaks x.
- A fresh-only callee defined AFTER the call site is not yet summarized, so its arguments are kept alive (leak).
