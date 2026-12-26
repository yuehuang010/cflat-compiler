# Unbound C++ wrapper: residue after T518 (unnamed later writes, wrapper move, refused shapes)

T518 landed: through an unbound C++ free wrapper (anonymous-namespace or out-of-scope header
function), a `default` / call-arm `?:` is produced inside the C++ conditional behind a clang
place guard (the selected callee's parameter must be the arm's own class, read from the bound
wrapper - CSigEntry::conditionalArgumentKinds; a conversion target or an all-`default`
conditional is refused, located). A class lvalue argument that a later non-inert argument names:
- trivially copyable: snapshot at its position, named only when clang's SELECTED callee takes it
  by value (CSigEntry::paramBindKinds) - clang-exact;
- otherwise: copy-constructed at its position behind a decision + live flag; when the selected
  callee takes it by value (paramBindKinds 'v') the call bypasses the wrapper and calls the
  selected callee through its address (generated `__cflat_byval_<hash>` signature + `_fp` getter,
  CSigEntry::selectedCalleeType / selectedCalleeDefaults) on the M4b by-value ABI path, eliding
  into that copy (a `c ? default : x` join elides into the default temp or the copy). One
  construction, in evaluation order, ctor/dtor counts equal clang. A reference selection keeps
  the caller's object and constructs nothing.

The selected callee's address is used for a required nontrivial early copy. A re-readable scalar
default is evaluated by a lazy cached helper, so the direct by-value call still supplies the
selected callee's runtime default. The native CFlat callee case below is fixed and covered by
`T518NativeGlobal`.

UNBDEF round 3: a bare trailing CFlat `default` passed to an unbound free wrapper is an explicit
value with the selected parameter type's default value. The wrapper uses a conversion proxy so
clang can select the overload, then constructs the selected parameter type's default. It does not
omit the argument or use a C++ default argument; ambiguity remains clang's located diagnostic.

UNBDEF round 4 accepts a bare trailing `default` only when clang can identify one non-template
free-function candidate by arity, with a named value / `const T&` / `T&&` slot whose type can be
default-constructed. Same-arity overload sets remain a known gap: the bound twin selects by CFlat's
`default` ranking, while the unbound wrapper reports the located known-target-type error.

```cflat
rv2.o1(1, default) // bound rb2.o1(1, default) returns 100
rv2.o2(1, default) // bound rb2.o2(1, default) returns 1
```

Round 3 also confirmed two refused shapes that the bound call accepts:

```cpp
int ld(int, rv::C, int = 4); // rv3.ld(1, default); bound result 104/101
int mx(int, rv::C);          // beside template<class T> mx(T)
                              // rv3.mx(1, default); bound result 70/101
```

Bound wrapper divergences (pinned as current behaviour, not clang; cflat value/stats, clang in brackets):
- bound non-const mixed `nonconst_lref(false ? default : x, ...)`: accepted 12902/10010 [clang refuses]; leg 51901.
- bound overloaded `refs(false ? default : x, ...)`: 20902/10010 [clang 10702/11020]; leg 51903.
- bound overloaded `refs(true ? default : x, ...)`: 20002/20020 [clang 10002/20020]; leg 51904.
- bound overloaded `refs(false ? x : default, ...)`: 20002/20020 [clang 10002/20020]; leg 51905.
- bound rvalue-ref `rref(c ? default : x / x : default, ...)`: refused "takes ownership" [clang 11702/11020, 11002/20020]; err_cpp_unbound_mixed_conditional_nonconst_lref.cb cases 3-4.

CLOSED (Box 19 UNBRES e00e61cbb, landed 2026-12-06): `ld` and `mx` - a trailing `default` is retried as `{}` behind a proxy gate
(= clang 104 / 70). `o1` stays refused (needs the ruling below).
COPYCOUNT (2026-11-24): o1 / ld / mx are refused "'default' needs a known target type" (clang 100 / 104 / 70;
o2 is ambiguous in clang). Accepting them needs a ruling on `default` against an overloaded by-value target, which
this file does not give - OUT until ruled.

RULED 2026-12-16 (Fable, delegated by the maintainer; PARENT MEANING - clang's verdict for an imported callee - + bridge
transparency 2026-09-17 "a use site does not know bound from unbound"; veto open): a trailing `default` against an OVERLOADED
by-value target means clang's `{}` there, as UNBRES already does for `ld` / `mx`: `rv2.o1(1, default)` over `o1(int, int)` +
`o1(int, C)` is ACCEPTED and returns 100 (clang `o1(1, {})` = 100, the bound twin = 100); a set clang calls ambiguous (`o2`)
relays clang's located diagnostic. Rejected: keeping "'default' needs a known target type" for the unbound form only. Test
consequence: the `o1` cell becomes a value leg (100); `o2` stays an err_ leg on clang's text. NOT decided: `default` in a
non-trailing position of an overloaded unbound call. Measured 2026-12-16 (master f68c2f7cd): bound `h9.o1(1, default)` with
`inline int o1(int a, int b) { return 100 + b; } inline int o1(int a, C b) { return 200 + b.v; }` prints 100; clang `o1(1, {})` 100.

Attempt 2026-12-16 (box 22 CXXLIST, dropped): retrying the whole call with a direct `{}` behind a proxy gives o1 = 100 and keeps ld / mx; preferring
the braced retry's diagnostic at equal scope rank gives o2 clang's ambiguity text. But the same-arity template `o1m(1, default)`, which the ruling
holds out, is then accepted too. Missing: a way to tell that the winning candidate is a template (or a ruling that o1m may follow clang).
