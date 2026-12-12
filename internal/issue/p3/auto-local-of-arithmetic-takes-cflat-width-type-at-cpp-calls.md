# auto local of an arithmetic expression deduces CFlat's width type at C++ template calls

Integer half: Fixed in `cflat/MainListener_Declarations.cpp:MainListener::ParseDeclaration(DeclarationSpecifiersContext*, InitDeclaratorListContext*, ...)`.
Box 19 AUTOSHIFT (9e1e9910c) extended the integer half to shifts, bitwise ops, unary ~ - + and literal `?:` arms
(`auto v = lv << 1` is long, clang decltype). Floating half remains open. Regression coverage: `Test/test_cpp_interop.cb` T58 leg 27070, classified by `Test/library/cpp_t27_ptrdiff.hpp::integer_arith_kind`.

Pre-existing (master same); found by the T58 review 5 (2026-10-06).
- `auto x = l + 1; vv.fwd(x)` deduces long long (clang long).
- `auto x = 1e3 + 1; vv.byv(x)` deduces float (clang double).
- `auto x = 1e3 + 1; vv.fwd(x)` refused: "no overload ... matches [0] float".
T58 carries the C++ arithmetic identity (CxxArithIdentity) on rvalue expressions only; an `auto`
local is typed by CFlat's width rule and loses it. Probes: scratch/repro_keep/t58_rev/rev5/.

Fix direction: decide whether `auto` from C++-identity arithmetic keeps that identity (variable
type = the C++ type, e.g. double / long) - clang oracle per cell; native CFlat `auto` unchanged.

RULED 2026-10-31 (main session, from precedent; maintainer confirmed 2026-10-31), integer half: an `auto` local KEEPS the C++ arithmetic identity
of its initializer - `auto x = l + 1;` is `long` (target long), not `long long`, because C spellings are aliases and primitive identity
matches C++ (ruling 2026-09-10; L-suffix = target long 2026-09-30); `auto` is the expression's type, nothing more. Native CFlat `auto`
over CFlat-spelled operands is unchanged. The floating half (`auto x = 1e3 + 1;` float vs double) is the literal-typing question
DEFERRED 2026-10-13 and is not ruled here. Test consequence: `vv.fwd(x)` with `auto x = l + 1` deduces `long` (accept leg); no leg flips.

Pre-existing, seen in the autoloc review (2026-11-01, master a9e82a96): a direct native call `nf(l + 1)` (`long l`, overloads
`nf(long)` + `nf(long long)`) picks `nf(long long)`, clang `nf(long)`; after autoloc `auto x = l + 1; nf(x)` picks `nf(long)` (main-session
decision: accepted - `auto` is the expression's type and `long` is a C spelling), so the direct call is now the odd one out. Repro
scratch/repro_keep/autoloc/rev_autoloc_nat_direct.cb (main checkout).

NATLONG 2db4babd0 (box 19) closes the native direct-call paragraph above: native overload ranking and a generic `T` take the C
arithmetic identity of the argument, so `nf(l + 1)` picks `nf(long)` like clang (signedness guarded after a test_operators ambiguity).
Left, pre-existing (NATLONG review, 2026-11-30): `nf(lq - lp)` (pointer difference, ptrdiff_t = long) picks `nf(long long)`;
`nu(sizeof(l) + 1)` is ambiguous (clang: size_t = unsigned long overload); `nk(int)` / `nk(long long)` with `l + 1` picks `nk(long long)`
where clang is ambiguous. Corpus scratch/repro_keep/natlong/.
CLOSED by NATLONG2 9e1e9910c (box 19): all three (ptrdiff_t identity for pointer difference, size_t spelling binds
nu(unsigned long), nk(int) / nk(long long) with `l + 1` refused as ambiguous like clang).
Box 19 TERNWIDE review LOW (TERNWIDE landed 9e1e9910c): `typeof(+em)` on an int-backed enum reports the enum type EI; clang int
(value right).
