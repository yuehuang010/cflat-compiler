# generic-deduction-multi-arg-struct-and-callable (residue)

Box 19 GENDEDUCE (landed 9e1e9910c, 2026-12-06): generic arguments now deduce structurally from a generic-struct argument
(`firstOf<K, V>(Pair<K, V> p)` called as `firstOf(p)`) and from a callable argument (`callOne<U>(function<U(int)> f)` with a named
function). Repros and probes: scratch/repro_keep/gendeduce/.

- Type: false refusal (residue)
- Severity: LOW

Open:
- A lambda literal passed as the callable (`callOne((int x) => x / 2.0)`) still does not deduce U: needs a ruling on lambda
  return-type inference before it can bind a generic callable parameter.

Closed: the function<> vs Lambda<> identity tie (Box 19 GENFNRANK f71830dec, 2026-12-07): an exact function<> or Lambda<>
argument now picks its own generic overload; a named function argument stays ambiguous.
