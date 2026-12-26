# C++ by-value prvalue argument gets an extra move in template wrapper

WON'T FIX (maintainer rule 2026-12-24: p4 = tracked, not fixed): values are right apart from one extra move; the wrong-order cell needs a later argument that writes the object being passed.

Status (2026-11-10): the by-value prvalue beside a later call argument is elided into a FREE
function template's parameter when every argument already has its selected parameter's type
(gate: LLVMBackend_CxxRequestFunctions.cpp, exactSelectedParameters). Any conversion among the
later arguments (narrowing, derived-to-base, `?:` of a derived class) keeps the wrapper, so C++
converts it; that path is correct in value but still makes the one extra move master made.

Fixed by PRVARG2 (2c561d55b, 2026-11-24; legs bridge PRVARG block 44697-44720): non-constant scalar default
`int z = side()`, class default `Ev z = Ev(3)` (both built at the call site, after the explicit arguments and after any
converted later argument), string literal bound to `U&&`, operator-named templates (clang's selected-is-operator fact,
cached as "scop", replaces the `.operator` text gate), narrowing / scalar conversions of a later argument, derived-to-base
as the LAST explicit argument, function-pointer / array-pointer defaults (helper type spelled through an alias), and a
repeated call to an already-registered template wrapper. `Sm` (trivial dtor, non-trivial move) already matched clang.
A failed helper request falls back to the wrapper (CxxIncrementalGroup MaterializeReachable lends the TU as CurContext).

Fixed by TDEF (74b15fd1f, 2026-11-26; legs Test/test_cpp_interop.cb 13674-13688): a T-dependent class default
(`const T& r = T(8)`, `T r = T(8)`, `T&& r = T(8)`, `T{}` whose ctor has its own default), free or member template, is
captured as the selected specialization's instantiated default; a later same-class argument bound to `const T&` counts
as exact. A ctor default holding `__builtin_LINE()` / source_location stays on the wrapper (re-evaluation would move it).

Still one extra move or open (clang++ -std=c++20 oracle; probes scratch/repro_keep/prvarg/):

- C variadic template `cvv(T x, int n, ...)` with a later call (m1 d2; clang m0 d1). Blocked: the direct route would
  pass a non-trivial class by value to a C variadic, and the NON-template `nt_cvv(Ev(1), 2, side())` already segfaults
  on master (Ev passed as i32) - that crash needs its own fix first. Scout 2026-12-05 (master 5721567a2): `nt_cvv` no longer
  segfaults, = clang 112/304 (repro scratch/scout1205/cvvabi/cv.cb) - the template route may be unblocked; re-probe `cvv`.
- Member-template calls with a converting later argument stay on the wrapper (m1 d2): legs
  Test/test_cpp_interop.cb 47155 / 47157 pin m1 d2; dropping the `memberTemplate` hold in directConversion gives m0 d1
  but changes those pinned counts (maintainer call).
- Derived-to-base at a NON-last position stays on the wrapper; with a later argument writing the same object it
  gives r=1771 / 1501 vs clang 1051 (order bug, master same). A base with a non-trivial copy ctor stays on the wrapper.
- Member-pointer and reference-to-array defaults, and dependent defaults (`sizeof(T)`, `U::count()`), stay on the
  wrapper (one extra move, values right).
- Converting C++ ctor / `operator int` with side effects as the later argument's conversion stays on the wrapper.
- Non-template twins (pre-existing, not this route): `nt_d2` m2 d3, `nt_ctb` m1 d2, `nt_long` refused where the
  template converts.

Repro for the free template shape (clang m0 d1, fixed m0 d1 when the arguments are exact):

    struct Ev { int value; Ev(int n); Ev(const Ev&); Ev(Ev&&); ~Ev(); };
    template<class T> int free_tmpl(T x, int y) { return x.value * 1000 + y; }
    free_tmpl(Ev(7), next())   // clang: ctor 1 move 0 dtor 1

Deleted or private move ctor (DELMOVE round 2, 2026-11-17): a class prvalue whose copy and move are
deleted or private, passed to a function template (free, explicit or deduced; own or inherited member
template) beside a later call argument, is built in the callee's parameter as clang does. When the
wrapper cannot compile (deleted/private ctor), the call is re-requested with a probe wrapper whose
prvalue is a never-called helper, and the selected callee is called on its by-value ABI with the
prvalue storage as the parameter. A later argument that converts is refused with a located error.
Still open (PRVARG2 2026-11-24: the call-site conversion works, r=7009 with clang counts, but
Test/errors/err_prvarg_deleted_conversion.cb pins the refusal - retiring that err test is a maintainer call): that refusal is a gap, not clang's answer - `free_tmpl(Del(7), longVar)` with an `int`
parameter (clang converts the later argument and accepts) is refused "converts argument 2 at the call";
the wrapper is required for the conversion and the wrapper cannot move Del. Fix direction: spell the
conversion at the CFlat call site (convert the later argument before the direct by-value call).

Member-template route (2026-11-16, fix/mtplelide round 3): an instance member template
specialization is called on its own ABI (receiver first) through the `_fp` getter, which returns
the first word of `&Owner::member<Args>` (non-virtual member pointer), typed with the selected
member's own cv/ref-qualified function type so overloaded and `&`/`&&` pairs pick it. The earlier rounds failed to
link because the getter never value-used the member (an `__asm__` alias, `(void)&X<A>`, or a
folded `m != nullptr`), so CodeGen never asked for its body; once the address flows into the
return value, clang's first-reference lookup emits the in-class instantiation. Neither the
SkippedMember exemption nor the record re-listing turned out necessary (verified by toggling).
The initial route recorded only a non-static, non-virtual, non-operator member template of the
receiver's own class. BASEMTPL extends it to fixed non-virtual bases: clang extraction records the
selected declaration owner, and the call site applies the base adjustment from clang's record
layout. Virtual-base receivers remain on the wrapper path. The member's cv/ref qualifiers stay in
the recorded type and are split off for the receiver-first call type; under MS ABI, class returns
still use the wrapper because sret follows `this`.

Root cause: a call to a function TEMPLATE with a by-value class prvalue argument and a later call
argument (`f(C(7), next())`) cannot build the prvalue inside the wrapper (the later argument's
side effect must run after the construction, canDeferCxxConstruction). The caller materializes it
and passes its address to the `__cflat_tpl_` wrapper, whose body `f(static_cast<C&&>(p0), p1)`
move-constructs the by-value parameter. Non-template free functions and non-template members are
called on the C++ ABI directly and are elided.

Fix on this branch: RequestCxxFunctionTemplateOnce hands free-template calls to
SwitchCxxDirectByValueCall (the selected instantiation is called on its own by-value ABI, as for
free functions), and the call site resolves `__cflat_byval_` names
(MainListener_PostfixExpression.cpp, resolvedName condition). Leg: Test/test_cpp_interop_bridge.cb
PRVARG block (44621-44624) with Test/library/cpp_prvarg_template.hpp. On master: 44622 fails
(move 1, dtor 2) and the two-argument pair form gives move 2, dtor 4.

Repro (free template, master exe moves once; clang++ moves zero):

    struct Ev { int value; Ev(int n); Ev(const Ev&); Ev(Ev&&); ~Ev(); };
    template<class T> int free_tmpl(T x, int y) { return x.value * 1000 + y; }
    free_tmpl(Ev(7), next())   // clang: ctor 1 move 0 dtor 1

Previously recorded (still measured against the master exe): three approaches to the forwarding
wrapper did not change the count; the direct-ABI route above is the one that did.

## Left after TERNELIDE (daa3a99f, 2026-10-30 box 7; Opus reviews, repros scratch/repro_keep/ternelide/ w/x/y/z .cb + .cpp twins, w.hpp)
- Same-class prvalue conditional (and plain prvalue) into `gen<T>(...)`, `function<>` and `Lambda<>` calls: one extra move (indirect /
  generic call path has no elision). Counts balanced.
- Compound assignment with a conditional rhs, `a += (k ? C(1) : C(2))`, is outside the operand gate (not probed against clang).
- `use(C(f(D(1))))`: D destroyed right after f returns (clang: end of full expression). MS ABI: `use2(k ? C(1) : C(2), b)` with a
  throwing copy ctor for b - the first slot is already handed to the callee, an unwind there leaks it (same as `use2(C(1), b)`).
