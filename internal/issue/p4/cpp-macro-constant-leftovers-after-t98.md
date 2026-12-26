# Imported macro constant `auto&&` binding

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): unnamed-enum and comma-expression corners; a named enum or a cast works.

Repro (`rv.hpp` from `scratch/rev_macroleft_opus_repro/`):

```cflat
import cpp "rv.hpp";
extern int main() { auto&& r = EM; return r; }
```

Master and the r1 worktree both reject at `auto&&` with `cannot understand the code at 'auto&&'`;
the matching `clang++ -std=c++20` program compiles and returns 0. The failure happens before the
initializer is visited, so this is not specific to imported macro binding.

Root cause: `cflat/CFlat.g4`'s `declarator` only wraps `directDeclarator`; it has no reference
declarator form. `&&` is available to expression rules, but not to object declarations.

Fix direction: if local reference declarations are supported, add lvalue/rvalue reference
declarators and implement `auto` reference deduction, category, and lifetime handling together.

# Anonymous-enum lvalues into C++ overloads, constructors and templates

Fixtures: `cpp_t98_macro_constant.hpp` (`T98_ANON_VALUE`, `using T98AnonEnum = decltype(T98_ANON_VALUE)`),
review repros in `scratch/rev_macroleft_sol_tmp/`, `scratch/rev_macroleft_r4_sol_tmp/` and
`scratch/rev_macroleft_r5_sol_tmp/` (each `.cb` has a `clang++ -std=c++20` `.cpp` twin).

State after macroleft r7:
- The ENUMERATOR rvalue follows clang (`IsUnnamedEnumValue`, keyed on the enumerator global in
  `cxxUnnamedEnumExpressions_`): brace construction picks the enum constructor (71, a namespaced one 31),
  paren construction of a namespaced class too (31), `T` / `T&&` deduce the enum type (3, 22). Legs 99313,
  99317, 99321, 99322 in `Test/test_cpp_interop.cb`.
- LVALUES behave exactly as on master (value or refusal), every shape: typed / auto / const local, field,
  array element, dereference, pointer copy, `?:` join, any consumer. The alias `T98AnonEnum` is only
  remembered by name (`RememberCxxAnonymousEnumAlias`) and stays the plain integer master maps it to.
  Proof: `scratch/macroleft_r7_tmp/master_parity.sh` (empty output = parity).

ANONENUM 5d2843616 FIXED (40/40 matrix cells = clang, scratch/repro_keep/anonenum/): typed / const / auto / field /
dereference / pointer-copy lvalues keep the enum identity, cv and reference category into C++ free functions, methods,
templates and constructors, namespaced aliases included; free `macroTypePick` overloads pick the enum one; a CFlat
function with an unnamed-enum parameter gets an internal-linkage thunk for clang's `$_N` mangling; display shows the
enum type. ANONVIRT 5d2843616
fixed virtual and pure virtual overloads (vtable dispatch kept); PURECOMBO 5d2843616 stops the incremental vtable
walk odr-using pure virtuals (a pure-virtual unnamed-enum base plus a second C++ class linked only with incremental
off). ANONOVR 5d2843616 spells a `[cpp]` override's unnamed-enum
parameter / result as `decltype(enumerator)` (anonymous namespaces skipped). EMPTYENUM 5d2843616 imports an
enumerator-less enum and a class-template member enum (type-only record), spells override wrappers and the "does not
override" text by the alias. Left, pre-existing: an override of an unnamed-enum method declared in an anonymous namespace
is refused; ANONINT 5d2843616 fixed an int into
`pc(decltype(C1))` / `pc(int)` (cold header parse mapped signatures before the unnamed-enum key; a long lvalue stays refused by
the no-narrowing-at-calls ruling); `SUMAX` displays type 'int' where master showed 'i64'.
The `?:` join and comma bullets below were out of its scope and stay open.

Open before ANONENUM (clang value vs master/branch behaviour, all lvalues; only the `?:` join and comma bullets remain):
- `?:` join of two lvalues (`auto a = A; AT b = B; f(true ? a : b)`): clang `T&&` = `AT&` (21); master
  refuses (namespaced alias) or deduces int. Constructor / `T` / `T&` / variadic twins: clang 61/31/41/51.
- Int deduction through a dereference or pointer copy (`auto p = &x; auto q = p; f(*q)`, `h->a`, `*p`):
  clang deduces the enum (21, ctor 61); master deduces int (29, ctor 69) or fails at link.
- Reference category and const: `T&&` on a typed local is `AT&` (21), on a const one `const AT&` (23); `T&`
  deduces `AT` (11), const `const AT` (12); `C(AT&)` vs `C(const AT&)` constructors pick 51 / 52. Master
  refuses a namespaced alias (`cannot find the type 'ns::(unnamed enum ...)'`) and deduces int for a
  file-scope one (`T98AnonEnum v; macroAnonFwd(v)` is 29, clang 21).
- Comma arguments (`f((0, x))`, `f((0, h.a))`, `f((0, AN))`, `f((0, AN_MACRO))` with `#define AN_MACRO AN`):
  clang `T&&` deduces `AT&` (21) for a variable or field and `AT` (22) for the enumerator or macro. Master
  refuses them all; the branch's C++ comma lowering (ParseTupleExpression) refuses them too ("a comma
  expression ending in a variable or an anonymous-enum value"), the macro by its entry's clang type
  (`CMacroEntry::isUnnamedEnum`). Repros `scratch/rev_macroleft_r6_sol_tmp/comma_*.cb`; legs in
  `Test/errors/err_macro_constant_iref.cb`.
- Free overloads with an anonymous-enum and an `int` parameter (`macroTypePick`): clang picks the enum one
  (81) for the enumerator, the macro and any lvalue; master and the branch refuse ("cannot choose which",
  both spelled `int`).
- An anonymous-enum MACRO (`#define AM rw::AN`) in a C++ constructor call: `C2(AM)` now returns clang's
  value (31) and `rw::C4(RWM)` returns 41, both matching clang. The old link failure
  (`undefined rw::C2::C2(rw::$_0)`) is no longer reproduced. Function templates (`tw(AM)`, macro prvalue) are
  fixed in macleft (identity via the macro global, legs 99318/99319). `std.min`, `retr`, `retf` and
  `make_pair` over the macro fall back to master's int path (legs 99324-99326).

Fix direction: an unnamed-enum lvalue needs its enum identity, cv and reference category spelled from its
storage in every wrapper (the int it is lowered to cannot carry them). r2-r6 tried to track auto slots and
respell wrappers; each round left a shape silently wrong, so that work was backed out in r7. A function with
an unnamed-enum parameter and C++ linkage also needs a generated C++ thunk (clang mangles the type `$_0`).

## Box 19 ANONPICK (landed 9e1e9910c, 2026-12-05)
CLOSED: comma arguments into C++ calls take their last operand's category (`f((0, x))` T&& = AT& 21, const AT& 23, enumerator /
macro AT 22, T& 11, `int&` writes through, sequencing kept); `macroTypePick` picks already matched clang (81 / 85). Still open:
the `?:` join bullet above (a typed + auto unnamed-enum lvalue join stays a temporary; 29 on base, clang 21 - one attempt made it
22 and was backed out). Residue CLOSED by box 19 COMMALV (9e1e9910c): floating-point / class / pointer comma lvalues into C++ calls pass
through like the direct form (58 of 66 cells = clang; rest = direct-form refusals). Still open: brace-init `C c{(0, x)}` / `int y = (0, x)` are CFlat tuples (refused; clang 61 / 51 / 17);
`(k = 5, x)` refused by the assignment-in-arguments ruling (by design). C++ bit-field into `int&` crash: BITREF run (box 19).


## Box 19 BITREF (landed 9e1e9910c) + BITREF2 (landed 9e1e9910c) - residue, LOW

BITREF2 CLOSED the three BITREF leftovers: a bit-field no longer binds `int&&` (`br.rr(b.s)`), an `int&` / `int&&`
pair ranks it as a non-const lvalue and refuses like clang (`br.pk(b.s)`), and the forwarding ternary of bit-fields
(`br.fwd(k ? b.s : b.t)`) is refused. Remaining, both LOW:
- text only: a narrow-word bit-field passed to a forwarding template `U&&` (`rb.fw(n.s)`) says "no overload" instead of
  the bit-field-at-reference message.
- PRE-EXISTING: a C header signed `int s : 4` bit-field argument against an `f(int)` / `f(u32)` pair picks `f(u32)`;
  clang promotes a bit-field narrower than int to int and picks `f(int)`. Related: p3/unsigned-bitfield-no-int-promotion (file closed by Box 19 BITPROM 9e1e9910c).
Design question (not filed): a native `alias` param binds an rvalue (`malias(f.mode + 1)` gives 30, write to a temporary).
