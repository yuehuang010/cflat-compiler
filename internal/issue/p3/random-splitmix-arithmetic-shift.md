# random-splitmix-arithmetic-shift

Random is not the splitmix64 its doc claims (arithmetic shifts).

Found by the box 19 Opus scout (SCOUTLIB), 2026-12-06; reproduces on master and on the unmerged stack189 exe (47db31eeb).

- Type: core library bug (silent wrong value vs documented contract)
- Severity: LOW

`Random._advance()` in cflat/core/random.cb shifts `z >> 30 / 27 / 31` on i64 (arithmetic); splitmix64 needs logical shifts. After `seed(0)` the first `_advance()` is `478427768d5612a3`; reference splitmix64 (and Java SplittableRandom) gives `e220a8397b1dcdaf`. The doc promises the reference stream.

Fix: do the mixing in u64. Any leg pinning Random outputs will change - update those values from the reference generator, not from the new output.

## Repro

```cflat
import "random.cb";
import "cruntime.cb";
extern int main()
{
    Random r;
    r.seed(0);
    printf("%llx\n", r._advance());
    return 0;
}
```
