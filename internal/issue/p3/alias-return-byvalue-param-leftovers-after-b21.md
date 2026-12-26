# Alias return of a by-value param: leftovers after B21 and V2

**RULED 2026-10-21:** Refuse `alias string[]`, `alias string?`, and alias of a using-alias of string - resolved on the type, not the spelling; generic alias T stays legal. See fix-issue-lessons.md digest.

Summary: B21 (2026-09-29) fixed `U f(U w) { return w; }` (an inferred 'alias' return of a by-value param) handing back the callee's own dead copy: such params are passed as a pointer to a caller-owned copy slot, a temporary argument transfers to the result, named arguments stay non-owning aliases. W12 (2026-09-30) fixed the mixed named+temp argument case (the temp is destroyed exactly once per call via a run-time drop flag, the declared local stays an alias borrow, nested calls keep the inner temp alive, alias-return-with-temp results into an owning param / list.add are refused) and the function-value refusal location/wording. Probes: scratch/repro_keep/b21/ and scratch/repro_keep/w12/ (rev11 = hdr.cb + run_r3.sh; p/ + h/ = review probes with a corrected counting header - the rev11 hdr.cb counters miscount moved-from shells, use h/hdr.cb).

RULING 2026-09-30 (maintainer): no type-level ABI marker and no address-taken fallback; alias-return functions stay refused as function values (message/location fixed in W12).

V2 (2026-10-01) fixed items 1-5 of the previous list: named alias into an owning sink / list.add,
alias stored into an owning array element and a chained declaration then consumed are refused with the
alias diagnostic; `extern` (C linkage) definitions keep the C ABI with no alias inference (ruling
2026-09-30); a prototype followed by an inferred-alias definition links.

T212 (2026-10-14) fixed the forwarded frame-local alias gap below and V2 item 3. Alias-return checks now follow alias arguments through forwarding calls; owning stores also check alias results through phi/select values, dereferences, and container indexers. The requested safe-forwarding and legal-owning-store acceptance legs remain green.

Open:

1. (P3) Named alias keeps a stale shallow copy: `T x = f(a); a.u = new int(9);` then x reads freed memory (master too). A storage-rebinding attempt in V2 broke the mixed alias-return legs and was removed.
2. (P3, Windows) test.bat has no `// cflat-twin-args:` equivalent, so test_operators.cb runs only at -O0 there.
3. (P3, pre-existing) a NAMED alias local stored through a raw `*p` (`Box y = pick(a,b); *p = y;`) is
   still accepted: core hpc/btree.cb lookup's `*out = found` relies on that (out is an alias by contract),
   so T212 refuses only a direct alias-call result there.
   RULED 2026-11-23 (main session, PRECEDENT 2026-09-24 &ref() gate "laundering via a local stays accepted";
   maintainer may veto): the named-local store through `*p` STAYS ACCEPTED; core hpc/btree.cb is unchanged and
   this item is closed as a record. No leg flips.
4. (P3) The '.copy()' steer in the alias diagnostic does not compile for a type with a unique field (BaT).
5. (Needs ratification) V2 made an extern (C linkage) callee own its by-value owning params (C ABI, ruling
   2026-09-30), so the call site moves the argument: `ef(a)` then reading `a` is refused "use of moved
   variable 'a'" (same rule as a declared `move` param). Alternative would be a caller-side copy.
6. (P3, pre-existing on master, leaks not crashes; probes scratch/repro_keep/v2/rv2/) a conditional rebind
   of an alias local leaks the new value (r2.cb, r3b.cb, r5.cb - deliberate leak-over-double-free trade);
   a non-extern function value called with a temp argument leaks it (e3o.cb).

RULED 2026-10-01 (maintainer): item 5 RATIFIED - an extern "C" callee owns its by-value owning params; `ef(a)` moves `a` and a later read is "use of moved variable". No caller-side copy.

## Ruling 2026-10-15
- (T216 / item 4) `alias` qualifies POINTERS only. `string`, although a pointer underneath, is treated as a primitive
  type, so `alias string` is an error wherever it is spelled (return type, local, param) - not only the rebound-param
  return T216 refuses today. The 22 `alias string` sites are all in Test/ (none in core/ or example/): move their intent
  to an err_ leg; err_alias_return_rebound_string_param.cb becomes a special case of the general refusal. Item 1's
  `alias string a = s` rebind (rc 134) disappears with it.
- (item 3, btree `*p = namedAlias`) ON HOLD: no btree work until the maintainer reopens it. Leave the named-local form
  accepted as today.


## Box 18 ALIASRET 98b1f320e (2026-11-28)

Closed: item 1 - a read of an alias local `x` (whole, passed to a call, a field passed by value, an owning / pointer
field, a method on a field) after an owning store into its origin (`a.u = ...`, `a = ...`, holder paths) is refused
"cannot read 'x' after 'a.u' was reassigned at line N"; reads of by-value scalar fields (`x.n`) stay accepted. Item 4 -
the alias steers suggest `.copy()` only for copyable types. Item 6 - an alias local carries a runtime owner flag, so a
conditional rebind frees its new value and `x = default` no longer double-frees; the function-value-with-temp leak no
longer reproduces on master (83ef536b0). Open: item 2 (Windows twin-args). Conservative refusals master ran correctly:
c07 (mixed call, temp selected), r11 (store under if), q05 (raw pointer field `x.p` passed after `a.u = ...`), q06
(sibling owning field `x.inner` passed after `a.u = ...`) - follow-ups: exempt raw pointer fields like scalars; per-field
kills like `move y.u`. Needs a ruling: c02 `x.u = nr(9)` through the alias double-frees (master too). Master-equal:
n6 `T x = f(f(a));` double-frees; `G<T> gpass(G<T> w) { return w; }` module verify (x08.cb); alias return of a struct
holding a C++ class field module verify (s17b.cb). Corpus scratch/repro_keep/aliasret/ (rev_aliasret/c/, aliasret_tmp/).

Box 18 NESC 98b1f320e (2026-11-28): n6 `T x = f(f(a));` double free CLOSED (alias slots own only the temps that flowed in).

## Box 18 ALIASRET2 98b1f320e (2026-11-28)

Closed: x08 (`G<T> gpass(G<T> w) { return w; }` module verify - the generic pre-scan runs before the alias-return check;
every generic cell = its non-generic twin, nested `G<G<T>>` too); s17b (alias return of a struct holding a C++ class field
- the re-plan rebuilds the call plan, the handed-back param is never a C++ copy; value 5, `c` built once / destroyed once
= clang `Q& qpass(Q& w)`); q05 / q06 (an origin store kills only the bytes it freed; a raw pointer field reads like a scalar
only when no struct on its path has a destructor - AliasOriginPathMayFreeRawField). New refusal: an alias local passed to a
by-value param of an owning struct with a C++ field (`useQ(x)`, "cannot store an 'alias' value into an owning
parameter"); the CFlat-field twin `useQS(x)` stays a borrow (rule A: the by-value param moves `u`). Open: item 2
(Windows twin-args); c02 needs a ruling; master-equal (review): a store at a runtime index `a.arr[i].u = ...` records no
kill (c/a4.cb), a pointer taken before the store `I2* ip = &x.inner;` reads freed memory (c/n2.cb). Corpus
scratch/repro_keep/aliasret2/.

## Box 18 ALIASRET3 98b1f320e (2026-11-28)

FIXED: a4 - an owning store at a run-time index kills the whole indexed array field (`a.arr[i].u = ...`, nested arrays,
loop indexes); a run-time-index read takes only that array field, so a store into a disjoint field no longer refuses it.
n2 - a pointer local whose every reaching value (resolved on the finished CFG, so loop back edges count) is `&x` + a
constant offset stands for those bytes of x: reads, calls, copies and escapes through it after an overlapping origin
store refuse; a dereference of a scalar x owns itself stays readable; the escape range clamps to the whole alias local
(`ip + 1` / `ip - 1`). Also: a store into the origin through a pointer to it (`ap->inner.u = ...`, `*ap = ...`) kills like
the direct store and names the origin; an alias argument with a run-time index gets its whole range killed. Ruled cost:
the whole-array kill refuses `x.arr[0].u` after a store at `i = 1` (master ran it correctly; no leg pins it so a precise
fix stays open). Still open (master-equal, read freed memory): f02h (ap's reaching targets {&a, &o} at the store equal
f02, which is correct - telling them apart needs k's value); a `?:` pointer between x and another local; `ip = &x.arr[i]`
(run-time offset); `ip = ip`; a helper returning its argument (`idp(&x.inner)`); pointer-to-pointer and pointers stored in
struct fields; a lambda capturing ip. Items c02 and 2 (Windows) still open. Corpus scratch/repro_keep/aliasret3/.

## Box 19 ALIASRET4 5d2843616 (2026-11-29)

FIXED from the list above: a `?:` of address-of arms (each arm its own byte range; an arm on another local, a global or
a static is another object), `ip = &x.arr[i]` (whole array field), `jp = ip` / `ip = ip` copies, and a visibly-identity
helper (`return <param>;`, also when defined later - recorded by ForwardRefScanner). Still open (master-equal, read freed
memory): f02h; an if/else rebind of the same pointer (`if (k) ip = &x.f; else ip = &y;`) and a copy re-pointed in a loop -
plain reassignment stays untracked (same rule as the loop mix); `n0 ?? &x.inner` (temp-slot join); a later helper written
`return (p);` or with a default argument; pointer-to-pointer, pointers in struct fields, lambda capture. Corpus
scratch/repro_keep/aliasret4/.
ALIASRET5 5d2843616 FIXED: a later helper `return (p);` / with a default argument; `??` temp-slot stores are join arms
(null arm holds no bytes, another object skipped). Ruled join cost (same as `?:` on master): `n0 ?? &x.inner` with a
tracked non-null n0 and a mid-chain `??` refuse correct programs. Still open: a STORE through a `??` / `?:` pointer
(`pp = n0 ?? &a; pp->inner.u = ...`); parameter / global / call-result left sides. Corpus scratch/repro_keep/aliasret5/.
ALIASRET6 5d2843616 FIXED: a store through a `??` / `?:` join, a copied pointer or a helper result kills each span, not
the hull; global and chain left sides. ALIASRET7 5d2843616 FIXED the acyclic plain two-place rebind (`ap = &a; if (..) ap = &o;` then a store
through ap kills each reaching place; per-store-instruction tracking; a use in a loop that stores the slot keeps
master's unknown). ALIASLP 5d2843616 FIXED the rebind in a loop across the back edge (o_lp3; loop-carried store targets).
Left: the first-pass place set is path-insensitive, so unioning it with the back-edge places falsely refuses test_move
`arf_origin_pointer_repointed_in_loop` (store guarded by `k==1`) - needs path sensitivity, tried and reverted. Still open: copy-carried multi-place
sets, read-side multi-place pointers (scratch/repro_keep/aliasret7/); parameter / call-result left sides (use-after-free, needs a ruling); `c_store_through_o` is a
conservative refusal. Corpus scratch/repro_keep/aliasret6/.

## Ruling 2026-12-16 (c02)

RULED 2026-12-16 (Fable, delegated by the maintainer; COMPILER SAFETY - the compiler's own drop-old double-frees; veto open):
REFUSE an owning store into a field of an alias local - `x.u = <owner>` (and `move`, `new`, a `move` call result) where `x` is the
alias result of an alias-return call. `x` does not own its interior, so there is no old value it may drop and no owner for the
new one. Scalar field stores (`x.n = 4`) stay accepted and stay local to `x`. Rejected: promoting `x` to an owner on the first
owning store (the origin `a` still frees the same block). Test consequence: c02 becomes an err_ leg beside the ALIASRET
"cannot read 'x' after 'a.u' was reassigned" legs; the fix is `T x = move f(a);` or a store through `a`. Turns a compiling
program into an error (one that aborts today). NOT decided: stores through a pointer field of `x` (`x.p->u = ...`).
FIXED: c02 itself and field stores (`x.u = call / new / move call / join`) by OWNRET 1513f6f26; ALIASC02 adds an
owning store into an ELEMENT of a fixed-array field (`x.arr[0] = mk()`, `x.arr[i] = move t`, `= default`, string elements;
master rc 133). ALIASC03 refuses null owning stores (`x.u = nullptr`, `x.arr[0].u = nullptr`) and string compound appends
(`x.s += "d"`, `x.ss[0] += "d"`) into an alias-return copy; both have no old value the copy may drop. ALIASC04 extends
the refusal to the same stores reached through a local pointer whose only reaching target is the copy (`A* p = &x;
p->arr[0] = mk()`) and through an `alias` binding of it (`alias A y = x; y.u = ...`); multi-target / escaped pointers keep master's path. ALIASC05 adds a pointer held in a field of a local struct
value (`h.p = &x; h.p->u = ...`, nested and constant-index holders); pointer fields of pointer roots (`hp->p->u`) stay out. Still open, not
ruled: an element store into a by-value PARAMETER `w.arr[0] = mk()` (rc 133), a distinct root kind.
The ruling's spelled fix `T x = move f(a);` does not compile ("cannot 'move' the 'alias' value 'f'"); the refusal keeps
OWNRET's text (rebind the whole borrow local or assign through the owner).

c02, measured 2026-12-16 on master f68c2f7cd (-o): compiles, run rc 133 (abort, double free).
```cflat
extern int printf(const char* fmt, ...);
int dtorCount = 0;
struct R { int v = 0; ~R() { dtorCount++; } };
struct T { unique R* u = nullptr; int n = 0; };
T f(T w) { return w; }
T mk(int v) { T t = default; t.u = new R(); t.u->v = v; return t; }
R* nr(int v) { R* r = new R(); r->v = v; return r; }
extern int main()
{
    int got = 0;
    { T a = mk(1); T x = f(a); x.u = nr(9); got = a.u->v; }
    printf("got=%d dtors=%d\n", got, dtorCount);
    return 0;
}
```
With `x.n = 4; got = a.u->v * 10 + a.n;` in place of the store: rc 0, `got=10 dtors=1` (the scalar write stays in `x`).
