# for-loop-empty-condition-parse-error

Found by the box 19 Opus native scout, 2026-12-06, on master 9e1e9910c and the unmerged stack181 (pre-existing; reproduced on both).

- Type: false refusal (C accepts) + poor diagnostic (dumps ~30 expected tokens)
- Severity: LOW. Possibly deliberate, but nothing in doc/ or internal/ says so - confirm before building.

```c
int main() {
    int n = 0;
    for (;;) { n++; if (n == 3) break; }
    for (int i = 0; ; i++) { if (i == 2) break; n++; }
    printf("%d\n", n);
    return 0;
}
```
CFlat: `found ';' but expected {...}`. clang: `5`.

Suspected site: cflat/CFlat.g4:775 - forCondition requires an assignmentExpression. Fix direction (if C parity is wanted): make the
condition optional (empty = true), no parser predicate.
