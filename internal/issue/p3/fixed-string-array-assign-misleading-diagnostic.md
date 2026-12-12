# fixed-string-array-assign-misleading-diagnostic

Found by the box 19 Opus scout SCOUTCTL, 2026-12-06, on master e00e61cbb.

- Type: misleading diagnostic
- Severity: LOW

MOSTLY CLOSED (Box 19 STRARRDIAG f71830dec, landed 2026-12-07): copy / move / assignment of a whole fixed array of an
owning element type now reports one message ("cannot copy or move a whole fixed array ... owns a resource. Assign the
elements one by one instead."). Residue: `unique<int>[2] b = a;` and `= move a` still give their older unique-specific
messages (they fire before the new check). Whole-array copy / move support itself still needs a ruling.

`string[2] b = a;`, `b = a;` and `b = move a;` on fixed arrays of `string` report "cannot cast an aggregate value ... non-struct value from
unrelated struct type 'string'". The message for `b = move a` suggests copying at the declaration instead, and that is refused too.
Whether a fixed array of an owning type supports whole-array copy / move is not documented. At minimum the diagnostic should
say what is refused (whole-array copy / move of an owning element type) and offer something that compiles (element-wise
assignment). Supporting the operation needs a ruling.

```cflat
import "string.cb";
extern int main()
{
    string[2] a; a[0] = "x-long-enough-for-heap-allocation"; a[1] = "y";
    string[2] b;
    b = move a;                           // misleading "cannot cast an aggregate value" error
    printf("%s\n", b[0].data());
    return 0;
}
```
