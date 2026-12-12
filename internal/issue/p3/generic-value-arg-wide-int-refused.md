# generic-value-arg-wide-int-refused

Residue after box 19 WIDEFOLD (211c34426, 2026-12-06): wide (i64 / u32 / u64) value arguments, wide and floating const
globals, and unsigned-aware folding now work and match clang. What is left:

- Type: false refusal (LOW) + one MEDIUM pre-existing poison global
- Severity: LOW (items 1-3), MEDIUM (item 4)

1. CLOSED (Box 19 GVALARG 8c40a467a, landed 2026-12-06). Was: Value-arg literals with a suffix or a leading-zero octal do not fold, though the runtime accepts them (`int a = 017;
   u32 b = 5u; i64 c = 5000000000L;` -> 15 5 5000000000): `NB<5u>`, `NB<0u - 1>`, `NB<0x10u>`, `NB<5000000000L>`,
   `NB<1LL << 40>`, `NB<-1L>`, `NB<017>`, `NB<M * 2u>` are all "does not fold" (clang accepts).
2. CLOSED (Box 19 GVALARG 8c40a467a: u64 value args above INT64_MAX accepted; main-session ruling: `NB<-9223372036854775808>` into
   an i64 param stays REFUSED - clang++ refuses it too, the literal is unsigned long long and negation narrows). Was: `NB<-9223372036854775808>` "does not fold" (clang: INT64_MIN); a u64 value argument above INT64_MAX likewise. The
   `-9223372036854775807 - 1` spelling works.
3. PARTLY CLOSED (Box 19 GVALKIND 8c40a467a, landed 2026-12-06): C macros (u64 above INT64_MAX kept unsigned) and enum
   consts / enum members now fold as value args. Forward-referenced enum-typed consts: CLOSED (Box 19 FWDENUM 13ff3daa5,
   landed 2026-12-07). Still open: C++ namespace constexpr consts; a qualified `N.K` const as a value arg is refused (= master). Was: Still refused as value args (clang accepts): a C macro (`#define SM 7` -> `NB<SM>` "wrong kind", even for an int32 value),
   an enum const (`const Col K = Col.G;` -> `NB<K>` "wrong kind"; clang 2), C++ namespace constexpr consts. A C++ static
   constexpr member (`wc.S.M`) works.
4. CLOSED (Box 19 POISONK 8c40a467a: a poison / ill-typed constant global initializer is refused). Was: MEDIUM (pre-existing, same const-fold engine): a const int global divided by a const zero becomes a poison global and reads
   garbage per run; clang refuses the initializer. FoldGlobalInitOverConstGlobals refuses poison, but this initializer is
   already a constant expression and skips it. Fix direction: refuse a poison / undef constant initializer at global emission
   (shares the fix with p2 constant-float-to-int-out-of-range-poison).

## Repros

```cflat
struct NB<i64 K> { i64 v() { return K; } };
extern int printf(const char* fmt, ...);
extern int main() {
    NB<5u> a = default;               // item 1: "does not fold"; clang 5
    NB<017> b = default;              // item 1: clang 15
    NB<-9223372036854775808> c = default;   // item 2
    printf("%lld %lld %lld\n", a.v(), b.v(), c.v());
    return 0;
}
```

```cflat
import "cruntime.cb";
const int I0 = 0;
const int Q = 5 / I0;     // item 4 (CLOSED): was IR @Q = constant i32 poison; now a compile error
extern int main() { printf("%d\n", Q); return 0; }
```

## Residue of box 19 U128LIT (8101973c9, landed 2026-12-06; closed p2 u128-literal-above-i64-max-sign-extends)
An unsuffixed decimal literal above INT64_MAX now lowers as unsigned long (= clang). Left:
- Item 2 above covers `<u64 N>` with a literal above INT64_MAX ("does not fold", int64 fold).
- Overload identity of an unsuffixed decimal above INT64_MAX is still "" (clang: unsigned long), so identity-only overload sites
  do not rank it as `ulong`; the same holds for a negated magnitude above 2^63.
- `f(long)` + `f(ulong)` with `-9223372036854775808` is now AMBIGUOUS (= clang++; master picked long) - accepted by main-session
  ruling. A C++ `long long` / `unsigned long long` pair stays ambiguous where clang++ picks unsigned.
- Main-session ruling, maintainer veto open: `i128 n = -9223372036854775808` (also `-(9223372036854775808)`, a const i128) is
  +2^63 (hi 0), like clang (unary minus on an unsigned long). `-9223372036854775807 - 1` stays -2^63. No leg pins it yet.
```cflat
import "cruntime.cb";
int f(long a) { return 1; }
int f(ulong a) { return 2; }
extern int main() {
    i128 n = -9223372036854775808;
    printf("%d\n", n > 0 ? 1 : 0);          // 1 (= clang)
    // f(-9223372036854775808);            // refused as ambiguous (= clang++)
    return 0;
}
```
