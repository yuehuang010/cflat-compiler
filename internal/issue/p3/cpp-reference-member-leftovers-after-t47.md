# C++ reference-member leftovers after REFMEM

T47 items: designated init of a C++ aggregate with reference members, literal/rvalue/C++-class-prvalue binding with clang's
lifetime extension, `{ r = move x }`, and nested aggregates landed in REFMEM (1cc0ed5d2). The const array-reference write
(T104) and const C& result ranking already matched clang on master. All below are pre-existing (master behaves the same);
clang++ -std=c++20 is the oracle. Repros: scratch/repro_keep/refmem/ and scratch/repro_keep/t47/.


REFMEM3 (2c561d55b, 2026-11-24) fixed, for the filed shapes: the DIRORD brace form `T t{s, C(2)}` / `{C(1), C(2)}`
(local, declarator, field / param / global lvalue elements, `new T{...}` incl. throw; legs 57015-57021, 57025-57027),
the mutable-reference by-value param `one(R(x)) + cref2(...)` (R dies at the end of the full-expression = clang; locals,
args, aliases, CFlat globals, `RC(C&)`; legs 57120 / 57121) and the extra copy + destroy of a class prvalue element into
an aggregate WITH a reference member, plus its throw-path leak (legs 57022-57024). Still open from those items:
`{s, C(g())}` / `{s, side(), C(2)}` / `{s, bump(s), C(2)}` element order is fixed by BRACEORD (box 18, legs 57140-57153:
later scalar calls run inside the brace wrapper after the copy of an earlier class lvalue); calls it leaves in the caller
keep master's order: `{move s, bump(s), C(2)}` 402 (clang 102), a defaulted-argument callee, a method on a C++ global,
a CFlat global by reference, `{s, side(), C(x++)}`, a template callee, AR3 `const C&` member temp (72 2 11 vs 11 72 2),
aggregate `AC4{s, bump(s), s, C(2)}` 4042 (clang 1042) - probes scratch/repro_keep/braceord/; TRR / TRV / overloaded TP / converting `{C(1), D(2)}` keep
master's extra move; a positional `T(args)` element with a class-prvalue argument keeps master's path (+1 move, T copy);
overloaded `(C,C)` / `(int,int)` ctors; `R(b.f)` / `R(arr[i])` / `R(*p)` / C++ global / C++ field are fixed by REFMEM4 (2c561d55b, legs
57122-57132; a C++-global index `garr[gidx]`, a side-effecting index and mixed-arg ctors `RC2(K&, int)` stay eager); the bound temporary of a ref-member aggregate is destroyed before the member (33 32 vs clang 32 33); a
ternary temporary bound to a reference member is not lifetime-extended (REFMEM3 review, master same).
Repros: scratch/repro_keep/refmem3/.
1. Positional base/member-aggregate reference members landed REFBASE (ef83ffa02). The array alias residue landed REFRES
   (5344802ed): 1-D and 2-D arrays, fixed-array fields, and globals now preserve aliases in brace-elided and fully braced forms.
   A C++ class prvalue element (`T(3)`) into an aggregate member inside an elided range is built in place since
   BRACEPRV (aggregates without reference members). Remaining pre-existing residue (master behaves the same): a
   converting element into a class-type member inside an elided range runs the ctor after later elements
   (12345769, clang 12374569; not reproduced in the REFMEM2 shapes, original repro lost); the same prvalue element into an aggregate WITH a reference member still makes the
   extra copy + destroy (BRACEPRV keeps the temp path there, a placement-new wrapper would end a bound temporary early).
2. Function-reference members landed REFFN (ef83ffa02): a named function or an existing C++ function reference binds, a
   function-pointer value is refused. RULED 2026-10-29 (main session, from precedent; maintainer may veto): `{ &f, 5 }` and `{ (function<int(int)>)f, 5 }` stay ACCEPTED - working
   as intended (T478: `&f` on a named function is the function value; no runtime risk; clang's pointer-prvalue refusal is a
   spelling rule). No err leg. CLOSED (REFFN2 probe 2026-12-03, = clang on master since REFPARAM 98b1f320e): a function template
   specialization `q.tf<int>` and a ternary `c ? f : g` element. REFFN2 (stack77 07cfa11cd, landed) closes the template-id ternary arm, `new FR{...}` / `new FR(...)`, named `new FR{ f = ... }` / `new IR{ r = x }`, and
   `IR(x, 2)` now aliases x. Open (= master): the `int&` rvalue refusal names `__cflat_dbrace_<hash>`; `new IR(5, 2)` says "no constructor
   taking 2 argument(s)"; `new AGS{ Tr(3), 2 }` (class member) refused, its paren form +1 move; a function name into a C++
   `int (&)(int)` parameter refused - CLOSED by FNREFARG (stack80 07cfa11cd; also call results returning a function
   reference, refs to function pointers refused). C++ ctor taking `int (&)(int)` / `int (&&)(int)` CLOSED by FNREFCTOR (stack82;
   member fn refs located by a constant-offset walk over the _Z global record, unions refused). FNREFCTOR residue: a fn-ref
   member reached through a union (`union U1 { SF s; long x; }; ghus.u.s.f`, anonymous-union `ghau.s.f`) refused at C1/CR
   (master/clang 203; fix: at a union accept when every pointer-typed member at the offset is a fn ref, or carry the declared
   field type from the member access). FNUNION (box 19, no code): NOT A RULING (rule-issues 2026-12-05: there is no surface question here - the expected
   values are clang's; carrying the declared C++ member type on TypeAndValue, with the --init round-trip in the same change, is
   an implementation choice the implementer makes; schedule it as an opus-tier fix) - clang and CFlat dedupe the record layouts
   (`ghus`/`ghuq`/`ghau` all load as one {i32, union.anon} whose union is a single pointer member), so no IR/offset walk can
   separate `u.s.f` (fn ref) from a fn-pointer sibling `u.q`; a fix needs the declared C++ type of the member-access chain on
   TypeAndValue (+ --init round-trip). Probes: scratch/repro_keep/fnunion/. NBCONST (stack86 5721567a2): a nested brace that drops const into an
   `int&` aggregate member (`ttake<RA>({get().value})`, `CRA({get().value})`, temp / new / overloaded) is refused = clang. Open (=
   master, NBCONST / KTPAR reviews): NESTAGG (stack89 5721567a2) CLOSED `takeOutI({{get().value}, 1})` (51) and `LRI({{kc}, {kc}})` (27); NESTAGG2 (stack93 5721567a2) CLOSED `{{}, 2}`,
   three-level nesting, base-class aggregates (bases first), array members (incl. brace elision), non-explicit-ctor members = clang. Was: `takeOutI({{get().value}, 1})` refused "scalar values of one type" (clang 51); `LRI({{kc}, {kc}})`
   refused (clang 27); refusals through `__cflat_tpl_<hash>` wrappers printed the raw name - CLOSED by TPLNAME (stack90 5721567a2: owner names) +
   CANDLIST (stack90 5721567a2: candidate lists print `owner(<generated wrapper: parameters omitted>)`; residue low: the member brace
   candidate site is unregistered, the declared signature is not recovered, Call arguments are omitted); CREFID (stack87 5721567a2) closed the identity cell (a nested lvalue element binds the caller's object = clang); a `const int&` member binds the wrapper's by-value copy, not the caller's object (identity 5 vs clang 15). CGSIB (stack90 5721567a2) + CGSIB3 (stack90 5721567a2, cache 429) CLOSED the const PLAIN
   argument beside a brace list into `int&` (`C2({1}, kc)`, `fb({1}, kc)`, const CFlat locals/globals/members/enums refused = clang);
   residue low: a static const member and an enum keep clang's generic wording. DECLREF (stack91 5721567a2, cache 430) CLOSED the decl/new
   sibling slot index (`p3` undeclared) and const-pointee siblings at `const T*` (refusal names the user's argument + C++ parameter).
   DBRREF (stack92 5721567a2, cache 433) CLOSED the direct-brace `const T&` sibling copy (identity = clang) and the free-function
   brace hidden 'p1' name. MBRNAME (stack95 5721567a2) CLOSED the method brace `m.m({1}, q)` 'p2' / argument 3 text (user argument + declared C++
   name, instance / static / pointer receiver). DIAGARG (stack104 9e1e9910c) CLOSED the expression argument
   printing '<argument>' (source text now) and the INHERITED method brace call with a const pointee (`d.m({1}, q)`, same text as
   the direct method); inherited pointer receivers `pm->m({2}, px)` now accepted like clang. XHDR (stack94 5721567a2, cache 436) CLOSED the cross-header folded C++ global in a brace wrapper
   ("undeclared identifier"; RegisterCGlobals records the group before every skip, import-order independent). FNREFMEM (stack100 5721567a2) CLOSED `ghrr.f` R(&&),
   virtual-base `gdv.f` (dynamic vbase offset), unnamed-struct `gan.s.f`, prvalue `mk().f` into ctors (= clang; taker / ownership
   sinks stay refused by ruling). Pre-existing: a CFlat `alias function<>` struct field (lambda or fn pointer) into
   `fnrefctor.CA(h.g)` compiles and crashes rc 139: `import cpp "cpp_interop_ref_member.h"; struct H { int k = 0; alias function<int(int)> g; };`
   `function<int(int)> fa = (int x) => { return x + 2; }; H h = { k = 1, g = fa }; fnrefctor.CA c = fnrefctor.CA(h.g);` (also
   with `fa = fnrefctor.fp1`); clang refuses the twin (int (*&)(int) field into int (&)(int)). Open (= master): int(*&)(int) member into a fn-ref
   param, `CP(gref)`, alias of getr()/getpr() into C1/AR brace or CR ctor CLOSED by ALIASFN 5721567a2 + ALIASFN2 9e1e9910c (stack103: an
   alias bound to a C++ function reference - global / member / name / `*fnptr` / call result / alias - is marked from its source
   and passes the code address; getpr refusal kept; the alias-param crash, `*gfpr` rebind and ternary into C1 CLOSED by ALIASFN3 9e1e9910c +
   ALIASFN4 (9e1e9910c); residue by ruling (b): y_dereflocal_rebind, N1, N8); `AP{gar.f,1}` crash CLOSED by APGARF (stack97 5721567a2: C++ function-reference member AND global reads no longer
   load through the code address - AP brace, `a.p =`, direct call, `fc.gref(3)`, `CP(fc.gref)` = clang). Also open: `take(*gfp)` / `CR(*gfp)` refused (clang 203),
   a stored C++ fn ref into `&&` ("takes ownership"). REFDIAG (stack81 07cfa11cd) names the member in the `int&` rvalue refusal,
   accepts `new AGS{ Tr(3), 2 }`. Paren `new AGS(Tr(3),2)` +1 move CLOSED by AGSMOVE (stack84 5721567a2); "argument N" counts flattened
   leaf elements under nested braces (wording). Repros scratch/repro_keep/reffn/, scratch/repro_keep/refdiag/.
3. Refused contexts landed REFCTX (483f3b83d): global, `return { r = x }`, call argument, CFlat struct field, array
   element names. Residue (conservative refusals, clang accepts; repros scratch/repro_keep/refctx/): return binding to
   `*p` or `hp.g` through a raw pointer parameter (pointee lifetime untracked), a global binding `{ p = *gptr }`, a
   global whose referent is a non-scalar temporary (clang 73), a field default binding another field of the frame
   (clang 9). Return-gate escapes (named local, nested brace, copies, ternary joins, branch/loop writes, call results)
   landed REFESC. Remaining unsound spots, accepted and dangling on master too (repros in the REFESC reviews):
   - a pointer argument loaded from a frame local (`int* p = &x; auto a = rvh.mkp(p); return a;`) is not traced;
   - a CFlat callee is trusted: `mkc(int* p) { rvh.R a = rvh.mkp(p); return a; }` called as `return mkc(&x);`;
   - a write through a lambda capture is not tracked (a Frame write inside the lambda is missed; the mirror Stable
     write is a conservative refusal).
   A lambda returning the aggregate lacks return-type inference (r13).
4. Full-expression temp destruction order landed DTORORD (483f3b83d). Pre-existing residue found by its reviews (master
   behaves the same; repros scratch/repro_keep/dtorord/):
   - Alias of a temporary landed ALIASTMP (483f3b83d): the temp is extended to scope end; an alias of a reference that may
     come from a temporary is refused. RULED 2026-10-29 (main session, from precedent; maintainer may veto): STAYS REFUSED (same policy as the 2026-09-24 &ref() gate; escape =
     name the temporary first, `C c(2); alias r = pickref(c, 0);`). Optional refinement: honour clang `[[clang::lifetimebound]]`
     when the callee carries it; never inspect inline bodies. `alias r = pickref(C(2), 0)` (clang 7) stays refused. Pre-existing: `alias r = *C(6).ptr();` (raw-pointer provenance) dangles.
     Repros scratch/repro_keep/aliastmp/.
   - Brace form residue (DIRORD r2): `T t{s, C(2)}` with `s` a C++ class lvalue still differs from clang. The aggregate
     brace route (TryEmitForeignCxxAggregateBraceInitFields -> RequestCxxDirectBraceConstructor ->
     CreateOverloadedFunctionCall) copies `s` after `C(2)` is built, and the wrapper takes class prvalues by move.
     Probe (fixture dirord, Test/library/cpp_interop_lastuse.h): `T t{s, C(2)}` prints `c1 c2 k1 m2 T d2 d1 d2 ~T d1`,
     clang `c1 k1 c2 T d2 d1 ~T d1`. An all-prvalue brace `T t{C(1), C(2)}` also differs (`c1 c2 m1 m2 T d2 d1 d2 d1 ~T`,
     clang `c1 c2 T d2 d1 ~T`), so the fix needs prvalue elision into the brace wrapper's by-value parameters as well as
     the copy-at-position. The paren direct-constructor cells (local, field, param, global, new; with and without
     throw) now match clang (DIRORD r2, Test/test_cpp_interop.cb DIRORD legs 57001-57014).
   - The reviewed `tone<T>(T)` free-function template path now uses the direct-construction guard. The guard stays
     off member-template wrappers: broadening it changed `PvHost::byVal(PvCount<T,F>)` from the existing no-move
     prvalue route to an extra move (`Test/test_cpp_interop_template.cb`, leg 2856). That member path matches both
     master and clang when kept on its prior route.
   - By-value param whose ctor takes a MUTABLE reference (`struct R { int v; R(int& x) { x += 100; ... } }`) is
     still constructed eagerly, so it dies inside the call (BVPARAM2 kept the eager branch on purpose,
     directConstructionHasMutableRefParameter, MainListener_PostfixExpression.cpp ~14124): `one(R(x)) + cref2(C(2), C(3))`
     with R printing 300 + v on ctor / 330 on dtor and C c<v>/d<v> as above gives `300 52 330 2 3 60 33 32`, clang
     `300 52 2 3 60 33 32 330`. Values and reference identity are right (x 7 -> 107).
   - A conditional mixing a prvalue and an lvalue arm (`c ? D(1) : y`) is refused; clang accepts.


## Box 18 REFPARAM 98b1f320e (2026-11-27)
FIXED (= clang value + event order, legs test_cpp_interop.cb 57160-57189, RefparamBraceOrderLegs):
- item 1: `{move s, bump(s), C(2)}` 402 -> 102 (moved named object takes the BRACEORD copy-at-position slot as a MOVE; also on
  `new K{...}` / `new K(...)` and the paren declaration, source marked moved after the ctor; copy-only class falls back to its
  copy ctor, a deleted `T(T&&)` keeps master's late path); `AC4{s, bump(s), s, C(2)}` 4042 -> 1042 (later class lvalue element
  and `.` member paths quiet in aggregates); `{s, side(), C(x++)}` order (x++ on an unreachable local is quiet).
- item 2: `c ? fn1 : fn2` element accepted (select/phi of named functions; function-pointer arm stays refused);
  `bo.q.tf<int>` / `lq.tf<int>` object-qualified static member template binds (`&bo.q.tf<int>` accepted like master's
  `&bo.Q.tf<int>`; clang refuses both).
Already = clang (drop): `c ? D(1) : y`, TernRef.
Still open (master = fix unless noted):
- bound temporary: AR3 `{s, side(), C(2)}` with C(2) bound to a `const C&` member (72 2 11 vs clang 11 72 2); ARM `{C(2), C(3)}`
  extra copy+dtor (2 3 22 32 vs 2 3) - needs a caller-owned extended temp built inside the wrapper.
- BRACEORD residue: AC3 `{C(4), side(), s}` extra move; `{move mk(3), side(), C(2)}` call-result temp early;
  `{s, bumpi(x), x++}` and `C(x++)` after `&x` keep master order. REFCALL 98b1f320e FIXED: ordinary call
  `takeV(move u, bump(u), C(2))` (702 -> 402, all ordinary call forms), C++ / CFlat global brace paths (8082 -> 5082,
  802 -> 502, `bo.gh.s`, static members), later call taking `&h` / `&h.s` / `&s` / `&gs` on a pointer-free object (legs
  57190-57209). Still late (master = fix): `p_ptr`, `p_arr`, `p_hr`, `p_this`, `p_fieldinc`, `bo.hrg.s`, `*bo.pg`, `bo.rg`;
  function templates, ctor-as-expression `T3(move u, ...).sum`, native CFlat functions taking a C++ class by value,
  converting argument `D(2)`, derived into base parameter, `W(C&&)` converting param, by-value `operator<<` operand;
  thread_local C++ global dynamic initializer never runs (602 vs 2); `takeDR` `const C& = gs` default two extra moves.
  Corpus scratch/repro_keep/refcall/.
- extra moves: T `{C(1), D(2)}` +1; AT / TT `{T(C(1), C(2)), 3}` +2 moves / extra T dtor; TO with (C,C)/(int,int) ctors
  `{s, C(2)}` 2 11 22 48 (11 2 48), `{C(1), C(2)}` +2.
- `T3{move s, peek(s), C(2)}` refused "use of moved variable" while the aggregate form is accepted.
- ternary function element with mismatched signatures / overloads / template-id arm (`k ? bo.tfree<int> : bo.fn1`, clang
  accepts) refused; since DIAGLEAK 98b1f320e the message names the element, class and demangled arms (no internal wrapper
  name). Other paths that can still print a `__cflat_` wrapper name: the `C++ brace constructor call ... (clang: ...)` and
  `C++ initializer_list ... (clang: ...)` lines, and `no overload of '{}'` when the callee is a brace wrapper.
- deleted-move class `new TDV3{move s, ...}` accepted (clang refuses "call to deleted constructor"), leg 57189 pins master.
- item 3 refusal residues (`{r = *p}` return, global `{r = *gptr}`, global `RR{C(73)}`, field default `{r = a}`): refused,
  clang accepts - need a ruling.
- item 4: `R(garr[gidx])`, `R(arr[i++])`, `RC2(k, 5)`, `one(R(x))`: TWO R objects (dtor inside the call and at the end; clang
  one) - the single-early-dtor description above is stale; `alias bo.CP r = *bo.CP(6).ptr()` dangles (same UB as clang).
Corpus: scratch/repro_keep/refparam/ (refparam_matrix.md, briefs/refparam_report.md, rev_refparam/).

## Box 18 CXXCALL 98b1f320e (2026-11-28)

Closed: thread_local C++ globals (external, dynamic) initialize on first use through a `__cflat_tls_<hash>` accessor
(every CFlat use routed, "tls" request-cache key); `&tls` in a CFlat scalar or brace/array global initializer refused.
`move u` into a derived->base by-value param, a `W(C&&)` / `W(const C&)` converting param (trivial-dtor targets
included, deleted copy built in place) and a by-value `operator<<` / `>>` left operand moves at its position.
Open (master-equal, corpus scratch/repro_keep/cxxcall/rev_cxxcall/cases/): function template callee `tt<T>` / `ttW<T>`
late (702 vs clang 402, conv.cb); `takeO(move u, ...)` picks `(int,int,int)` over the W overload (7 vs 402, conv3.cb);
member `MO::operator<<(int)` with `(move u) << bumpMO(u)` gives 0 (clang 70, sMO.cb); `operator int()` on `move u`
late (702 vs 402, convI.cb); trivially copyable source into a converting param late (needs a trivial-source slot kind);
lvalue (no `move`) copies late (WLv/WLvT); `static inline thread_local` members, internal `static thread_local`,
`thread_local const C` / `thread_local int` unbound.

## Box 18 CXXCALL2 98b1f320e (2026-11-28)

Closed: a qualified C++ free-function set with a by-value overload refused at registration and a class argument no
visible candidate takes directly is ranked by clang (takeO picks W, 402; ambiguous sets refused like clang), and
CFlat's per-argument rules (no implicit narrowing incl. double -> float, `move x` into an lvalue ref) run on clang's
pick; `move u` as the implicit object of a member operator is only marked moved (70); the first call to a deduced
template and `operator int()` on `move u` convert at the argument position; throws from the early-convert routes
unwind only the cleanups live at that point (also the CXXCALL bound route). Open (master-equal, corpus
scratch/repro_keep/cxxcall2/): lvalue (no `move`) copies / conversions late (TplLv, TILv, OvlLv, OvlTmp, wtmp);
template + operator int (TITpl); trivially copyable source into a converting param (r2conv TSrc); `(move u).sink()`
extra copy (i2ms); the template-sibling clang route skips the pick check (i1nar3 / i1refmt accepted);
`operator const int&()` into a double param module verify "Invalid bitcast" (r2opOpRefDM/DL); `operator bool` /
`const int&` on a plain u late (r2opOpBoolL, r2opOpRefL).

## Box 18 CXXCALL3 98b1f320e (2026-11-28)

Closed: the template-sibling clang route now runs the CFlat pick check on clang's pick (free and member calls): `i1nar3`
narrowing and `i1refmt` (`move u` into `const C&`) refused like the non-template call; `operator const int&()` (and the
other scalar-reference conversion operators) into a different scalar loads the referent, then converts (`r2opOpRefD`,
`r2opOpRefDM` = clang; master failed module verification or used the address as the value).
Open (master-equal, run CXXCALL4 in flight): lone function template skips the check (`t1(2.5, 3.5)` 903); explicit template
arguments accept narrowing (`ex<int>(3.5)` 8003); lone `cro(move c)` into `const T&` accepted (5104); static member template
sibling `rq.X3S.s(4, 3.5)` accepted (extractor records no callee type for static methods); `operator const double&()` into
a `const double&` param, `operator const E&()` into int / double, `operator int* const&()` into bool say "no overload
matches" (clang 40 / 30 / 20). Still open, outside CXXCALL4: `r2opOpRefDL` (conversion on a plain `u` runs late, 702 vs
clang 402, same as `r2opOpRefL`). Corpus scratch/repro_keep/cxxcall3/.

## Box 18 CXXCALL4 98b1f320e (2026-11-28)

Closed (all master-equal before): every clang-picked C++ template specialization (lone template, explicit template
arguments, static member and const member siblings) runs the CFlat pick check - narrowing on a non-deduced parameter and
`move c` into `const T&` refused; parameters from a deduced template parameter are skipped (arity-matched templates
only; a name inside a nested-name-specifier `id<T>::type` is not deduced). The static method callee type is recorded in
CClangExtract and carried in the cache. Reference conversion operators: `operator const double&()` into a `const
double&` param aliases the member (90 1 = clang), `operator const E&()` into int / double, `operator int* const&()` into
bool = clang; an enum result never reaches a different enum's parameter. Open, master-equal: two same-arity templates
`fs(T, int)` + `fs(T, T*)` still accept `fs(2.5, 3.5)` (the second's `T*` marks b deduced - needs per-parameter
dependence bits from the picked primary template); `fp(Ts..., int b)` with `fp(2.5)` refused (clang 2); `operator const
E&()` into a `const E&` param refused (clang 1); `operator double&()` into `double&` refused (clang 75); enum result into
bool (no ruling); CFlat's by-value vs `const T&` tie-break where clang says ambiguous (ovPlain / ovLit). Corpus
scratch/repro_keep/cxxcall4/.

## Box 18 CXXCALL5 98b1f320e (2026-11-28)

FIXED: only the template clang picked marks deduced parameters (same-arity template sets); a pack before the last
parameter (`fp(Ts..., int b)`) takes no argument; `operator const E&()` binds `const E&` and `operator double&()` binds a
non-const `double&` parameter, with the object's cv picking the operator (a const object reaches only `operator const T&()
const`) and the 3.2.6 const-vs-non-const reference tie-break against a sibling through the same conversion function
(legs 57234-57274). Ruled change: `fi(T, type_identity_t<T>)` / `fq(T, remove_reference<T>::type)` with `(2, 3.5)` now
refuse (non-deduced int parameter, no-narrowing ruling; master = clang 23). Still open (master-equal): `fp(2.5)` refused by
the no-narrowing ruling (closed by ruling, no code); `operator int()` into a by-value enum accepted where clang refuses;
`fp<int>(1.5, 2)` accepts 102; two ovm message texts; `ovm(d)` on a double lvalue gives 2 where clang is ambiguous (const
double: 2 vs clang 1); `ovd` with a CDC / const CDMC argument refused (clang 2); template `operator T&()` into `double&`
refused (master fails module verification, clang 175). Corpus scratch/repro_keep/cxxcall5/.

## Box 18 CXXCALL6 98b1f320e (2026-11-28)

FIXED: a C++ class converting only to an arithmetic type (`operator int` / `double` / `bool` / `const int&`) no longer
reaches a by-value C/C++ ENUM parameter (scoped too), at declaration init or at `(E)u`, matching clang, with a specific
single-candidate message; a CFlat-declared enum keeps implicit int -> enum (guard leg 57278); a pack element fixed by an
explicit template argument counts as not deduced, so `fp<int>(1.5, 2)` refuses under the no-narrowing ruling (header
cache version 367); `ovm(double)` / `ovm(double&)` on a mutable double lvalue is ambiguous like clang (const double
picks 1); a template `operator T&()` binds `double&` through a reference-returning wrapper (175). Legs 57275-57278, five
blocks in Test/errors/err_cpp_refused_overload_ambiguous.cb. Not changed by ruling: `ovd` with CDC / const CDMC (every
differing shape narrows double -> int). Still open (master-equal): `operator E()` into `takeEi(E)` / `takeEi(int)` gives 2
vs clang 1; `ovmc(double)` / `ovmc(const double&)` on an lvalue picks 2 vs clang ambiguous; a single-candidate `wr()` into
`double&` accepts a const double; `e = u` (class with `operator int()` assigned to an enum) accepted; a temporary receiver
into `double&` through the conversion-template wrapper refused with the internal `__cflat_convop_` name (clang accepts).
Corpus scratch/repro_keep/cxxcall6/.

## Box 19 CXXCALL7 landing (2026-11-28)

FIXED: a const scalar / enum lvalue binds no non-const arithmetic or enum `T&` (single candidate names the const value);
`e = u` into a C/C++ enum takes only a conversion to that enum; `operator E()` / `operator const E&()` rank as identity
second conversion (beats promotion to int / long / double siblings); a temporary receiver of a conversion template calls an
rvalue-receiver wrapper twin; a `mutable` member and its subobjects of a const object is not a const source and picks `int&`
over `const int&` (master picked `const int&`) - legs 57279-57285, six refusal blocks.
CLOSED (Box 19 LVAMB e00e61cbb, landed 2026-12-06): the PBYVAL lvalue ambiguity below. Was: still open, RULED 2026-12-05 (ambiguous like clang; the ruling paragraph is item 23 of cpp-crash-hunt-leftovers-after-cxxcrash.md,
buildable from the parked PBYVAL patch): `ovmc(double)` / `ovmc(const double&)` on a double lvalue picks 2, clang says ambiguous: the fix
(built, backed out) turns legs 65065 / 65066 (MIX18 r3 "identity binds keep master's pick") into ambiguity errors;
  Box 19 PBYVAL (2026-12-01) rebuilt it: drop the folded-const requirement in `scalarValueConstReferenceMix`
  (LLVMBackend_Overloads.cpp ~7088), mirroring the ctor `exactLvalueMixes` rule. Note the master pick is DECLARATION-ORDER
  dependent: `gi(const int&)` declared first -> lvalue picks const& (leg 65065); `pbyval(int)` declared first -> lvalue picks
  by-value. The literal / rvalue rows (by-value beats a materialized const& temp) are a separate RULING and stay. Parked patch
  + legs: scratch/repro_keep/pbyval/pbyval_parked.patch (new err_cpp_byvalue_ref_ambiguous.cb, cpp_pbyval.hpp, 99062-99067);
  only 65065's int/char/short/long long identity lvalue legs block it. PROPOSED: refuse like clang, retire 65065 to an
  expect_error (65066 literal keeps 2).
`operator T&() &&` on a temporary stays refused (clang 1); `takeEi(CEI)` with operator E and operator int is refused with a
different text than clang's ambiguity; brace init `K k = { c };` with const `c` and `K(int&)` is accepted (pre-existing,
clang refuses). Corpus scratch/repro_keep/cxxcall7/.

## Box 19 CONSTCTOR (2026-11-29)
FIXED (= clang): a const scalar / enum lvalue no longer binds a C++ non-const `T&` constructor parameter through
copy-initialization (`K k = c;`), brace (`K k{c}`, `K k = {c}`, multi-element `K2 k{1, c}`), `new`, field initializers
and converting construction - a located "binding drops 'const'" error, unless another public constructor with a viable
implicit conversion (an enum parameter only from that enum) takes the value (then the pick is master's). Legs in
Test/errors/err_cpp_constructor_cv_ranking.cb, Test/test_cpp_interop.cb (CxxCtor*Forms, 57286-57288).
Still open (master-equal, clang `++ -std=c++20` picks the const-friendly constructor; CFlat picks `int&`, writes through the
const): brace / copy-init into an overload set `K(int&)` + `K(const int&)` (46 vs 56), `K(int&)` + `K(bool|double|long|
unsigned long)`, `KO3(int&, int)` + `KO3(const int&, long)`; nested `{c, {2}}` into `K5(int&, int)` binds silently (the
check skips nested elements); template `T&` constructors refuse a const scalar in copy / paren / `new` forms clang accepts;
`pr.takeKO(c)` (C++ by-value class parameter from a const int) refused, clang accepts. Corpus scratch/repro_keep/constctor/.
Scout 2026-12-05 (master 5721567a2): `takeKO(c)` = clang 56 and the template `T&` ctor with a const int = clang 76 76
(scratch/scout1205/constko/ko2.cb, ko3.cb); still open: `K k = c;` / `K k = {c};` into K(int&) + K(const int&) give
56 46 149 c=99 vs clang 56 56 56 c=6 (wrapper spells arg<P_0, int &>; repro scratch/scout1205/constko/ko.cb + ko.h + ko_twin.cpp).
CLOSED by CONSTKO 9e1e9910c (box 19): `K k = c;` / `K k = {c};` with a const int / enum or a folded const global now
picks `K(const int&)` (= clang 56 c=6); legs CxxCtorOverConstCopyForms (test_cpp_interop.cb ~57294).
CLOSED by CONSTENUM 9e1e9910c (box 19): a C++ enum through a converting / aggregate constructor `T{v}` (brace elision) matches
clang (38 cells); a private-member non-aggregate is refused and bool / char narrowing refused (= clang). Records scratch/repro_keep/constenum/.

## Box 19 NEWAGG / NEWAGG2 (NEWAGG landed 9e1e9910c, NEWAGG2 landed 9e1e9910c, 2026-12-06) - residue
CLOSED: a scalar into a C++ aggregate field (`struct ADB { double d; }`) is built as `f{v}` at every brace site (local, `new`,
call argument, return, default argument, method / function<> argument, array element, field default); an aggregate with a
ctor/dtor member (`struct AGD { DC dc; int k; }`) is accepted with clang's ctor/dtor counts; narrowing (mutable int into a
double member, const 300 into char) is refused like clang.
CLOSED by Box 19 AGGARR (landed 9e1e9910c, 2026-12-06; see the AGGARR section below) - was: a scalar into an ARRAY field of C++ aggregates stored raw bits (array fields skipped
EmitCxxAggregateScalarInit). CFlat "2.96439e-323 0", clang `{.arr = c}` "6 0". nh.hpp is `namespace nh { struct ADB { double d; }; }`:
```cflat
import cpp "nh.hpp";
import "cruntime.cb";
struct HA { nh.ADB[2] arr = default; };
extern int main() { const int c = 6; HA h = {arr = c}; printf("%g %g\n", h.arr[0].d, h.arr[1].d); return 0; }
```
Open, LOW (existing CFlat rule): `fa({g = c})` with H holding a C++ field with a user copy ctor is refused "cannot pass struct
'H' by value ... must be a variable, a field or another addressable object"; clang accepts.

## Box 19 AGGARR (landed 9e1e9910c, 2026-12-06) - residue
CLOSED: a scalar into a fixed ARRAY field of C++ aggregates builds element 0 as `arr[0]{v}` (= clang `{.arr = c}`: "6 0"),
narrowing refused like clang, 2-D builds [0][0].
CLOSED (Box 19 ELISION e00e61cbb, brace elision into the first leaf: `{arr = c}` gives 6 0 0). Was: PRE-EXISTING MEDIUM wrong code (native, no C++): a scalar or CFlat-struct element array field with `{arr = c}` stores raw
bits (CFlat "2.96439e-323 0 0", C/clang "6 0 0"):
```cflat
import "cruntime.cb";
struct HD { double[3] arr = default; };
extern int main() { const int c = 6; HD h = {arr = c}; printf("%g %g %g\n", h.arr[0], h.arr[1], h.arr[2]); return 0; }
```
```cflat
import "cruntime.cb";
struct SD { double d = 0.0; };
struct HS { SD[3] arr = default; };
extern int main() { const int c = 6; HS h = {arr = c}; printf("%g %g\n", h.arr[0].d, h.arr[1].d); return 0; }
```
Open, PRE-EXISTING MEDIUM: under a partial `{arr = c}`, elements 1..N-1 of a C++-aggregate array field are zero-filled, never
default-constructed, yet destroyed (dtor on an unconstructed object). CFlat "600 1 2", clang "599 2 2"; `HE h = {}` is right
(-101 2 2). Fix: value-initialize the remaining elements as the `{}` seed path does. na.hpp:
```cpp
#pragma once
namespace na {
inline int ctors = 0, dtors = 0;
inline int nct() { return ctors; } inline int ndt() { return dtors; }
struct DD { int v; DD() : v(-1) { ++ctors; } DD(int x) : v(x) { ++ctors; } DD(const DD& o) : v(o.v) { ++ctors; } ~DD() { ++dtors; } };
struct AGE { DD dd; int k; };
}
```
```cflat
import cpp "na.hpp";
import "cruntime.cb";
struct HE { na.AGE[2] arr = default; int n = 4; };
extern int main() { const int c = 6; int v = 0; { HE h = {arr = c}; v = h.arr[0].dd.v * 100 + h.arr[1].dd.v; } printf("%d %d %d\n", v, na.nct(), na.ndt()); return 0; }
```

### Brace elision of a scalar into a struct field / struct array element (ARRFILL, stack135)
CLOSED (Box 19 ELISION e00e61cbb, landed 2026-12-06): the ruling below is implemented.
RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PARENT MEANING - the spelling parses and C and C++ agree; clang++
-std=c++20 twin `{.si = 6}` / `{.sd = c}` / `{.arr = c}` prints `6 0 9 | 6 7 | 6 0 7`): ACCEPT brace elision INSIDE a brace list. A
scalar given to a struct-typed field, or to a field that is a fixed array of structs, initializes the FIRST LEAF member of that
struct (element 0 for an array, recursively through nested first members) with the brace-list conversion and narrowing rules of a
direct field init; every other member and element takes its field default. A struct with a converting constructor that takes the
scalar keeps using the constructor (2026-09-26 converting-constructor ruling), so elision applies to constructor-less structs only.
Rejected: keeping ARRFILL's refusal ("cannot store a single scalar value into struct storage"), which is right only as an interim
step over master's raw-bit store. Supersedes the ARRFILL r2 refusal for these shapes (the commit text said the ruling may flip it).
Test consequence, cells of scratch/repro_keep/arrfill arrfill_review2: S1, S2, L09, L20, L25, L26, L27, L29, L30, L31, L32, L33 flip
from err_ to value legs with clang's values (`6 0`; L32 double-first `6 0`, master 2.96439e-323); L20 / L31 / L33 (int first member)
print `6 0` on master today, so landing stack135 before the elision run regresses those three shapes to an error for that window.
NOT decided: a top-level `SD s = c;` stays refused (C and C++ refuse it too; S3); L07 (a scalar into a field whose struct declares
`operator=(int)`, master 5, ARRFILL refused) is a separate regression question for the ARRFILL landing, not elision; C++ aggregate
fields already follow clang (AGGARR).
Probe 2026-12-05 on master 9e1e9910c (`struct SI { int i = 0; int j = 0; }; struct SD { double d = 0.0; int k = 7; };` fields `SI si`,
`SD sd`, `SD[3] arr`, `HI hi = {si = 6}; HD hd = {sd = c}; HA ha = {arr = c};`): CFlat `6 0 9 | 2.96439e-323 7 | 2.96439e-323 0 7`.

## Ruling 2026-12-24: CFlat struct temporaries of one statement (item 4 residue, hunt repro A10)

RULED 2026-12-24 (Fable, delegated by the maintainer; PRECEDENT 2026-10-24 reverse member destruction (maintainer confirmed 2026-10-25) + 2026-09-17 bridge transparency; veto open):
temporaries of one full expression are destroyed in REVERSE construction order for CFlat struct temporaries too, as DTORORD
(483f3b83d) already does for imported C++ classes; a use site must not show whether a type is CFlat or C++, and locals, globals
and members already die in reverse. Rejected: keeping the ledger (construction) order, which 483f3b83d kept only to leave CFlat-only
IR unchanged. Changes a running program: only the order of destructor side effects inside one statement; no count changes. Test
consequence: the repro prints `kdtor 7` then `kdtor 6` (today 6 then 7, clang 7 then 6); the fix run lists every Test leg that pins
the old order before changing it. NOT decided: by-value parameter slots of CFlat callees (keep master).

LANDED as TEMPORDER 8c8c6ded2 (2026-12-25): reverse creation order for all CFlat struct temporaries of a statement, legs
testTemporderCfl in Test/test_move.cb and CFlatMixTempOrderCases in Test/test_cpp_interop.cb. By-value argument slots reverse
too, placed where their value was made (ASSUMPTION of the box, veto open): anything else leaves `two(mk(1), mk(2))` and
`mk(1) + mk(2)` different from C++. 1200 random statements equal clang++. Still different from C++, on master before too: a
by-value argument or operand already made is not destroyed when a LATER operand throws (`mk(1) + mk(throws())`); temporaries on
the right of `&&` / `||` die at the end of that operand; interface boxes die in creation order; a by-value argument followed by
more than 512 instructions of other operands keeps its place at the call.
```cflat
import "cruntime.cb";
struct K { int v = 0; ~K() { printf("kdtor %d\n", v); } int get() { return v; } };
K make(int n) { K k = {v = n}; return k; }
int main() { int t = make(6).get() + make(7).get(); printf("t=%d\n", t); return 0; }
```
