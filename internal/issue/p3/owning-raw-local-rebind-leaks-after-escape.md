# Owning raw local rebound after an alias or escape leaks the old or new block

Residue of p2 owning-raw-local-walked-through-its-own-block (landed box 22 OWNWALK, 2026-12-16). Each shape LEAKS (never frees twice).

## 1. Bare `N*` call result over an aliased block (needs a ruling)
A bare `N*` return is a borrow by design (`{ N* t = mk(2); }` leaks 1 on master and after OWNWALK). Master freed
`N* t = mk(1); N* u = t; t = mk(2); delete u;` only by carrying the old block's flag to the new value, which double-freed
`G = mk(5); N* t = new N(); N* u = t; t = gg(); delete u; delete G;` (gg returns G). After OWNWALK the first leaks 1, the second is
correct. Question: may a bare `N*` call result be adopted when the callee provably gave it away (escape summary)? Decides q2, q4, q8, q9, o24.

## 2. Loop re-declaration keeps the escape count
`for (3) { N* t = new N(); if (i == 0) { h.n = t; } }` leaks 1 (master too): the escape count belongs to the slot, is created at the
first escape and is not restarted by the next iteration's declaration. Resetting it at scope exit is unsafe because view fields share it.
`ze2`: `h.n = t; N* a = w; t = w;` leaks 1 (master 0).

## 3. View field holding the old block, view rebound (pre-existing)
`h.items = v; v = new E[2];` (and the loop form, a `move E[]` result, a heap holder) leaves the 3-element block `h.items` held unfreed:
live=3 on master and after OWNWALK (loop form live=7).

Probes: scratch/repro_keep/ownwalk/ (rev/r1/q*.cb, rev/r1/r1-r4.cb, mx/run.sh tables). Fold a repro in here before that folder goes.
