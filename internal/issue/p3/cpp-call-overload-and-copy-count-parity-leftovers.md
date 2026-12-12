# C++ call parity leftovers (pre-existing; residue after CALLPAR and CALLRES, fix box 16)

Measured 2026-11-19 against clang++ -std=c++20. Counts are ctor/copy/move/dtor/live digits of cpptw::Twin
(Test/library/cpp_interop_twin.h), read after the scope closes. CALLRES fixed: ordinary lookup plus ADL is one
candidate set - the visible CFlat overloads go into the clang ADL request as deleted stand-ins, so a better C++
candidate binds, a tie is refused as ambiguous and a stand-in's win keeps the CFlat lookup (namespace functions,
function templates and hidden friends; a CFlat generic stands in with its own `template <class T0> f(T0)` shape;
legs CallresTake..CallresGenericShape, Test/errors/err_cpp_adl_visible_ambiguous.cb).

COPYCOUNT (6e9c57ecb, 2026-11-24) fixed items 1 (member set beside a member template, `?:` and prvalue arguments),
2 (non-final reference pack deduces empty: 1010) and 6 (classes without a destructor: defaulted class parameter and
`?:` prvalue arms build in place), legs 13640-13655. Item 3 measured at parity on 6e9c57ecb (6 / 7 11020) and is
dropped. Still open: items 4 and 5 below; `Host2.mr(const C&)` beside a template (37/1 vs clang 137/102); a ternary into
`hov(H)` / `hov(long)` refused "no overload"; PRE-EXISTING (COPYCOUNT review): `ddefp(D a, int k = dprobe())` 250/1023
vs clang 50/1001, an lvalue derived slice with a later write 20506/200 vs 10506/100, unbound by-value functions in a
nested namespace or taking another namespace's class refused, lambda and `const H&` class defaults keep one extra move.
Repros: scratch/repro_keep/copycount/.

Header for the repros below (import it directly):

```cpp
#include "cpp_interop_lastuse.h"
namespace cp
{
    struct Host
    {
        int mix(cpptw::Twin a) { return 10 + a.value(); }
        template <class T> int mix(T a) { return 20 + a.value(); }
    };
    struct PackLead
    {
        int v;
        template <class... A> PackLead(A&... rest, int a, int b) : v(1000 + a * 100 + b * 10 + (int)sizeof...(A)) {}
    };
    inline int pack_lead_value(PackLead s) { return s.v; }
    inline int bump(int* x) { return ++*x; }
}
struct RS { int v = 0; };   // CFlat side of item 4: `struct RS { int v = 0; };`
namespace rv   // item 4
{
    struct W { int v; W(int x) : v(x) {} };
    inline int ty(W, int) { return 2; }
    template <class T> int g1(T) { return 2; }
}
```


4. A visible CFlat overload whose parameter has no C++ spelling (a CFlat struct) disables the joint ranking for
   the whole set, so the CFlat-only pick stays: `int take(RS s) { return 3; }` and `int take(int z) { return z; }`
   beside cpptw::take, `take(x)` gives 1 10010, clang 7 11020. A stand-in for such a parameter needs to know
   whether a native converting constructor takes the argument.
   The same skip applies to a CFlat enum parameter or argument (it would spell as its backing integer and
   tie with an `int` overload): `int ty(W w, long c)` beside `rv::ty(W, int)` called with a CFlat enum keeps the
   CFlat pick, where clang promotes to int. A CFlat generic whose parameters are not bare type parameters
   (`f<T>(T[] v)`, `f<T>(list<T> l)`) or has a defaulted parameter (`gd<T>(T a, T* b = nullptr)` beside
   `template <class T> int rv::gd(const T&)`: CFlat pick 1, clang ambiguous) and a generic not yet instantiated for the call (`g1<T>(T* a)` called
   with a value beside `template <class T> int rv::g1(T)`: refused "no overload", clang 2) are skipped too.

5. ADL through a conversion operator: ADLCONV 14244fd41 (box 19) - when the `__cflat_udc_*` wrapper has exactly one fitting
   C++ target and the by-value class parameter is reached only through a by-value `operator T()`, the caller builds T with the
   copy-init ctor wrapper, destroys it at its own full-expression end (and on unwind) and calls the target directly:
   `observe(cv(u))` = clang 51001 (legs 69901-69913). Left: an `operator T&()` referent into a by-value T still dies in the
   wrapper (71 vs clang 72); two fitting overloads sharing one wrapper (`cs(T)` + `cs(TB)`) and a same-arity template overload
   (`template<class X> int tp(X, X)` beside `tp(T, int)`: 51020 vs 51021; `ts(X*)` beside `ts(T)`) turn the redirect off.
   Pre-existing: `pl(T, long)` called `pl(u, 2)` refused "no overload matches" (literal typed i8), clang accepts;
   `mixr(T, const V&)` with an `operator V&()` argument refused, clang accepts. Corpus scratch/repro_keep/adlconv/scratch/.

