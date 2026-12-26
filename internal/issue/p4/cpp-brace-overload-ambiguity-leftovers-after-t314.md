# C++ brace-overload ambiguity leftovers after T314

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): the call is refused cleanly, never picked wrongly, and an exactly matching function pointer type avoids it.

The function-template ranking issue and the global explicit-template lookup item were fixed in the
BRACETPL round. The following notes remain out of scope.

Cosmetic: the ambiguity list names a member unqualified (`'m'`); Test/errors pins that spelling.

## Ruled 2026-11-10: function name refused on the brace route in declaration order B

A C++ function name against a function-pointer parameter whose type really differs comes back
Unranked, so the braced call is refused. Master picked the rival there only because a tie goes to
the first-declared candidate; the same program in declaration order A is refused by master too.
Ruled acceptable by the maintainer (16 reviewer cells, CVTIE review 5); a clean refusal, never a
wrong pick.

Fixed by BRACE (2c561d55b): pointee-const differences (`const int*` vs `int*` parameter, const at
depth 2, `const int*` vs `int*` return) now pick clang's overload in both declaration orders;
top-level parameter const stays an exact match. Still refused:
- a noexcept difference - the parameter's noexcept exists only in clang's spelling, so there is no
  mapped type to compare;
- a nested (function-pointer) return type - that path has no mapped signature; even the exact
  match is refused.

Shape (the fixed const twin was `g(const int*)` against `void (*)(int*)`):

    inline int f(bool, IL(long)) { return 1; } inline int f(void (*)(int*), IL(long)) { return 2; }
    // f(g, {1, 2}) with g differing from void(int*) only by noexcept or by a nested return:
    // CFlat "ambiguous call to 'f'"

## Box 19 OVBRACE / OVBRACE2 (9e1e9910c, 9e1e9910c)
Closed: the scalar argument beside a brace argument picks the C++ overload clang picks (OVBRACE); an imported const 0 /
constexpr 0 / `false` beside a brace argument is not a null pointer constant, and brace elements are checked for narrowing
against their aggregate field (`ovr({fv}, 1)`, `fa({dv, dv, dv})` refused = clang) (OVBRACE2). By ruling, not open: float /
double into `m(RI, long long)` stays refused (no implicit narrowing at calls, 2026-09-04 / 2026-09-30).
Closed by Box 19 DERIVBR (landed 9e1e9910c, 2026-12-05): an inherited overload called through a derived-class object
with a const scalar beside a brace argument now picks what clang picks (`sd.m({1}, cz)` = 51), and the refusal no longer leaks
the internal wrapper name. Records: scratch/repro_keep/derivbr/, scratch/repro_keep/ovbrace2/.
Closed by Box 19 DIRECTBR (landed 9e1e9910c, 2026-12-06): the same reference-binding ranking beside a brace argument on the
direct (non-derived) C++ receiver - `s.e({1}, ce)` no longer picks E& (wrong code), the s.r / s.c / s.mv false refusals are gone,
and `using B2::h` beside a derived h(long) resolves like clang.
