# constant-float-to-int-out-of-range-poison (runtime half only; parked on a ruling)

Found by the box 19 Opus scout (SCOUTNUM), 2026-12-06. Moved from p2 at the POISONK land (2026-12-06).

CLOSED (Box 19 POISONK e00e61cbb): the CONSTANT half - an out-of-range constant float -> int cast (`(int)1e10`, `(u8)300.0`) is
refused with a located error instead of folding to LLVM poison, and a poison / ill-typed constant global initializer is refused
instead of failing module verification.

Still open, NEEDS A MAINTAINER RULING: the RUNTIME cast. An out-of-range runtime float -> int conversion lowers to a plain
`fptosi` / `fptoui`, which LLVM defines as poison for an out-of-range value (C: undefined behaviour). On master e00e61cbb
(`--run`, arm64) the int case saturates by hardware, but the u8 case prints 300 - a u8 holding a value it cannot hold. Options: (a) saturate with
`llvm.fptosi.sat` / `llvm.fptoui.sat` (Rust's choice; well-defined, small cost); (b) keep C's UB (clang's behaviour).

- Type: undefined behaviour at runtime (silent wrong value under optimization)
- Severity: LOW until ruled

```cflat
extern int printf(const char* fmt, ...);
extern int main(int argc, char** argv) {
    double d = 1e10 + (double)(argc - 1);
    int b = (int)d;
    u8 e = (u8)(d * 0.0 + 300.0);
    printf("%d %d\n", b, (int)e);   // master --run: 2147483647 300
    return 0;
}
```
Expected after a ruling for (a): `2147483647` and a defined u8 result (255 if the cast saturates to the target width directly).
