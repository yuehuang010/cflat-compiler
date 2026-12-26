# Statement temp behind a GEP argument is conservatively retained in two cases

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): the compiler cannot prove the callee does not keep the pointer, so it leaks rather than risk a use after free; name the object to avoid it.

Summary: two conservative retention cases remain for pointers into statement temps. Neither frees
the temp too early; both can leave a leak.

- (accepted trade-off from T241) an indirect callee that only reads the GEP pointer keeps the temp
  (leak; master freed it), because the indirect target cannot be proven read-only.

- (T245 review 1, accepted trade-off) a later-defined or C++-declared pass-through feeding a reader in the same
  statement, `readL(passL(&(new Temp(27))->v))` / `cxRead(cxPass(...))`, now keeps (leaks) the temp; master freed
  it once. A callee returning its argument counts as keeping it - the earlier-defined shape leaked already.
  Repros scratch/repro_keep/t245_rev/cases/p12.cb, p21.cb.
