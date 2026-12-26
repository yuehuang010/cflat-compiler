# Mixed-class C++ conditional residue after MIXRES

MIXCOND (af5834ad3), MIXCOND2 (483f3b83d), MIXCOND3 (8844053c8) and MIXRES (2026-11-19) landed the mixed A/B
conditional (B has a converting ctor from A) at declarations, returns, free-function / method / CFlat call
arguments, by-value parameter lvalue arms (S3), lvalue arms through a by-value converting ctor at C++ member
callees, and a mixed `?:` nested in a mixed `?:` call argument (by-value and `const T&` parameters).
clang++ -std=c++20 oracle; legs in Test/test_cpp_interop.cb (T513Mixres*, codes 95300-95316).

Header for every repro below (Test/library/cpp_interop_mixcond3.h, trace digits: A 1 ctor / 2 copy / 3 move /
4 dtor, BV 5 ctor(int) / 6 ctor(A) / 8 copy / 9 move / 7 dtor):

```cpp
namespace t513mix {
inline int t513M3Sequence = 0;
struct A { int v; A(int n) noexcept; A(const A&) noexcept; A(A&&) noexcept; ~A() noexcept; };
struct BV { int v; BV(int n) noexcept; BV(A a) noexcept /* v = a.v + 100 */; BV(const BV&) noexcept;
            BV(BV&&) noexcept; ~BV() noexcept; };
inline A mkA(int value) noexcept { return A(value); }
inline BV mkBV(int value = 20) noexcept { return BV(value); }
inline int ctakeBV(BV value) noexcept { return value.v; }
struct W { int v; W(BV b) noexcept : v(b.v + 1000) {} W(int x, BV b) noexcept : v(b.v + x + 1000) {} };
}
```

## Still refused (clang accepts)
- Nested mixed `?:` into a GENERIC CFlat callee is refused ("ternary branches have incompatible types
  't513mix.BV' and 't513mix.A'"); the flat form `gg(k ? mkBV(1) : mkA(2))` works (= clang 1/57, 102/1674).
  clang (`template<class T> int gg(T v)`) gives 1 102 3 3 for (k,j) = 11,10,01,00:
  `int gg<T>(T v) { return v.v; }` / `gg(k ? (j ? t513mix.mkBV(1) : t513mix.mkA(2)) : t513mix.mkBV(3))`.
  Cause: the nested slot claim needs the parameter class before the arms parse; a generic parameter has none
  until deduction from the join.
- A header reached through a wrapper `#include` (umbrella header) refuses even the flat lvalue by-value arm
  `ctakeBV(k ? a : mkBV(3))` (clang 107 107 3 3); the direct import works (pre-existing).
- Nested mixed `?:` into a `std::string` (or other class) parameter whose leaves are non-class values beside
  class leaves stays refused (legacy, pre-existing).

## MIXCOND4 round-2 residuals (measured against the round-1 worktree, frozen master, and clang++)
Repro-only classes (not in the test header), same trace digits as above; value and `t513M3Sequence` are read
right after construction, k=false first, then k=true:

```cpp
namespace rv { using namespace t513mix;
struct W2 { int v; W2(BV b) noexcept : v(b.v + 1000) {} W2(A a) noexcept : v(a.v + 2000) {} };
struct W6 { int v; W6(BV b) noexcept : v(b.v + 1000) {} template <class T> W6(T, int) noexcept : v(6) {} };
struct C10 { int v; C10(A a) noexcept : v(a.v + 10000) {} C10(BV b) noexcept : v(b.v + 20000) {}
             C10(const C10& o) noexcept : v(o.v) {} ~C10() noexcept {} };
struct W10 { int v; W10(C10 c) noexcept : v(c.v) {} };
struct W12 { int v; W12(BV b) noexcept : v(b.v + 1000) {} W12(int x) noexcept : v(x) {} };
}
```
- Local brace initialization `t513mix.W w{k ? t513mix.mkBV(9) : t513mix.mkA(3)};` is refused by both CFlat
  binaries; clang gives `1103/1674` and `1009/57`. This is the separate brace-elements path in
  `MainListener_Declarations.cpp`; round 1's trial expected-type extension added a BV move/dtor.
- `new rv.W10(k ? t513mix.mkBV(9) : t513mix.mkA(3))` gives CFlat `20103/169774`, `20009/5977` on both
  binaries, while clang gives `20103/1674`, `20009/57` (extra BV move/dtor).
- Overloaded by-value `rv.W2(BV)` / `rv.W2(A)` refuses on both CFlat binaries; clang gives `1103/1674`,
  `1009/57`.
- Overloaded by-value `rv.W12(BV)` / `rv.W12(int)` refuses on both CFlat binaries; clang gives `1103/1674`,
  `1009/57`.
- Template-ctor class `rv.W6` refuses on both CFlat binaries; clang gives `1103/1674`, `1009/57`.
- Paren construction `rv.W10(k ? t513mix.mkBV(9) : t513mix.mkA(3))` refuses on both CFlat binaries; clang
  gives `20103/1674`, `20009/57`.
- `new t513mix.W{(t513mix.BV)(k ? t513mix.mkBV(9) : t513mix.mkA(3))}` refuses on both CFlat binaries;
  clang gives `1103/1674`, `1009/57`.

## Count / order (values match clang, no leak)
- Moved lvalue arm `k ? move a : mkBV(20)` with `BV(A a)`: CFlat relocates `a` into the by-value `A` parameter
  (no move ctor, one A dtor), clang move-constructs it. Call argument `ctakeBV(k ? move a : mkBV(20))`:
  CFlat 1674 vs clang 136744 - same as the plain `ctakeBV(move a)` (1674 vs 136744), so not conditional-specific.
  Declaration `BV r = k ? move a : mkBV(20);` CFlat 1674 vs clang 136474 and return
  `BV f(bool k, A a) { return k ? move a : mkBV(20); }` CFlat 1647 vs clang 136447 ARE conditional-specific:
  the plain `BV r = move a;` matches clang (136474).
- CFlat struct temps with a user dtor are not interleaved with C++ temps in reverse construction order:
  `take(mkA(useS(mkS(3))))` gives `ac[syx` vs clang `ac[yxs` (plain calls too; repro: the shape in this line with
  a CFlat `struct S { ~S(){...} }` temp and a C++ temp in one call). Direction: one shared ledger order for CFlat
  and C++ temps.
- A temp in the right operand of `&&` dies at the `&&`, not at the end of the full expression (`1a[xac[yx` vs
  clang `1a[ac[yxx`).
- Lambda arm: one extra move vs clang (pre-existing).
- Residual risk (no probe reached it): hoistArmStructTemps advances the flush mark past a temp
  HoistOwnedStructTempTo fails to hoist (non-entry alloca / dead insert block) - such a temp would leak.

## Cross target
- `--platform win64` cross-compile on macOS refuses EVERY mixed A/B conditional call argument ("no common C++
  type"), defaults or not. Host-native Windows builds accept them, so the cross target loses the converting-ctor
  lookup. Repro: `int r = t513mix.ctakeBV(k ? t513mix.mkA(11) : t513mix.mkBV(20));` compiled with
  `--platform win64 -o x.exe` on macOS.
- MIXRES legs check exact order on Itanium only; on Windows they check value and ctor/dtor balance (the MS ABI
  destroys by-value parameters in the callee, so the order differs by design).

## Box 18 TERNARY 98b1f320e (2026-11-27)
FIXED: count/order of `move a` into a by-value converting-ctor parameter (declaration, call argument, return, plain
`ctakeBV(move a)`): master copied bitwise with no move ctor and no parameter dtor - legs 93164-93170. Newly refused, consistent
with the plain-move rule: reading `a` after `tw(move a)` ("use of moved variable").
Already matching clang on master (stale entries, drop on the next edit): S1, S2, W2, W12, W6, `new W{(BV)(...)}`.
Still open (master = fix): S3 std::string nested join with non-class leaves (clang 3 5 2); `W w{k ? mkBV(9) : mkA(3)}`;
`new rv.W10(...)` one extra BV move via the __cflat_ctor wrapper; paren `rv.W10(...)` refused; --platform win64 mixed call
argument "no common C++ type". Corpus: scratch/repro_keep/ternary/.

## Box 19 MIXRES2 (2026-11-29, parked, no commit)
Re-measured on master 5d2843616 (clang++ -std=c++20, trace digits as above): already = clang, so struck from the lists
above - the nested mixed `?:` into a generic CFlat callee `gg<T>` (3/57, 3/57, 102/1674, 1/57) and
`new t513mix.W{(t513mix.BV)(k ? ...)}` (1103/1674, 1009/57; legs 95343-95356 pin the paren W2/W12/W6 forms).
Root cause of the remaining brace / converting-ctor cells (IR-verified): local brace init and converting-ctor arguments
go through generated C++ wrappers (`__cflat_dbrace_*` from RequestCxxDirectBraceConstructor, `__cflat_ctor_*`) that take
the prvalue by pointer and forward it BY NAME, so the by-value class parameter is move-constructed (one extra move +
dtor). Direct calls (paren exact-class overloads, `new` brace) build in place and match clang. Not ternary-specific:
`W w{mkBV(9)}` gives 1009/5977 (clang 57), `W2 w{mkA(3)}` 2003/1344 (clang 14), `W10(mkBV(9))` 20009/5977 (clang 57),
`W10(mkA(3))` 10003/1344 (clang 14). A fix needs the wrapper to construct the prvalue inside (the producer evaluated in
the wrapper), or the brace-to-paren declaration path to call the constructor directly. Luna attempt 3 accepted the
ternary forms with that same extra move (backed out: values right, counts wrong). Corpus scratch/repro_keep/mixres2/.

## Box 19 MIXRES3 2db4babd0 (2026-11-30, landed)
CLOSED (= clang, value + trace, warm = cold): `W w{k ? mkBV(9) : mkA(3)}` and every brace mixed `?:`; `new rv.W10(...)` extra BV
move; paren `rv.W10(...)` mixed `?:` (was refused) in declarations, `new`, return, call argument, assignment and `.v`; the MIXRES2
cells `W w{mkBV(9)}` (57), `W2 w{mkA(3)}` (14), `W10(mkBV(9))` (57), `W10(mkA(3))` (14) - the converted call / mixed `?:` now
builds the by-value parameter in place. Still open: S3 std::string nested join with non-class leaves; --platform win64 mixed
call argument "no common C++ type"; `takeW({mkBV(9)})` (brace argument to a by-value parameter); `return {..}` into a
non-aggregate class (needs a ruling); a `?:` nested inside the mixed `?:` refused in every position (master-equal).
Corpus scratch/repro_keep/mixres3/scratch/.

## Ruling 2026-12-16 (`return {..}` into a non-aggregate C++ class)

RULED 2026-12-16 (Fable, delegated by the maintainer; PARENT MEANING - C++ copy-list-initialization, clang's verdict - + the
2026-09-04 ruling "return converts like assignment"; veto open): `return {args};` in a function returning a C++ class means the
declaration `T tmp = {args};` built in the return slot: clang picks the constructor, an `explicit` constructor is refused with
clang's text, aggregates keep today's path. Rejected: staying refused (the declaration form already works). Test consequence:
`h9.P2 mk() { return {3, 4}; }` with `struct P2 { int s; P2(int a, int b) : s(a + b) {} };` prints 7 (clang 7); the `explicit`
twin PE is an err_ leg on "clang: chosen constructor is explicit in copy-initialization". NOT decided: `return {..}` into a
CFlat struct with positional values (named-field rules stay), a nested `?:` inside the braces.
Measured 2026-12-16 on master f68c2f7cd: `return {3, 4};` into P2 and PE rc 1 "a return brace initializer requires a struct or
C++ aggregate return"; `h9.P2 p = {3, 4}; return p;` and `h9.P2 p{3, 4};` print 7. Also seen, a BUG not a ruling: the same error
for a real aggregate, `struct AG { int a; int b; };` in the same header, `h9.AG mk() { return {3, 4}; }` (clang accepts).
LANDED box 22 (CXXLIST): `return {args};` into a C++ class builds `T tmp = {args};` in the return slot (P2 7, `explicit` refused with
clang's text, aggregate AG 3 4, copy-only, move-only, std::string, nested, generic, method, lambda; counts match clang++ -std=c++20).
`return {};` into a C++ class is not supported: `return {}` is the return-block form in CFlat's grammar; changing that is a separate decision.
Measured 2026-12-24 (master d6465c93a): it is NOT always refused. `std.string f(bool b) { if (b) return {}; return std.string("x"); }`
compiles and `f(true)` gives "x" (the empty return block does nothing and the function goes on; clang ""). The same with a CFlat struct
`P f(bool b) { if (b) return {}; P q = {a = 1}; return q; }` gives 1. Silent wrong value; at least refuse `return {}` in a function
that returns a value. Meaning `T()` there NEEDS A RULING.
STILL OPEN after CXXLIST (review 2026-12-16, INCOMPLETE, not a regression): a call inside the return braces is moved, not built in place.
`pb.P retcall() { return {plain()}; }` gives c1 cp0 mv1 d2 (clang c1 cp0 mv0 d1), and a class with neither copy nor move constructor is
refused (`return {nm()};` "call to deleted constructor"; clang prints 6). The declaration form `T x = {f()};` builds in place through
`emitBraceCallFallback` / the brace-call capture in MainListener_Declarations.cpp; the return branch in EmitReturnExpression calls
TryEmitForeignCxxAggregateBraceInit directly. Fix: route the return through the same capture (and the MIXRES3 sole-`?:` path once ruled).
Repro probes: scratch/repro_keep/cxxlist/rev/r1/.
CXXLIST2 (box 22): `return {f()};` with a movable class now builds f's result in the return slot (direct and generic: c1 cp0 mv0 d1,
clang equal). STILL OPEN: a class with neither copy nor move constructor (`return {nm()};`) stays refused with "call to deleted
constructor" (clang accepts, prints 6); three attempts (scoped brace-call capture, declaration return-temp recovery, return-slot sret
scope) did not reach it. Notes: scratch/repro_keep/cxxlist2/ (report + matrix).
Also open (same as master): a call through a Lambda local inside the return braces (`return {fn(8)};`) is still moved (c1 mv1 d2; clang mv0 d1).
CXXLIST3 (box 23): `return {f()};` where f returns ANOTHER class now builds f's result in the constructor's by-value parameter, as the
declaration form does (an immovable or move-only argument class is accepted). A struct's own method hiding a namespace function of the
same name is honoured in both forms. STILL OPEN, return and declaration alike, each one extra move with the right value unless noted:
a callee overloaded on class and non-class results (`PO {ov(3)}`; also any unrelated method of that name), a parenthesized call
(`{(f())}`), a closure or generic callee, a callee taking a class argument (`{g(pb.PL(2))}`), an initializer_list constructor,
`{{nm()}}` refused. Also refused, clang accepts: `return {f()};` / `T z = {f()};` where f returns T itself and T has a deleted move
constructor and NO user destructor (`struct F { int v; F(V); F(F&&) = delete; };`); with a destructor it works.
A bare callee that is also a static, generic or C++-base static member of the enclosing struct: the return form uses the old path (right
value); the declaration form `T z = {mk(..)};` still judges by the other overloads (an extra copy, or refused for an immovable T).
