# numeric-diagnostic-leftovers-scoutnum

Found by the box 19 Opus scout (SCOUTNUM), 2026-12-06. Items 1-4 are closed (NUMDIAG e00e61cbb; items 3 and 4 by the doc corrections of
NATBATCH, per the rulings of 2026-12-16). One item is left, from the ARRSIZE (array-size-fold-ignores-unsigned) landing:

- Type: diagnostics
- Severity: LOW

`int[(u64)1 << 63] a;` reports "array size must be greater than zero". The wide fold returns int64, so 2^63 arrives negative; C treats
it as a positive, too-large size, so the right text is "exceeds the maximum".

Fix direction: consult the fold's unsigned flag before the `<= 0` test at the array-size sites (the sites ARRSIZE moved to
FoldCompileTimeIntWide).
