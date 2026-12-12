# numeric-diagnostic-leftovers-scoutnum

Low-severity numeric diagnostics and doc mismatches.

Found by the box 19 Opus scout (SCOUTNUM), 2026-12-06; reproduces on master and on the unmerged stack195 exe. Oracle: the same program under clang -x c.

- Type: diagnostics / docs
- Severity: LOW

1. CLOSED (Box 19 NUMDIAG e00e61cbb, landed 2026-12-06: integer -D defines typed as their literal, u64 kept unsigned as a value arg).
   Was: `-D` integer defines outside int range silently become strings: `-DA=3000000000`, `-DA=0x80000000`, `-DA=7u` make
   `i64 a = A;` fail "... from a value of type 'pointer' - a pointer is not a number" and `if const (A > 0)` fail "must be a
   compile-time constant". doc/CLI.md only says a whole integer becomes an `int` macro. Either widen to i64 / honour the suffix
   or name the overflow in the error.
2. CLOSED (Box 19 NUMDIAG e00e61cbb, landed 2026-12-06: value-arg range errors anchor at the use).
   Was: Value-argument range errors point at the template, not the use: `struct VU<u8 N> {...}` at line 2 and `VU<300> a;` at line
   9 report `(2,0): value argument '300' is outside the range of 'u8'`. Should anchor at line 9.
3. doc/LANGUAGE.md disagrees with the compiler (the compiler matches C each time) - needs a doc fix or a ruling:
   - int -> pointer cast table says a narrower integer is "zero-extended"; `(void*)(i32)-1` sign-extends.
   - "assigning 300 (i16) to an i8 needs an explicit cast", but `i8 v = 300;` (44) and `i64 w; i8 v = w;` are accepted silently.
   - "`0.1` (double) to a `float` needs an explicit cast", but `float v = 0.1;` is accepted.
4. `i64 R = -2147483648 - 1;` gives 2147483647 (C: -2147483649) because `-2147483648` is typed i32 - consistent with CFlat
   literal typing, listed for the ruling in item 3.

## Repro (item 2)

```cflat
extern int printf(const char* fmt, ...);
struct VU<u8 N> { int v = N; };
extern int main() {
    VU<300> a;          // error should point here
    printf("%d\n", a.v);
    return 0;
}
```
Item 1: `cflat d.cb -DA=3000000000 --run` with `extern int main() { i64 a = A; return (int)(a > 0); }`.

## Residue from ARRSIZE (array-size-fold-ignores-unsigned landing)

- `int[(u64)1 << 63] a;` still reports "array size must be greater than zero" (pre-existing). The
  wide fold returns int64, so 2^63 arrives negative; C treats it as a positive, too-large size, so the
  right text is "exceeds the maximum". Fix direction: consult the fold's unsigned flag before the
  `<= 0` test at the array-size sites (the same sites ARRSIZE moved to FoldCompileTimeIntWide).
