# C++ interop crash-hunt leftovers after CXXCRASH + CXXCONV (box 19)

CXXCRASH (5d2843616) fixed the crashes / LLVM verify failures its hunt found. CXXCONV (5d2843616) then made
ref-qualified conversion operators (`operator int&&() &&`, `operator int&() &`, `operator int() &&`) follow clang,
converted a C++ class arm in an int/double ternary (ambiguity with a converting ctor is a located error), and refused
a CFlat brace / CFlat struct into a scalar (int or floating) field of a C++ aggregate. Left open (oracle: clang++
-std=c++20). Probes: scratch/repro_keep/cxxcrash/, scratch/repro_keep/cxxconv/ (not the only copy - forms below).

1. (CXXINC 5d2843616 binds a function returning / taking a pointer to an incomplete class, opaque pointee, and
   completes it when a later import defines it; OPAQUEPTR 5d2843616 refuses pointer arithmetic and `delete` on a
   never-completed C++ record with a located error; OPAQUEC 5d2843616 does the same for an opaque C struct; CSEPIMP
   5d2843616 completes a C forward declared in one header and defined in another imported on a separate line; PDIFFFWD
   5d2843616 allows `p - q` on a CFlat struct defined later in the file and refuses a zero-size or never-sized one at
   module end.) DEFREF 5d2843616 reports every deferred refusal and honors a scoped `expect_error { }` block. Left, pre-existing: a CFlat struct and a C definition of
   the same name with no forward silently use the C layout (CLOSED, Box 19 CFLATOWN e00e61cbb per ruling B1);
   CDUPTAG 5d2843616 refuses two different C definitions of one struct / union / enum tag across imports (reordered
   enumerators merge); DUPTAG2 5d2843616 relays clang's redefinition for a grouped `import { a.h, b.h }` and refuses
   C-vs-C++ views of one struct / union / enum tag with a different layout, enumerator value, scoping or width, in
   either order; `delete[_]` on an opaque pointee needs a ruling; INCREF 5d2843616 binds `RR&` / `const RR&` / `T&` results to
   `*p` of an incomplete class; INCTERN 2db4babd0 binds a `?:` of two incomplete lvalues into `RR&`, carries an operator's
   incomplete-class reference result as a pointer, runs a declared C++ compound (`*s <<= 1`) on storage and refuses shifts with no
   operator. INCSHIFT 2db4babd0 (box 19) keeps the address of an
   incomplete-class compound result (`(*s <<= 1) << 2` = clang 9, verify clean); INCREF2 2db4babd0 (box 19) keeps an incomplete
   referent of a C++ reference member as an lvalue address (`h->r <<= 1`, `p->r << 1`, `&h->r`, IS& args = clang). Left,
   pre-existing: ALIASINC 2db4babd0 (box 19) fixed `*f(p)` through `alias IS* f(IS* x)` (verify failure; the unary-* operand of an
   incomplete class is poison + storage, so a free `operator*(const IT&)` is found - 113 = clang); INCBYVAL 2db4babd0 (box 19)
   names an incomplete by-value argument / return / ctor parameter ("argument N of 'f' has incomplete C++ class type 'IS'", located
   at the callee - a refused binding is never registered; the template-specialization wording stays for real specializations);
   INCMEMB 2db4babd0 (box 19) says "member access into incomplete type 'IS'" for `p->v` / `(*f(p)).v` / `n->v` on `ND<int>*` / an
   opaque C struct (clang C words it "incomplete definition of type"). Left, pre-existing: `C5(IS)` + `C5(const IS&)` with `C5(*p)`
   binds the const& ctor (7) where clang is ambiguous: CTORAMB 2db4babd0 (box 19) refuses a call / ctor when a refused by-value
   overload ties the pick. FFTIE 2db4babd0 + FFRECV 702934512 (box 19) rank the remaining refused-overload ties like clang (incl. the
   implicit object parameter: ref-qualifier only when both members are qualified, cv-subset otherwise). Left, pre-existing: f(IS,long) +
   template f(const IS&,T) refused (clang 35); a member template beside the refused pair; non-scalar-better accepted; crossed
   rankings; a `const volatile &` member treated as callable on an rvalue. Left, pre-existing: ctor ties at conversion-only positions (`T10(*p,'a')`, literal T15); ctor ref-typed
   second param (T13/T14); cv-qualified ref positions (fcv/fvo); a const IS by-value param (fcb); own-default fy; pointer param fz;
   `const CC&` vs `CC` (fv); fa/T5/T12 where the better refused overload runs the ref one instead; the ctor ambiguity candidate list
   drops `const`. STSG 2db4babd0 (box 19) refuses static member ties with the free-call rule (one shared
   CxxByValueOverloadTies; also `fcv(const IS)` + `fcv(const IS&)`); SRREF 2db4babd0 binds statics / methods taking a reference to an
   incomplete class. Left, pre-existing: `ffa(IS, int)` + `ffa(const IS&, long)` `ffa(*p, 1)` runs 30 (clang picks (IS, int) ->
   incomplete error); `ffs(IS, const char*)` pair runs 36 (pointer positions never tie; clang ambiguous); `nsx.NS2.sg` / `s.sg` by-value
   wording (clang ambiguous); a `T*` argument is accepted for an incomplete-class `T&` param (free `qi_free(p)` 48, now also statics /
   methods; null crashes; clang: no matching function) -
   CLOSED (Box 19 INCPTR e00e61cbb, INCPTR2 e00e61cbb, INCPTR3 e00e61cbb, landed 2026-12-06): the ruling below is built for named /
   unnamed `T*` arguments and pointer ternaries on every route; `&x` into a class reference stays accepted (question with the maintainer).
   RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PARENT MEANING, clang refuses every form, + bridge transparency
   2026-09-17 measured against native: `g(p)` for `S* p` into `g(S)` / `g(alias S)` is "no overload of 'g'" on master): a `T*`
   does NOT bind a C++ class reference parameter (`T&`, `const T&`, `T&&`) on any route - free, static, method, complete or
   incomplete class; `*p` is the spelling and a null pointer is then the user's dereference. Rejected: keep and widen with a null
   check (a CFlat-only conversion neither parent has). Test consequence: Test/test_cpp_interop.cb leg 573 becomes
   `take_either(*rvrefP)` (still 1), leg 574 becomes the move of the pointee (`move *rvrefP`, still 2 - if that spelling does not
   bind `T&&` today the fix run reports it before editing the leg), one err_ leg pins `take_either(rvrefP)` and `qi_free(p)`.
   Turns compiling calls into errors (the parked record-only patch broke only 573-574 in the suite). NOT decided: `move p` into a
   raw-pointer parameter (R3/Q4 2026-09-20, stays); `alias QI a = *p` for an incomplete QI (stays refused).
   Original question (INCPTR, box 19, parked): free C++ calls accept `T*` for
   `T&` / `const T&` / `T&&` of COMPLETE classes too, and test_cpp_interop legs 573-574 (`take_either(rvrefP)` -> const&, `move
   rvrefP` -> T&& with the pointee address) encode that as design; statics / methods of complete classes refuse it (clang refuses
   all). Question: does a `T*` implicitly bind a C++ class reference param (keep, and make statics / methods / incomplete accept
   consistently with a null check), or is it refused everywhere (clang; legs 573-574 change to `*rvrefP`)? Record-only refusal patch
   (rawPointerToReference rank flag, LLVMBackend_Overloads.cpp ~3977 / ~6670) kept in scratch/repro_keep/incptr/; `alias QI a = *p` refused for incomplete QI. OVINC 2db4babd0 (box 19) names the refused by-value overload when no overload of a free / method /
   namespaced set matches (literal args by their C++ identity); left, pre-existing: a static member (`OvS.take(*p)`), an inherited
   method (`d.take(*p)`) and conversion-only matches stay generic. The `HRS::r` line was the wrong spelling - CFlat writes `HRS.r`;
   STATREF 2db4babd0 (box 19) binds a static `T&` / `T&&` member as an lvalue of the referent (a named T&& is an lvalue: passing it
   to an `int&&` parameter needs `move`, like clang). Left, pre-existing: an `int&&` FIELD keeps IsRvalueRef and a bare global-scope
   reference global reads as `int*`: REFLV 2db4babd0 (box 19) reads both as lvalues of the referent; MOVEKG 2db4babd0 moves a bare
   (root / enclosing-namespace) C++ class global, value or `K&`, in init / call / return position like the qualified form; CONSTMV
   2db4babd0 refuses a moved const scalar at a non-const C++ `T&&` (ctors too). Left, pre-existing: a reference-to-array global refused;
   CONSTREST 2db4babd0 (box 19) refuses a moved folded C++ const (`inline const int pcg`, `constexpr`) at `int&&` and a moved const
   pointer object (`int* const` global, CFlat `const int*`) at a non-const `int*&&` - calls, ctors (paren / brace / new), templates,
   default-arg wrappers (CTOROV 702934512 (box 19) picks the overloads like clang for a moved const pointer: CW(Wrap) 25 / U&& 35 / CB(bool) 40 /
   CO(int* const&) 55, `f(int*&&)` + `f(int* const&)` 2, tqo 2; left, pre-existing: MVCGLB 702934512 (box 19) refuses `move` of a C++ const object
   (global, member / element of one, `T* const` to a class) - `move` nulls the source; SAFETY left: `move` of a raw `int*` global
   pointing at storage (`npc = &ng`, C++ or native) treats it as owning -> abort 134; FWRANK 702934512 (box 19) ranks a free
   forwarding T&& beside a non-template const& like clang (FWCTOR (box 19, stack29) landed: forwarding ctor, `d(move ci)` vs `const int&&`, folded
   const global, non-forwarding `W<T>&&`); C2(move p, move gpc) vague refusal text; tsr(move k, 1) template
   `int&&` accepted; CM("ab") into `char*&&` refused, clang extension accepts; template diagnostics name the wrapper param p0); ctor pick `C(int&&)` + `C(const int&)` for a moved
   const takes `int&&`; a moved trivially-copyable C++ global zero-fills (clang keeps the value); local `MK b = move a; return move a;`
   gives no use-after-move error (the decl form does); `ns.cgr` refusal wording. IOSFWD 5d2843616 binds `<iosfwd>`-only `std::ostream*` /
   `std::wostream*` parameters as opaque shells (completed by a later defining import); UTSHADOW 2db4babd0 completes a user-header
   declared-only class template shell (typedef or `UT<int>` spelling) from another group's definition in both orders. INCSHIFT also names
   `ND<int>` (not `ND$int`) in sizeof / alignof refusals.
2. (CXXDIAG 5d2843616 names the C variadic case; VARARGLOC 5d2843616 points both wordings at the argument; VARLOC2
   5d2843616 does the same for the owning-value and CFlat-struct aggregate sites, direct and through function pointers;
   VARALL 5d2843616 reports every bad variadic argument of a call.) Left, pre-existing: a call expanded from a C function-like
   macro reported a made-up line 1 position: MACLINE 5d2843616 reports the use site (macro call line / column). LOGVAR 2db4babd0 (box 19)
   lowers a variadic function-like macro per call arity (`LOG(...)`, `LOG2(fmt, ...)`, `__VA_OPT__`, `, ##__VA_ARGS__`): each use
   site gets its own overload, the body is an ordinary direct call (direct-call diagnostics), `LOG2("x")` is refused like clang.
   MACDROP 2db4babd0 (box 19) refuses (or, under sizeof / an unevaluated ?: arm, stops evaluating) a C macro argument the body does not
   evaluate exactly once (`FIRST(1, side())`, `MAX(a, side())`, paren-free `sizeof x`, `#x`, variadic void bodies). Left, pre-existing:
   `sizeof p->v[2] + (p)->v[1]` says "C++ free function 'S4' has an argument type that cannot be spelled" (master-equal); MACCOMMA 2db4babd0
   (box 19) passes a C macro wrapper's arithmetic reference result into `...` by value (`printf("%d", CM(1, 2))` = clang; pointer
   results keep the owning check, so `CM(1, new int(5))` stays refused). MACMIX 2db4babd0 (box 19) keeps distinct wrapper instances
   per type (`CM(1, 2.5)` + `CM(1, "str")` in one file, `CM(x++, x)` after an earlier use) and passes a borrowed pointer result
   (`printf("%p", CM(1, s + 1))`) like clang. Left: TERN2 / REV argument evaluation order; `CM(s, s + 1)` with two borrowed
   pointers refused; macro FN + same-name static inline function (`FM(2.5)` silently called the inline function, clang 2: CLOSED
   by MACFN 9e1e9910c, box 19) - both calls go to `__cflat_c_inline_..._FM`, the macro wrapper is never requested; the fix is in C
   registration (LLVMBackend_CRecords.cpp ~1040-1190), not the PostfixExpression macro guard (MACNAME box 19, parked); a
   struct method CM vs the header macro CM does not reproduce; `gen<T>` returning `CM(1, v)` with T = char* says "cannot
   return alias" (direct `return (1, v)` refused too, clang accepts both - needs a ruling). MACBOR 2db4babd0 (box 19) marks the result borrowed
   when EVERY pointer argument is non-owning (`printf("%p", CM(s, s + 1))` = clang). Left: SAFETY, not macro-specific - a
   borrowed pointer reaches a `move int*` sink: direct `sink(s + 1)` is accepted and aborts at run time (frees stack memory), and
   any plain-pointer-returning call drops provenance (`sink(idp(view))`, `sink(idp(&x))`, `sink(CM(1, &x))`, `sink(CM(1, view))`
   accepted while `sink(&x)` / `sink(view)` are refused); nested comma macros at a vararg (`CM(1, CM(1, s + 1))`) refused as owning
   (clang prints) - NESTMAC (box 19, parked): the outer marker reads IsExplicitMove, which an inner temp-aliasing macro result
   carries exactly like a user `move CM(...)`; a marker-only fix also accepts `CM(1, move CM(1, s + 1))` (master refuses), so it
   needs a NamedVariable discriminator for a user move on a macro result (MainListener_NewDeleteMove.cpp ~3566); `CM(s, nullptr)`
   "cannot be called with these arguments" (`CM(nullptr, s)` works) - not macro-specific: a C++ function returning
   `std::nullptr_t` is unbound (LLVMBackend_CSignatures.cpp ~1043-1048 rejects the return type; needs a CFlat representation). A macro call as a global
   initializer is refused ("compile-time constant") - so is the direct call (CFlat rule), not a macro gap.
3. (CXXDIAG 5d2843616: `-Werror=non-pod-varargs` on C++ requests, clang text relayed.) The non-template inline
   header function with the same body is refused like clang now too (box 19 probe 2026-11-30: printf and a user
   `vf(int, ...)` callee, both relayed with the clang text). VARFNPTR
   5d2843616 passes trivial classes through a variadic C++ function pointer with the right va ABI.
4. (CXXCONV2 5d2843616; CXXCONV4 5d2843616 fixed the i8 arm join, wchar_t / char16_t / char32_t conversion operators
   and the named-field narrowing from a non-constant source, constant-folding enums / macros / arithmetic / constant
   ternaries / constant && || temps like clang; TERNCONVK 5d2843616 fixed `true ? EA : cl` and the `operator long`
   named-field narrowing.) Left: CONSTOVF 5d2843616 refuses signed constant overflow in C++ brace
   narrowing (add/sub/mul, -INT_MIN, INT_MIN/-1, over-wide shift; same-type / widening targets accept the wrapped value like clang;
   positional + ctor braces checked); NEWOVF 2db4babd0 (box 19) checks every
   `new K{...}` element against its ctor parameter like `K k{...}` (overflow, out-of-range, float, bool, every integer width;
   a fitting enumerator accepted); ILNEW 2db4babd0 (box 19) gives `new K{...}` the declaration's list-init pick
   (initializer_list ctors incl. templates / deleted / private, same-class prvalue elision incl. ternary and member-call elements);
   NESTNEW 2db4babd0 (box 19) accepts nested brace items `new K{{...}}`. Left, pre-existing: `new nn.WA{{nn.mkArg()}}` with a by-value
   class param does one extra move + dtor (decl same); positional `new` of a foreign aggregate (`new NnP2{1,2}`) refused; `SIl` with
   `operator short()` + `initializer_list<short>` gives 9 from a same-class call (clang 101, decl same); decl `Il v{b ? mkIl() : mkIl()}`
   copies (59, clang 9): DECLTERN 2db4babd0 (box 19) elides it. LKINIT 2db4babd0 (box 19): an initializer_list ctor that takes the class wins over
   same-class elision (`LK v{mkLK()}` 301, class-typed / const& list), and `new K{mkD()}` / `new K{b?mkD():mkD()}` move (1009).
   LKREF 2db4babd0 (box 19) covers operator W& / const W& / W&& / derived-result conversions, `const E`
   elements (class and scalar) and K deriving from E. LKTPL 702934512 (box 19) adds template-id (incl. a `*` inside the
   template args), pointer (`W*`, derived, `[cv] void*`, const-pointee rule) and volatile elements. Left: anonymous-namespace
   elements: ANONCTOR 702934512 (box 19) binds a ctor taking an anonymous-namespace class BY VALUE (ctor thunks); left:
   `init_list<anon W>` ctor dropped (9, clang 301), `const W&` anon params dropped / refused, conversion operators to an anon type,
   a ctor template taking anon W refused (clang 57), a ctor of a class itself in an anonymous namespace fails to link (clang 77); function-pointer and `W**` elements 9 (clang 301); a private / protected base of E silently 9 (clang refuses); template operator T /
   template ctors; E a base of K or E with a converting ctor from K; deleted init_list ctor and `new BD(mkDD())` with deleted move
   accepted (clang error); `takeLK({mkLK()})` clang-relayed error (clang 301); `K v{b?mkD():mk()}` /
   mkToK arm "incompatible types"; `[cpp] struct W{K f;}` with no default ctor refused; TERNOVL 5d2843616 joins an enum/class ternary passed into an overloaded call like clang
   (also `const T&` / `T&` / `T&&` conversions); CENUMTERN 5d2843616 gives C enumerator constants type int in ternary
   joins and arithmetic (enums with a value above INT_MAX stay unsigned; MSVC-target legs 17020-17022 not run on
   Windows); FIELDNARROW 5d2843616 checks named fields of bool / unsigned / float / double (constexpr, macro and
   negated constants fold like clang). CPPENUMU 5d2843616 fixed `BG1 - 2` / `u - 2` into a 64-bit C++ parameter
   (zero-extended, clang 4294967295) and types an anonymous C enum above INT_MAX unsigned (`AW1 - 2`). Left: `ov(CA)` with `ov(int)` / `ov(uint)` picks
   uint where clang++ picks int (needs a ruling); SCOPETERN 5d2843616 refuses a scoped enum arm against an int or floating arm (clang
   rule); SCTCLS 2db4babd0 (box 19) joins a class arm with `operator SE()` or a converting ctor from SE like clang's [expr.cond] (one
   direction -> that type, both -> ambiguous; chained ternaries stay linear in depth); left, pre-existing: a discarded `k ? se : c`
   runs no ctor / dtor (clang does), a comma-expression leaf is refused, `typeof` of any ternary printed "unknown" (CLOSED by TYPEOFTERN 9e1e9910c, box 19: typeof types the whole
   ternary / binary / cast / literal expression);
   `f ? 3 : ToCRL(5000000000)` truncates to int exactly as clang does (verified, not a bug); FNARROW2
   2db4babd0 (box 19) closed the FIELDNARROW leftovers: runtime bool into float/double named fields, a runtime float
   ternary, a file-scope CFlat `const double`, `KD / 0.0` now refuse like clang (T08 nested, bool list params / ctors,
   positional `{rv.KD}`, C struct `{.u=-1}` already refused on master). Left, pre-existing: a C++ header non-constexpr
   `const double CD = 2.5;` into a float field is accepted; literal-only `{.f = 1.0 / 0.0}` and `n > 0 ? 2.5 : 1.5` are
   accepted (CFlat types the literals float in context); two nested runtime-ternary cells. BOOLFIELD 5721567a2 (box 19)
   fixed CFlat struct `{ .f = runtimeBool }` / `new SF{.f = b}` storing 0.0 (true -> 1.0, like clang). Corpus scratch/repro_keep/fnarrow2/. Corpus scratch/repro_keep/cxxconv4/, scratch/repro_keep/ternconvk/.
6. (CXXREF audit, box 19: every directMethods consumer reads ref-ness from the raw spelling and matches clang for
   `T&` / `const T&` / `T&&` method returns - legs 19711-19874 in test_cpp_interop.) Found by that audit, both
   refused where clang accepts ((a) FIXED by CXXCONV3 5d2843616, decl init and assignment from `T&` / `const T&` /
   `T&&` conversions; CXXCONV6 5d2843616 fixed class ASSIGNMENT from `T&&`-only, ref-qualified (`&` / `&&`) and const
   sources plus the `both_asg` ambiguity (CFlat-worded error; 318-case matrix 88 fixed, 0 regressions). Left, master-equal
   (34 rows, scratch/repro_keep/cxxconv6/scratch/cxxconv6_tmp/rev2/fix_r3.txt PRE rows): MVCONV 2db4babd0 (box 19) closed
   the 28 `c = move h` rows - holder as an xvalue for viability, referent bound under move, extra move / refusals gone, deleted
   `operator=` refused with clang's reason; left, pre-existing: `RefInt_TN_mv` accepted where clang is ambiguous; no
   use-after-move check on a holder consumed through a C++ conversion (`d = h` after `c = move h` accepted; Assignment.cpp
   ~6605/6716); `c = k ? move h : move h2` with `operator TB&()` holders: MVTERN 2db4babd0 (box 19) = clang (legs 19996-19999); MVMIX
   2db4babd0 (box 19) joins a holder `?:` into another class to the holder first (mixed `k ? move h : h2`, call arms, decl / assignment /
   by-value / return; trivial holders with `&` / `&&` conversions; legs 20000-20010; HOLDJOIN 2db4babd0 (box 19) joins the no-`move`
   call-arm assignment / by-value argument forms, legs 20011-20012). HJREF 2db4babd0 (box 19) joins the
   holder prvalue for `const TB&` / `TB&&` params (`pv.fc`, `pv.fr`) and compound RHS (`p += k ? h : mk()`, `*=`, by-value
   class param via conversion operator) = clang, and refuses a non-const `TB&` param (clang). HJOPS 702934512 (box 19) joins the mixed holder RHS for every
   C++ infix operator (`<<` `==` `[]` `+` `|` `^`, overloaded `&&` / `||`) and refuses a holder ternary at `const volatile T&`. Left,
   pre-existing: holder ternary on the LEFT of a free operator (4201 h1, clang 501/701 h100); unary `-` on a holder ternary refused
   (clang -5/-7); plain-T mixed arms to `const volatile T&` accepted (clang refuses); a CFlat struct
   `operator+=(hj.T)` gives h1 c1 (clang h100 c0); two-lvalue-arm overload pairs do not compile (clang 1042/h1); converting ctor +
   `operator T const` and `f(T)` + `f(V)` both converting are refused where clang says ambiguous (wording only). Left, pre-existing: a holder with `operator TN&` + `operator int`
   accepted (clang: ambiguous operator=). Left, pre-existing: `c = k ? h : t2` (trivial holder vs TB lvalue) "incompatible types"; a holder with a
   user copy ctor + defaulted move ctor (NTQ) copies on the moved arm (shared ternary-decl builder, same-class too); nested `?:` with
   nontrivial holders "arms handle ownership differently"; `q = move h` into a class with operator=(H&&) refused): (a) `operator Tracked&()` then `Tracked c = cr;` already matches clang on master
   (TRKREF 5d2843616 adds 15-cell legs: decl / assignment / by-value / const& / return / brace / explicit cast / overload);
   (b) FIXED by CXXCONV5 5d2843616 (the gap was CFlat callees only: a CFlat `f(T t)` from a class with an implicit
   conversion operator now copy-initializes like clang; C++ callees already matched). Left, master-equal: a holder whose
   target also has a ctor taking it is accepted (clang ambiguous); CFlat `f(int)` / `f(double)` from `operator short`
   picks double (clang int); `f(long)` / `f(double)` from `operator int` picks double (clang ambiguous). SCALARRANK
   5d2843616 fixed both (int / ambiguous) and the ctor+operator holder (now ambiguous). TWOOPV 5d2843616 gives a
   located ambiguity for a two-operator class into a single `f(long)` / `f(float)` (was module verify). REFQOP 5d2843616 ranks conversion operators by receiver category (`const&` / `&&`)
   and result tail like clang (`operator int() const&` + `operator double() const&&` on an lvalue = 10; an explicit operator
   never competes implicitly). Left: `explicit operator int` + `operator double` into a single C++ `k(int)` is refused by
   CFlat's narrowing (clang 40002, needs a ruling); `f(int,double)` / `f(double,int)` "picks one" did not reproduce; R10
   { int() const&; short() const; double() const&& } prvalue is accepted (clang ambiguous: receiver/tail cycle a scalar rank
   cannot express); CASTOP 2db4babd0 (box 19) fixed the R16 `(int)` cast (163 like clang); `(int)(i64)R11()` is not a bug (i64 is
   `long long`, clang is ambiguous too). NOTEXPL 2db4babd0 (box 19): `!rv.E2()` = clang 1 (unary `!` keeps the operand's value category). E2RREF 2db4babd0 (box 19):
   an `E2&&` call result at `if` / `while` / `for` / `do` / `&&` / `||` / `?:` picks the explicit `&&` operator like clang (35 cells).
   CONDNOB 2db4babd0 (box 19) refuses a `NoB&&` call result (no operator bool) as a
   condition and an xvalue whose only operator bool is `&`-qualified (located, at all 7 positions), and reads a pointer `T*&&` result
   by its value. NOTLQ 2db4babd0 (box 19) refuses `!x` on such an xvalue too. Left, pre-existing: `!rq.OILX()` (only `operator int() &`)
   accepted; `!move x` / `if (move x)` on a local LQ or a `[cpp] struct DL : LQ` - MVCOND 2db4babd0 (box 19) refuses them (const & / const
   volatile & handled like clang); DELQ 2db4babd0 (box 19) lets deleted conversions take part in resolution. DELTPL 702934512 (box 19) refuses a
   deleted `template<class T> operator T() &` beside `operator bool() const &` on a mutable lvalue (header-cache flag) and gives
   `(bool)move d` the &-qualified wording. Left, pre-existing (same root, only that exact shape is recorded): an unqualified deleted
   template, the & template beside an unqualified `operator bool() const`, template in a base / derived class, two deleted
   templates, `operator T&()` template, `requires sizeof(T)==1`, private deleted template, copy-init `bool b = d;` / `int i = d;`
   all accepted (clang refuses); reverse: a live `operator T() &` beside `operator bool() const & = delete` refused (clang 3); a null `E2**&&` is true (clang false). Corpus scratch/repro_keep/refqop/. An enum-operator class into C++ / CFlat scalar overload pairs already matches clang (ENUMOPCL legs, box 19). Matrix: scratch/repro_keep/cxxref/scratch/cxxref_matrix.md.

7. (box 19 stack29 702934512 + stack30 702934512: LKFPTR, LKQUAL, SINKBOR, FWCTOR, FOLDGLB, HJLEFT, HJBUILT, DELGEN, LKTOP,
   ANONLEFT.) Left, pre-existing unless noted. SAFETY (corrected after OWNGEP 702934512): a nonzero GEP off an owning slot at a
   move sink was already refused; OWNGEP fixed the zero-offset `sink(q + 0)` abort. C++ `T* cid(T*)` template result at a
   sink accepted. init_list / conversion
   element: top-level const, pointer to array, `void* const*`, member-function pointers, `W *(*)[3]`, `W (*)[]` bound drop,
   `int (*(*)(int))[3]` differ from clang. Folded header const global: `prr(int&&)` accepts it, `pbyval(int)` + `pbyval(const int&)`
   picks 1 (clang ambiguous), `&r != &pgci` (address identity lost), `K(pgci)` forwarding ctor 60 (clang 61), `&g`, ternary with a
   local arm, `K(const int&)` ctor. `pw(move const PW<int>)` refused (clang 61). DELGEN `(int)x` fixed by DELCAST (stack36).
   HJBUILT: a class `&&`/`||` chain does not short-circuit after a bool-returning link (`a && b && se(1)` 1 vs 0) and
   `h || 1` with free `operator||(const A&, int)` takes the built-in (CHAINSC fixed, 702934512). HJCOMP leftovers fixed by TERNPTR 702934512 and
   HOLDREF 702934512. ANONLEFT: returning an anon-namespace class with a non-trivial implicit dtor refused; anon class templates, free
   functions, virtuals fail; two-header same-spelling merge (ANONUNIQ refuses it, 702934512). Corpus scratch/repro_keep/<name>/.

8. (box 19 stack31-34: FOLDNS, FOLDID, HJCOMP, INCTPL, OWNGEP, ANONUNIQ, CHAINSC, HOLDREF, LKARR, TERNPTR, FOLDMIX,
   VIEWCMP, CHAINENUM.) Left, pre-existing unless noted. CHAINSC: `R && R && R && se(1)` hard "no overload"; ptr -> bool and
   int literal -> long long right operands accepted where clang is ambiguous. CHAINENUM: cast operand `h || (rv.E)3` takes the
   built-in (SoleUnaryOfChain skips casts); `x ^ rv.C3` with `enum : char` picks the char overload (clang picks the enum one).
   HOLDREF: no `A&` vs `const A&` tie-break; `int&() &` + `operator double() const` refuses `c += 4` (clang 9). FOLDMIX: an
   alias decl of a folded join accepted; `move(?: folded)` accepted; `same_pe(const PE&, const PE*)` with a folded enum "no
   overload". LKARR: member-function pointer element = binding limitation. ANONUNIQ: refusal only; `inline SW gw` link failure.
   TERNPTR: owning-pointer ternary LHS refused (no ruling). VIEWCMP: scoped enum on a view prints only the enum error. HREFDBL
   review: `+=(int&)` with `(int)k` / `move k` refused (clang built-in 9), with `(b ? k : j)` refused (clang written 1005).
   PTRDIFF (stack35 702934512): `*=` / `/=` / `%=` / bitwise / shift compound ops on a pointer refuse with the generic
   "cannot apply binary operator" text, not the pointer-not-number wording. DELCAST (stack36): `(rv.En)x` / `(int*)x` on a
   deleted-template class refuse with "no operator ... defined", not clang's "uses deleted function" (wording only). Corpus scratch/repro_keep/<name>/.

9. (box 19 stack35-38: PTRDIFF, HREFDBL, ANONFN, DELCAST, ANONVAR, FOLDADDR, CHAINLEFT.) Closed by these: item 7 folded-global
   `prr(int&&)` / pbyval ambiguity / `&r != &pgci` / `&g` (FOLDADDR); item 8 CHAINSC + CHAINENUM sentences except below
   (CHAINLEFT); ANONLEFT free functions / virtuals / templates (ANONFN) and anon variables (ANONVAR). Left, pre-existing unless
   noted: FOLDADDR - forwarding ctor `K(pgci)` 60 (clang 61); native CFlat `const int` global into `int&&` compiles (clang
   refuses); `pbyval(int)` + `pbyval(const int&)`: literal picks by-value by RULING; local / const local = NEEDS RULING, see cpp-reference-member-leftovers-after-t47.md (PBYVAL parked).
   CHAINLEFT - class with implicit `RI(int)` + `operator bool`: `a && se(0)` picks the operator, clang ambiguous (built-in `&&`
   needs ranking as a candidate); template `operator%(const T&, int)` beside plain `operator%(const X&, long)`: `x % 3` picks the
   plain one (clang template). ANONFN/ANONVAR - static member of an anon class inside a NAMED namespace (`nn.NC.s`) refused
   (clang 20); `TS.nope` says "If it is a method, call it". HREFDBL - `+=(int&)` with an lvalue ternary refused; c++17 fallback
   `+=(BX)` (HDLEFT in flight).

Fix direction: 1 in the clang AST binder's incomplete-record handling; 2/3 diagnostics; 4 extend the ternary
class/scalar arm conversion (MainListener_Conditional.cpp hasImplicitScalarConversion) to the other integral arms;
5 the named-brace path in MainListener_Initializers.cpp.

10. stack39 (DIAGWORD) residue: the DELCAST `(int*)x` refusal through a deleted conversion template still names
   the generic wording; the cast-target selection table has no pointer targets, so the right diagnostic needs
   pointer rows there (DIAGWORD fixed the other three wordings).

11. stack40-42 residue (CMPLONG, ANONNEST, HDLEFT, ANONENUM, NATERN):
   - CMPLONG: native CFlat operators NAT_2..5 accept where clang refuses (unchanged); TPLRIV follow-up in flight.
   - ANONNEST/ANONENUM: anonymous `enum CE` vs a `namespace CE` (or named `enum CE`) in another header with no shared
     member still binds both, and a non-shared value (`CE.C`) / the type name `CE` bind silently; clang refuses `CE` as
     ambiguous - NEEDS A RULING (refuse the whole name, or keep per-member). A header included by two separately imported
     headers: functions taking its anonymous enums are refused "cannot choose ... takeT(int), takeT(int)" - the `(int)`
     wording hides the enum type. nn.NC.s CLOSED by ANONSM 702934512.
   - HDLEFT: `c += rv.KC` and `c += *rv.cp()` fixed by the const flag; no `--cpp-std` harness, so the c++17 probe form has
     no test leg.
   - NATERN: `mk() += 1` on a call result refused "not an addressable lvalue" (clang accepts; CFlat rule).

12. stack43-44 residue (TERNASG, TPLRIV):
   - TPLRIV: `U**` template beside `const void*` with a C++-returned `volatile int*` / `const volatile int*` picks
     `const void*` (CFlat drops volatile at that conversion; clang refuses). FB/FC narrowing and NAT (native operator)
     cells unchanged by ruling. Live pointer conversion templates (`operator T*()`) refused on pointer targets clang accepts.
   - TERNASG: plain `a = n` on a struct with a destructor runs one more destructor than C++ (assignment drops the old value
     by design); `mk() += 1` on a call result refused (CFlat rule).

13. stack45 (ANONSM 702934512, ANONSHR 702934512) residue + checks:
   - CLOSED: nn.NC.s (static inline member of a class in a nested unnamed namespace linked to an undefined symbol);
     ANONSM item 9; CHAINLEFT `template operator%(const T&, int)` beside plain `(const X&, long)`: `x % 3` = clang 41 on
     master since TPLRIV (re-probed 2026-12-01).
   - ANONSM (pre-existing, top-level `TS.s` too): an unnamed-namespace class static member reached by 2+ import groups has
     per-group storage (C++ correct) but a direct CFlat access `nn.NC.s = 7` silently binds group A's copy; ANONVAR refuses
     the plain-variable equivalent as ambiguous. Direction: same ambiguity refusal for class static members.
   - ANONSM commit headline says "the header's one object" - actually per-group storage (legs right, wording wrong).
   - ANONSHR: identical stateless method / template-call bodies across groups are now refused (conservative, not merged);
     eager parse refuses an invalid unnamed-namespace function body (clang agrees).
   - LOGAMB / HREFTERN / DELPTR in flight; PBYVAL parked (ruling: see cpp-reference-member-leftovers-after-t47.md).

14. stack48 (HREFTERN 702934512, VOLPTR 702934512, CGRREF 702934512) residue + checks:
   - CLOSED: item 9 HREFDBL `+=(int&)` with an lvalue ternary (HREFTERN); FOLDADDR native/C++ const global into `int&&`
     for C++ globals (CGRREF); item 11 anonymous-enum "takeT(int), takeT(int)" wording no longer reproduces after ANONSHR.
   - HREFTERN (pre-existing): `-=(long&)` with int arms accepted; `int*&` pointer arms refused (clang 55); a scalar `?:` on
     the LEFT of a class operator refused (clang 31); `c * fr(g ? a : (int)b)` accepted (clang refuses); operator=(int&)
     wording.
   - VOLPTR: local `const void* q = getv()` from a `volatile int*` result (c12/c14) - NEEDS A RULING (clang refuses the
     qualifier drop; CFlat locals have no volatile); an `auto` / `int*` local drops volatile; the constructor-argument path
     (c27) unchecked; a volatile int array decays to `const void*`; depth-2 `volatile int**` -> `int**` accepted; an `int*`
     argument to the o1/o3 overload pairs refused "cannot choose" (clang picks).
   - FOLDADDR forwarding ctor `K(pgci)`: KFWD in flight (brace 60 vs clang 61; paren / new refused).

15. stack49 (LOGAMB 702934512, ASGWORD 702934512, REFBASG 90cae002b, LREFOP 90cae002b, MEMWORD 90cae002b, STACKFIX49 90cae002b)
   residue + checks:
   - CLOSED: anonymous-enum `(int)` wording (item 11) no longer reproduces; RefB `x = 7` / `= 0` (REFBASG); a `?:` with scalar
     arms of different types was a storage join (wrong-slot writes int/short, int/unsigned, int/long into long&) - now a prvalue.
   - LOGAMB: `mk(0) || mk(3)` runs 4 destructors (clang 3).
   - ASGWORD/REFBASG: `NoAssign x; x = 0;` and RefB `x = nullptr` on a C++ class zero-store where clang refuses - NEEDS A RULING
     (is `= 0` the CFlat zero-init spelling on C++ classes too?); an ambiguous two-class-target `x = 7` keeps the storage wording;
     `x = 2.5` / `long q; x = q` refused (no-implicit-narrowing ruling, clang accepts).
   - LREFOP: `operator long&()` argument write lost (e05/e07); `operator long()` accepted at a `long&` (e06).
   - MEMWORD: a template static function used as a value prints 'tp.TT<int.f>'; an enum-class missing member says namespace.
   - STACKFIX49: the alias storage join (~8975) and the second ternary path (~11199) unprobed for mixed-type arms; C++
     `long` vs `long long` arms still join.
16. stack50 (KFWD 90cae002b, BRACEGL 90cae002b, DELWORD 90cae002b, HREFPTR 90cae002b, BOOLAND 90cae002b, VOL2 90cae002b,
   STACKFIX50 90cae002b) residue + checks:
   - HREFPTR: a cast arm of fixed-array type in a pointer `?:` at an `int*&` keeps the generic wording.
   - CLOSED: DELWORD/DELPTR2 live multi-level / `void*` conversion casts (DELPTR3 re-probe 2026-12-02: 32 cells match clang on
     master; guard legs 64850-64869).
   - BOOLAND (pre-existing): a `<=>`-generated `==` (`RS == se(5)`) accepted where clang says ambiguous; explicit `RE(int)` + `operator int` `<` refused.
   - VOL2/VOLDED: `int* volatile*` outer-level drop unchecked; `int* p = <volatile array>` assignment accepted.
   - KFWD/BRACEGL/KMPAREN: folded `double` header global into a forwarding ctor 50 vs clang 51; `KN{cl}` refused;
     `new KM(x, {1, 2})` refused (clang accepts - accept ruling pending). CLOSED: KW forwarding-template-only brace ctor
     (KWTPL re-probe 2026-12-02 on 90cae002b: ~30 cells match clang).
   - CLOSED: CONVREF native `alias int` + C++ `operator int&()` write (ALIASCONV 90cae002b, stack52).
   - CLOSED: C++ `operator&&` returning `int` (BOOLINT re-probe 2026-12-02: master matches clang 78/77, member and free).
   - CLOSED: TPLNAME nested-owner spelling `tp.TT<int.In>` (TPLNEST 90cae002b, stack52).
17. stack52 (ALIASCONV 90cae002b, SPACEQ 90cae002b, TPLNEST 90cae002b, KRSEG 90cae002b, KRNEW 90cae002b) + stack53 (RSEQ,
   VOLOUT, GIDALIAS, NESTCALL, NEWBRACE, NOVRV, EMPTYBR) residue:
   - KRSEG/KRNEW/NEWBRACE: paren `(int&, il)` + `(int, il)` given an rvalue accepted, clang ambiguous; enum class literal
     binds a mutable `EC8&`; DUP(E1&, il<int>) + DUP(E1&, il<double>) loses the write; native `new NS(a, list)` with a
     brace argument is an ICE; paren decl with two mutable-ref ctors refused (int lvalue at EI(E1&)+EI(int&), long lvalue
     at II(int&)+II(long&); clang picks the second). Same-backing enum paren forms: ENUMPAREN in flight.
   - EMPTYBR: decl-brace `K k{lc, {}}` write CLOSED (90cae002b; EMPTYBR2 guard legs). Nested `{{1}, {}}` still refused in two
     forms: paren temporary `T(lc, {{1},{}})` "nested brace lists cannot be passed to C++ yet" (MainListener_Declarations.cpp
     ~11761) and by-value call arg `f({lc, {{1},{}}})` "must be flat expressions" (MainListener_PostfixExpression.cpp ~13935);
     decl, copy-list and new forms already match clang.
   - SPACEQ: a `!=` refusal names '=='; nit: skip the clang query when a member takes the exact scalar type.
   - VOLOUT: `&*getov()`, a ternary of getov(), `&v2.ovp` (VOLRES in flight); `o(int* volatile*)` vs template `o(U*)`
     picks the non-template.
   - CLOSED: GIDALIAS declaration-order pick (fixed by ec1a8c4f6 ALIASDBL; GIDALIAS2 guard legs, stack60): an exact lvalue
     binds `alias int` in both orders; rvalue, const lvalue and `move` take by-value.
   - NOVRV: `(int)a` cast and a ternary with a literal arm still pick `alias`; `alias int` beside a widening by-value
     `i64`/`double` overload sends rvalues to `alias` (ALIASWIDE in flight).
   - TPLNEST/NESTCALL: `TT<int>.In2<double>.h` spelling; static data / `mk()` / `&In.h` on a nested template-instance
     class refused (NESTDATA reviewed CLEAN, lands next stack).
   - LIVECAST: function-pointer and array-pointer targets refused (pre-existing); `(void*)` cast and `void* p = int**`
     init refused (clang accepts).
18. stack54 (NESTDATA, ENUMPAREN, ALIASWIDE, DECLBR, NEWORD, KFOLD, VOLRES) residue:
   - ENUMPAREN: an enumerator at `CR(const E1&, il)` (`CR(k3.E1.A7, {1, 2})`) refused in decl and temporary form (clang 2).
   - ALIASWIDE: `nf(alias double)` + `nf(double)` with a double lvalue refused as ambiguous (the int version picks alias).
     `alias int` + `double` by design (no implicit int -> double at a call).
   - KFOLD: a `double` const header global in a forwarding brace ctor 50 vs clang 51 - needs a ruling on how const-value
     brace elements bind (only integer globals fold). KE{gl} / KM(gl, {1, 2}) no longer reproduce (CLOSED).
   - VOLRES: `t_pp(&v2.ovp)` through a deduced template accepted (clang refuses; needs the written-level pattern for
     non-wrapper template candidates).
   - NEWORD: nit, skip the clang query when a member operator takes the exact scalar type (not attempted).
   - t56 borrowed-closure block in Test/test_cpp_interop.cb (~16219) leaks a 20-byte __closure_env_new on master too
     (heap audit only, exit code unaffected).
   - In flight / pending landing: ENUMTMP, CMPAMB, ARRCAST, LIVECAST, RVBR, RVMOVE. Their residue so far: `RE > RE` same-class
     refused (clang via operator int); `CtorExact(int*&)` accepted (clang refuses); `(int*)arr` cast arm at by-value
     `int*`/`T*`/`T* const&` operators and `tcr`, `const T*&` template with a `const int*` lvalue, `const Box<T*>&` rvalue
     all refused (clang accepts); CFlat-defined `operator-(cm.RN, cm.RN)` makes `a - 5` refused (clang -2);
     `RL` with `operator<(const RL&, long)` accepts `a < 5` (clang refuses).

19. stack55 (ENUMTMP, LIVECAST, CMPAMB; 90cae002b) residue, PRE-EXISTING or out of scope:
   - LIVECAST: CLOSED - init / assign / cast to `void*` and the `p5(void*)` / `p5(const void*)` pick match clang on master
     (VPCONV 288-cell matrix, 2026-12-03).
   - CMPAMB: an unrelated member template `operator<` anywhere turns the no-viable-candidate skip off; so does a template
     `operator<` for another class in the same namespace; an enum second parameter is counted as viable; a template plus a
     non-template `operator<(RT,RT)` is refused.
   - Brace C++ ctor: `k3.SR2 p{k3.EC8.C7, {1, 2}}` at `EC8&` / `const EC8&`: CLOSED, not reproduced (BRREF run, 2026-12-03). `kn.EI` with an int lvalue
     and `kn.II` with a long lvalue at `int&` / `long&` overloads are refused (clang accepts).
   - `f({move x, {1}})`, a brace list as a C++ function argument, is refused in all forms ("has an argument with no C++ type").
20. stack56-58 (CRENUM, RVBR, RVMOVE, ARRCAST, ALIASDBL, RELCONV, ENUMLV, RELOPS) residue, PRE-EXISTING or needs a ruling:
   - ARRCAST: the same pointer-ref refusal has three wordings (PF and `pr` lack the "cannot bind an rvalue" clause); the leg at
     err_cpp_ternary_pointer_ref_arg.cb:22 could expect "cannot bind a pointer rvalue" instead (needs an ok for the read-only leg).
   - ALIASDBL: an int lvalue passed to a lone `alias i64` is accepted through a temporary, so the write is lost (ruling: widening or
     a hole).
   - RELCONV c: `RL < 5` with `operator long` + `operator<(const RL&, long)` is accepted; clang says ambiguous (ruling).
   - RELOPS: the instance-member template join at LLVMBackend_CxxRequestFunctions.cpp ~3862 bypasses TemplateNameJoin (latent).
   - RELOPS2: `a < 5` with a CFlat operator<(RN, RN) is refused (core operator<(string, string) blocks the skip); with a
     non-explicit RI(int), `5 - a` is the built-in but `a - 5` is the CFlat operator (ruling); operator-(RN, double) with `a - 5` is
     refused; operator-(RN, CS) with a CFlat CS(int) converting ctor is refused; operator-(RN, rn.E) accepts int -> C++ enum.
   - ENUMLV: II/RF enum lvalue in the temp form is accepted where clang refuses.
21. stack59 (RELOPS2, ALIASCONST, BRACEARG; ec1a8c4f6) residue, PRE-EXISTING or out of scope:
   - ALIASCONST: a non-const double lvalue at `f(const alias double)` beside `f(double)` is reported ambiguous.
   - BRACEARG: a C++ class element inside a braced argument (`f({cls, {1}})`) is refused.
   - FWDBR (in flight): non-forwarding templates C(const T&, IL) / C(T, IL) / C(T&, IL) are refused; a direct-list enum lvalue at
     F3 reports "__cflat_dbrace" no overload; an enum lvalue at FY(E&, IL) is refused.
22. stack60 (LIVECAST2, RELOPS3) residue, PRE-EXISTING or needs a ruling:
   - RELOPS3 b: `operator-(RN, CS)` with a CFlat CS(int) converting ctor is refused - operator callees are kept out of the native
     converting-ctor fallback (LLVMBackend_Overloads.cpp ~10587 `!operatorCallee`, 2c0221a2b); lifting it needs a ruling.
     `a - a` for (RN, E) / (RN, CS) still refused (a class operand never reaches the scalar predicate).
   - RELOPS3: the relational fallback does not use ScalarOperandProvablyUnviable, so `operator<(RN, double)` with `a < 5` is refused
     (clang true); a CFlat unary `operator-(RN)` is ignored for `-a` (-3 vs 9).
   - LIVECAST2: CLOSED by design - CFlat `const T* v` is whole-word const (doc/LANGUAGE.md, internal/plan/cflat-const.md), so the
     variable is not reseatable; native `v = &k` is refused the same way (VPCONV 2026-12-03, same reading as the CDECL check).
   - RELUN (stack74 07cfa11cd): an int / double literal on a (RN, long)-only class is refused like clang. RELOPS3 (a)/(b) cells
     did not reproduce on master in that run (2026-12-03). RELCONV (stack75 07cfa11cd) ranks the rhs against user operator params.
     Residue: a C++-declared `operator<(RC, long)` with `a < 5` accepted where clang refuses; (RN, int) with a bool rhs refused
     (clang 3).
     RELCONVE (stack78 07cfa11cd): both CLOSED - clang decides C++ free scalar operators vs the built-in, a bool
     operand ranks an `int` operator param as the promotion, `const long&` operator params bind by value. Open (= master):
     a CFlat-declared (RN, double) operator accepts an int rhs where clang says ambiguous (48 cells, needs a ruling).
     BOOLLIT (stack84 5721567a2): bool literal / variable / comparison into native int+long sets and operators now pick int (imported
     C++ plain calls were already right). Residue (= master): bool into (double, long) / (float, long) picks long, clang ambiguous.
     BOOLFL (stack89 5721567a2): bool into a native (floating|integer) set is ambiguous like clang when an integer overload is
     viable for the whole call (single and multi-argument, members, ctors, operators); a floating-only set still refuses bool.
     Open (= master): `h(double)` + `h(E)` with `true` picks E (clang double - bool does not convert to an enum); a native
     `hm(double)` and an imported C++ `hm(long)` never form one overload set (clang ambiguous) - both need a ruling.
23. stack61 (LVREF, RELOPS4) residue, PRE-EXISTING:
   - LVREF: `f(T)` + `f(const T&)` with int / enum / scoped enum picks by-value; clang says ambiguous.
     CLOSED (Box 19 LVAMB e00e61cbb, landed 2026-12-06): the ruling below is built.
     RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PARENT MEANING, clang's verdict; the master pick is
     declaration-order dependent, which no parent has): an lvalue (or const lvalue) argument over `f(T)` + `f(const T&)` is
     AMBIGUOUS like clang, for int / char / short / long long / double / enum / scoped enum, free functions and constructors
     alike. Rejected: keeping the const& (or first-declared) pick by design. The literal / prvalue rows keep the existing
     ruling (by-value beats a materialized const& temporary). Test consequence: MIX18 r3 legs 65065 / 65066
     (Test/test_cpp_interop.cb:20575, cpp_mix18_overloads.hpp) retire to err_ legs; the parked PBYVAL patch
     (scratch/repro_keep/pbyval/pbyval_parked.patch: err_cpp_byvalue_ref_ambiguous.cb, cpp_pbyval.hpp, legs 99062-99067) is the
     starting point and the 28 LVAMB cells become refusals. Turns compiling calls into errors. Buildable (run PBYVAL + LVAMB).
     Original text (LVAMB 2026-12-02, proposed): 28 of 240 cells are wrongly accepted (matrix + root cause in
     scratch/repro_keep/lvamb/scratch/lvamb/). The two overloads collapse into one CFlat candidate, so the tie path never runs
     (refused-by-value block in LLVMBackend_Overloads.cpp ~10630 ignores non-refused siblings). Blocker: MIX18 r3 pins the int/char/
     short/long long identity lvalue to the const& pick (Test/test_cpp_interop.cb:20575, leg 65065, cpp_mix18_overloads.hpp) where
     clang says ambiguous. Question: refuse like clang and re-pin those MIX18 legs, or keep the const& pick by design? Prvalue
     by-value over a materialized const& temp stays (existing ruling in cpp-reference-member-leftovers-after-t47.md).
   - LVREF: `const long cl = 7; lv.II k{cl}`: CLOSED, not reproduced (CNARROW run, stack75 07cfa11cd, 2026-12-03).
   - RELOPS4: with a class derived from RN declared in the header (`struct RD : RN`), `a - 5` with CFlat operator-(RN, RN) is refused
     (clang -2; without RD CFlat gives -2 too).
   - VOLAMB: depth-2 `{int**, int* volatile*}` with an `int**` argument is ambiguous and lists `a8(int**)` twice (clang picks int**).
   - expect_error FAIL lines print the localized (en.json) reworded message, not the source text the substring is matched against,
     so a correct-looking substring can appear not to match (see also p2 expect-error-substring-source-check-loose).
   - NEWNS: two same-arity native ctors taking different structs at one position (`NO(int, P)` / `NO(int, Q)`) refuse a brace argument
     as ambiguous even when the brace names a field only P has (decl and new forms alike). The new refusal "brace arguments to native
     constructors require a CFlat struct parameter" (C++ class parameter) is unpinned by any test.
   VOLAMB `a8(int**)` listed twice: not reproduced (VOLREF review, stack73) - closed.
24. stack63 (FWDBR, CSENUM) + ENUMMV residue:
   - FWDBR: after `move q`, reading q is refused on paren/new/temp but accepted on direct brace.
   - FWDBR: by-value and `const T&` forwarding template ctors on paren/new/temp: CLOSED, not reproduced (CNARROW run, 2026-12-03).
   - CNARROW (stack75 07cfa11cd) fixed brace free-function narrowing and the imported-enum forwarding lvalue. Residue (= master):
     a brace element at a `const long&` parameter binds a copy.
   - ENUMMV (b): moved const native enum to KM ctors: paren 19, direct brace 22; clang 12 on both (enum -> int prvalue binds
     `int&&`). Two fix attempts failed, root cause not located.
   - const enum lvalue at direct brace (`BE k{e, {1}}`): CLOSED, not reproduced (BRREF run, 2026-12-03).
   - PRE-EXISTING: moved `long` to `KI(int&, const int&, int&&)` on paren/new/temp fails naming the internal `__cflat_tpl_<hash>`
     wrapper; clang 30.
25. VOLTPL residue (PRE-EXISTING):
   - Deduced reference bound to a pointer object that is itself volatile is accepted (`a1(U*&)` with an `int* volatile` lvalue -> 1,
     `a5(U* const&)` -> 5); clang refuses. The volatile check reads only the pointee, never the bound object's own qualifier.
   - `a12(U* const*&)` with an `int* const*` lvalue refused, argument spelled `(int**)`; clang 12. Volatile `int*` refusals for a4/a8
     print the argument as `(int*)`.
   - Non-template `int**` overload beside a template: no fallback to the viable template (VOLTPL r1 out-of-scope note).
   VOLREF (stack73 07cfa11cd): the a1/a5 wrong-accept does NOT reproduce (master refuses like clang; closed); volatile now spelled in the
   refusals; brace element from a volatile pointer object binds `T* volatile &` (KA picks 1, KD/KF refused, aliasing kept). Open (= master):
   `int* const volatile` object at brace KA/KB/KG refused (clang 1/2/7; spelling drops the top-level const); paren/temp/new KB/KC/KE/KG
   from an `int* volatile` refused; brace-call `f({gpv})` refused (clang 11/12/13).
   VOLCV (stack75 07cfa11cd, cache 396): all of the above CLOSED (37 cells = clang). Open (VOLCV2 in flight): an `int* const
   volatile` object at paren/temp/new `KB(cvp)` (clang 2) and the brace-call `kcv({cvp})` (clang 13).
   VOLCV2 (stack77 07cfa11cd, cache 400) CLOSED those. Open (= master): a plain `int* const` object
   (not volatile) at paren/temp/new KB/KD/KG (clang 21/41/71) and at brace calls `fa({cp})` / `fd({cp})` / `fg({cp})` (plain calls accept).
   VOLCV3 (stack78 07cfa11cd, cache 401) CLOSED those (+ template KT(U&) deduces U = int* const).
   Open (= master, VOLCV3 review): WRONG-ACCEPT + RUNTIME CRASH - a plain call into a C++ template `U&` drops the bound
   object's top-level const (CFlat deduces U = int*, clang U = int* const), so a write through it compiles and the binary
   SIGBUSes (exit 138) storing into the read-only global. Repro (wr.hpp + wr.cb, `import cpp "wr.hpp";`):
     namespace wr { inline int ni = 9; inline int* const cp = &ni;
       template <class U> int wt(U& r) { r = nullptr; return 1; } }
     extern int main() { int r = wr.wt(wr.cp); return wr.cp == nullptr ? 50 : 60; }   // clang refuses wt(cp)
   Also open: direct brace `KX w{cp}` refused for every ctor (even by-value KA); `auto lp = cp; ff({lp})` refused while `ff(lp)` accepts.
   VOLCV4 (stack79 07cfa11cd) closes the direct brace + braced pointer-lvalue cells. TDCONST (stack80 07cfa11cd,
   cache 403->405 merged) closes the U& const-drop crash (+ field, auto&, member template, U&& forward on cv pointer objects). Open (= master):
   template `mx(U&)` + non-template `mx(int*&)` overload set refused for cv pointer objects (clang picks the template, 10); the
   brace-form refusal `tcon({x})` named `__cflat_brace_arg` - CLOSED by BRACENAME (stack82 07cfa11cd, spelled `initializer list`;
   only the template no-match site has a leg).
   TDCONST2 (stack81 07cfa11cd) closes the mx(U&)+mx(int*&) set on all four cv objects (mxc(gp) 20->10). Open (= master): volatile twin
   `template mxv(U&)` + `mxv(int* volatile&)` with plain `int*` gives 20 (clang 10); `nv(int*&)` + `nv(int* const volatile&)`
   with `gp` refused "cannot choose" (clang picks int*&, 1) - ref-binding cv tie-break only handles const.
   REFCV (stack82 07cfa11cd) closes both (+ pv/vr/vq bind and one-sided tie cells). REFCV2 (stack83 5721567a2) closes dd(vpp)/de(cgpp)/de(vpp)/m.f(vp) and the lone vq1(gp) bind. Open (= master): inherited overload
   set `dd.f(vp)` (base-dedupe sigKey ~CRecords 9597 has no object-volatile tag; TypeAndValue lacks the flag - design); `M2 { f(int*
   volatile&); f(int* const volatile&) }` CLOSED by M2CV (stack84 5721567a2). Open (= master, REFCV review): `dd(vpp)`, `de(cgpp)`, `de(vpp)` (int** ref sets) and member
   `m.f(vp)` refused where clang picks one - a non-viable candidate's diagnostic fires instead of the candidate dropping out.
   Also (= master, REFCV r3): single `vq1(volatile int*&)` called with a plain `int*` accepted (1); clang refuses the binding.
26. RDDERIV residue: `a - d` fixed by DERIVOP; scalar-left user operator pick by RDRIGHT (stack69); by-value C++ class at a CFlat
   operator by BVOP (stack70). Open: a CFlat struct with a C++ field (`CH { bv.PD f; }`) by value at a CFlat operator is refused
   (clang: one copy + one dtor) - same missing-storage gap on the CFlat-struct path. RDRIGHT: 24 clang-ambiguous scalar-left cells
   keep the builtin value (clang refuses); the early block still resolves `operator<op>` by name rather than calling the winner.
   CHBV (stack71) fixed the CFlat struct with a non-trivial C++ field (left/both). Open: right-only `5 - x` refused for all structs;
   `move a - 5` with such a struct refused (clang accepts) - a named move-only struct cannot reach a by-value CFlat operator.
   RDAMB (stack72 07cfa11cd) refuses the clang-ambiguous scalar-left cells (51 matrix cells, `5L - b`, `2.5 - b`, `5L < b`, C++ const&
   vs CFlat by-value tie) and calls the unique winner directly. Open (PRE-EXISTING; SLNAT stack76 since landed scalar-left native/C++ right operands - re-probe these before a run): native CFlat struct with scalar-left
   CFlat operators `5 - c` refused (clang 50/51); `2.5 + n` with (double, N) + (long, N) refused (clang 210).
   MOVEOP (stack85 5721567a2): `move a - 5` / `move a + b` / `move a + move b` on the non-unique holder = clang; `[unique]`
   holders keep the refusal. MOVEOP2 (stack90 5721567a2): `move a <op> x` for all 17 operators incl. shifts, `move (a)`, compound
   chains = clang values and counts. Open (= master): plain `a << 2` (no move) on a holder with a C++ field refused "cannot pass
   struct by value" (clang 12103); scalar-left `2 * move a` / `b * b * move a` refused (clang 302013 / 355215) - CLOSED by SHIFTCP (stack92
   5721567a2: plain holder shifts, scalar-left moves incl. char promotion, native `2 << n`, namespaced holder-left shift lookup).
   Open (= master): [unique] holder passed by value WITHOUT move (`take(u)`, `2 * u`) silently moves and leaves the source readable;
   `2 << u` VerifyModule CLOSED by USHL (stack96 5721567a2: scalar-left [unique] rhs reroutes to the user operator like `2 * u`; struct operands without an operator -> "no operator '<<' for type 'X'"); `2 % qa` / `qa >> 2` global + Q CLOSED by OPRANK
   (stack98 5721567a2: CFlat global + operand-namespace operators ranked as one set, identical best = ambiguous, literal rhs/lhs
   ranks as int incl. compound + shifts). Member vs free same signature CLOSED by OPAMB (stack99: exact
   member/free tie of the ranked winner = ambiguous). Open (= master, clang ambiguous): C++ vs
   CFlat operator same signature (200); `(char, long)` pair with an int literal picks long - RULED 2026-12-04 (main session, from the implicit-narrowing-at-calls
   ruling): BY DESIGN for native CFlat operators, int -> char is narrowing and not equal-rank with int -> long; clang is not the oracle
   for native-operator integer ranking. MEMRANK 5721567a2 (box 19) closed P2: member `%(long)` + free `%(QH,long)` + free
   `%(QH,int)` with an int variable now ranks member and free candidates as one set and picks the exact free int (300, = clang).
   Also open (= master): generic free `operator%<T>(T, int)` never found for a plain struct operand. UNSNS (stack87 5721567a2) closed the namespaced `[unique]` holder cell (refused like the global one). Previously open: a NAMESPACED `[unique]` holder (`namespace Q { [unique] struct UHolder {..} }`)
   `move a - 5` is accepted with one dtor short (35011 vs clang 35012; master path, IR identical); `move a * 2` refused (clang
   accepts); `a + move a` accepted (= C++ `a + std::move(a)`, read before move - ruling if it should refuse).
27. LVCLV residue: closed by LVPAR2 + CLREF (stack69/70); brace const-global cells pinned by LVBRACE legs.
28. CLNARROW residue: const lvalue stored by address at brace fixed by CLREF (stack69). Paren temp `T(x)` with a long / double
   source refused ("no constructor matches ('i64')"); clang accepts as a functional cast - likely by design (no implicit narrowing).
29. VOLAMB2 residue: paren/new/temp multi-level cv pointers fixed by VOLPAR (stack70). Closed: the temp-form "('')" argument list
   (VOLREF, stack73). CLOSED: a CFlat struct pointer into a C++ `void*` ctor param on the direct brace form (BRREF, stack74
   07cfa11cd). Open (BRREF residue): paren `KT(ph, {1})` refused (clang 4).
   CLOSED (Box 19 KTBRACE e00e61cbb, landed 2026-12-06): the KTPAR ruling below is built (template picks under the `void*`
   stand-in refused; void_t / decltype SFINAE defaults count as constraints).
   RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PRECEDENT bridge R2 2026-09-23 (maintainer) "a plain CFlat
   struct is never a C++ template argument"; proposed 2026-12-04): the `void*` stand-in for an unmapped CFlat struct pointer
   applies ONLY to plain non-template `void*` / `const void*` parameters; deducing a template parameter from a CFlat struct
   pointer is refused "has no C++ spelling" on EVERY route, brace included. Rejected: accepting T = void on every route and
   pinning the OvT pick. Supersedes the brace acceptance master has today. Test consequence: paren `KT(ph, {1})` stays refused
   by design; brace `KT k{ph, {1}}`, `VP s{ph, {1}}` on a mixed template / non-template set, OvT and IsVoid brace cells (1 today,
   clang 2 for a C++ twin) become err_ legs - compiling programs turn into errors; the all-non-template sets KTPAR r2 landed keep
   clang's values. NOT decided: the unrelated-arity template ctor beside `VPX(void*, il)` (refused, clang 1) stays open.
   Original proposal 2026-12-04 (KTPAR review r1, box 19): BRREF spells an unmapped CFlat struct pointer as `void*` for C++, and that
   stand-in reaches TEMPLATE parameters (`T*`, `T`), so clang deduces T = void where a C++ twin deduces T = Hf: `OvT(void*, il)` +
   `template<class T> OvT(T*, il)` picks the non-template (clang the template), `is_void<T>` / by-value `T` observe void. Master
   already does this on the direct-brace form (OvT/IsVoid brace = 1). Pick: the stand-in applies ONLY to plain `void*` /
   `const void*` parameters (non-template); template deduction from a CFlat struct pointer is refused "has no C++ spelling"
   on every route incl. brace (bridge R2: a plain CFlat struct is never a C++ template argument; KTR/T& already refused). So
   paren `KT(ph, {1})` stays refused by design and the brace `KT k{ph, {1}}` acceptance is withdrawn. Other option: accept
   T = void on every route and pin the OvT overload pick with a leg. KTPAR r2 (stack86 5721567a2) lands only the non-template part
   (all-non-template void* / const void* / bool sets = clang) pending the ruling; legs in test_initializer_list.cb. Open (= master):
   a set with an unrelated-arity template ctor beside `VPX(void*, il)` is refused (clang 1; arity filter would accept); brace
   path mixed sets pick the non-template (`VP s{ph, {1}}`, OvT, IsVoid: 1 vs clang 2) - the brace half of this ruling.
30. VOLOBJ residue: CLOSED - xvalue / const-drop / PV_N3 by VOLXV (stack68 07cfa11cd); `a12(U* const*&)` by TPLCV (stack72 07cfa11cd).
31. DERIVOP residue: `d - a` with CFlat op(XN,XN) + op(XD,int) picks op(XN,XN) by the tier rule (derived-to-base beats a user
   conversion); clang says ambiguous - accepted by review, clang-faithful refusal would need a ruling. Equal-rank CFlat overloads
   f(XN) / f(XP) with an XM deriving from both pick by declaration order (clang ambiguous), same as the pointer-to-base case.
32. FWDTPL residue (silent picks fixed by TPLPICK, direct-brace / `fpr(int*&&)` borrowed move by DBMOVE, stack68 07cfa11cd):
   reading a C++ class value after `move a` is refused on all forms (24 cells) - CLOSED (Box 19 CPPMOVED e00e61cbb, ruling B15).
33. PLUSEXP residue (PRE-EXISTING; probe scratch/repro_keep/plusexp/scratch/rev_plusexp_opus_probe.sh after landing): class-on-left
   `c + "xy"` with an implicit `operator const char*` is refused (clang accepts; class-on-right works); pointer arithmetic through a
   conversion refused; a class with both `operator const char*` and `operator int` gives an ambiguity error (clang 12); an empty class
   (`IP`) fails "not initialized on the stack".
   - CONVLHS (a2531493b, stack69) fixed the {const char*, int} both-conversion class against an int/float operand <= 32 bits
     (`c + 5` -> 12). Still open: pointer-only class-left (`c + "xy"`, `c + 1`), string-literal / char* cells, empty `IP`;
     64-bit non-ptrdiff_t operands (`long long`, `size_t`, `5L - c`, `c * 5L`, `c < 9L`) refused as ambiguous where clang only
     ties on exactly ptrdiff_t at `+` / pointer-left `-`.
   - PTRLHS (4bf466e1c, stack69) fixed the 64-bit non-ptrdiff_t operand cells (clang ties only on exact ptrdiff_t at `+` / class-left
     `-`). Correction: class-left `c + "xy"` with ONLY `operator const char*` is refused by clang too (not a gap). Still open: with
     `operator int` also present, clang accepts `c + "xy"` as int + pointer (reads 'h'), CFlat refuses; pointer-only class `c + 1`,
     `1 + c`, `c - 1` refused (fails inside ApplyCxxConversionOperator / CreateOverloadedFunctionCall); empty class `IP`.
   - PTRONLY (stack73 07cfa11cd) lowers built-in pointer arithmetic through a class conversion (pointer-only class `c + 1`, `1 + c`,
     `c - 1`, multi-level targets, `void**`, differences with inner-cv matching, writes through const conversions refused). Open:
     {int, long} class `gk + t` refused (clang 98); `volatile int**` conversion target never reaches the conversion path (`**(VIPP + 1)`
     clang 20; difference refused); a depth >= 2 volatile-pointee conversion is refused even on the difference path (clang 1/0).
     Empty class `IP`: only a "not initialized on the stack" warning (bare `pe.IP c;` compiles); its `c + 2` is the pointer-only cell.
   - TWOI (stack77 07cfa11cd, landed): {int, long}-style multi-conversion classes rank against ptrdiff_t
     (`gk + t` 98; clang-ambiguous sets refused), `volatile int**` targets and depth >= 2 cv differences = clang. Open (= master): a
     converting class as the index in `p[t]`, `q += t`, `q -= t` refused for every class; {int, const char*} at `(p + 2) - t`
     (clang 11), `p == t`, `p < t` refused.
   - PTRIDX (stack79 07cfa11cd): `p[t]`, `q += t`, `q -= t` rank against ptrdiff_t like `p + t`; unsigned / bool sole conversions
     zero-extend (also fixes TWOI `p + t`). `arr[t]` CLOSED by ARRIDX (stack83). Open (= master): CFlat declared-const
     `const char* q` refuses `q += t` (by design). ICP / ICP2 (stack80) take the comparison / difference cells.
   - ICP (stack80 07cfa11cd) + ICP2 (stack80 07cfa11cd): comparisons ==/!=/class-left relational through a class's pointer
     conversion; double conversion makes ptr - class ambiguous; cv-ranked pointer pick (two-conversion classes, char* (p+2)-t = 11,
     void* ==/!=). `(const char* p + 2) - t` with {int, const char*} is AMBIGUOUS in clang (master refusal correct). Open:
     {int, double, const char*} `p + t` picks int (clang ambiguous; CLOSED by ARRIDX stack83 07cfa11cd, + `arr[t]`), multi-level
     comparisons through a composite pointer type refused, string-literal left operand, pointer-left `<=>`.
   - ICP3 (stack81 07cfa11cd): pointer-left `p < t` etc vs a converting class; equal-rank qualification ties from different source
     cv into one destination are ambiguous (CC2/CCV/CV2/CV3 into const volatile char*). Nit: the call form says the generic "no
     overload matches" instead of naming the ambiguity; the assignment form spells the destination without cv.
   - ICP4 (stack84 5721567a2): pointer-left `<=>`, string-literal left, composite pointer comparisons. Residue (PRE-EXISTING, = master
     refusal): `void*` vs class -> `int**` (clang 0); function pointer compared through a class conversion; defaulted `<=>` on a
     CFlat struct with a pointer-converting class field reported "deleted" (clang accepts); `TP <=> TP` (both operands one class
     converting to int*) refused (clang accepts).
     TPSS (stack87 5721567a2): `void*`/class -> `int**`, defaulted `<=>` over a pointer-converting field and class/class pointer
     `<=>` = clang, one conversion per side. Open: function pointer `<=>` through a class conversion (refused, brief scope);
     `<=>` between classes with only `operator int()` refused - CLOSED by SPINT (stack89 5721567a2: scalar
     conversions for `<=>`, one conversion per side, bool vs non-bool refused like clang). SPENUM (stack91 5721567a2): a class converting to an
     unscoped enum takes `<=>` through the scalar path, enum promoted like C++ + usual arithmetic conversions (same enum, sub-int
     enums, Neg vs long/short, EL vs int = clang; mismatched enums, Color vs int var, scoped vs int refused = clang). SPENUM2
     (stack94 5721567a2) CLOSED sub-int unsigned enum vs unsigned, `EUI <=> 3`, scoped vs same scoped enum, defaulted `<=>` over
     a class-converting field (scoped-enum gate RAII-closed on a throwing return). ENUMOPS (stack96 5721567a2) CLOSED raw enum
     arithmetic / bitwise / shift / `<=>` vs clang (1484-cell matrix), the stale lastCallReturnType signedness miscompile (`uv - SI`),
     floating operands of `% & | ^ << >>` and their compound forms refused ("requires integer operands", C++ wins).

## Rulings 2026-12-05 (batch for the residue lines above that say "needs a ruling"; found by tag)

Every line is RULED 2026-12-05 (maintainer, accepted the rule-issues pick; rung named per line). Standing rule used: an imported
C++ callee or class follows clang's verdict and counts; a NATIVE overload set or operator follows CFlat's own ranking (2026-09-04
no implicit narrowing at calls), where clang is not the oracle. None of these was spiked today - the measured values are the ones
recorded in the items above, so each fix run re-measures its cell first.

CLOSED (Box 19 CFLATOWN e00e61cbb). B1 (item 1, CSEPIMP same-name struct; COMPILER SAFETY + the pinned OpqClash design "CFlat owns its name"): a CFlat struct and a C
definition of the same tag with NO forward declaration keep the CFlat layout in CFlat code, exactly as with the forward; the silent
switch to the C layout is a miscompile. Test consequence: an OpqClash twin without the forward header reads `sizeof` 8 and the C
`opq_clash_size()` 16. NOT decided: passing the CFlat value to a C function typed with the C tag (different pointees: BLOCK).
CLOSED (Box 19 BVALUE e00e61cbb). B2 (item 4, ANONENUM `ov(CA)`; PARENT MEANING, C and C++ agree an enumerator that fits int is int): `ov(CA)` over `ov(int)` /
`ov(uint)` picks int. Test consequence: one value leg flips uint -> int.
B3 (item 6, `explicit operator int` + `operator double` into a C++ `k(int)`; PRECEDENT 2026-09-30 late batch "C++ call args keep
CFlat's strict conversions" + 2026-10-13 "no implicit floating -> integer"): STAYS REFUSED by design (clang 40002); `(int)x` is
the spelling. No leg moves; record only.
CLOSED (Box 19 ENUMAMB e00e61cbb). B4 (item 11, anonymous `enum CE` vs `namespace CE` / named `enum CE` from another header; PARENT MEANING, clang refuses the name):
a use of `CE` that resolves to two different entities is refused as ambiguous for the WHOLE name (`CE` as a type and `CE.C` alike);
no per-member binding, declaration / import order never decides. Test consequence: the two silent binds become err_ legs; members
of a shared anonymous enum that both imports see as one entity are unaffected. Turns a compiling program into an error.
B5 (item 14, VOLPTR c12 / c14 `const void* q = getv()` from a `volatile int*` result; PRECEDENT 2026-11-18 (maintainer) "CFlat
has no volatile ... KEEP ACCEPTING, by design"): stays accepted; the `auto` / `int*` local dropping volatile is the same answer.
No leg moves. NOT decided: depth-2 `volatile int**` -> `int**` and the o1 / o3 "cannot choose" pairs (bugs, not rulings).
CLOSED (Box 19 BREFUSE e00e61cbb + NULLASGN e00e61cbb; header-constexpr / rank residue NULLASGN2 e00e61cbb; declaration init NULLASGN3 e00e61cbb). B6 (item 15, ASGWORD / REFBASG `NoAssign x; x = 0;` and RefB `x = nullptr`; COMPILER SAFETY - a raw zero store over a live C++
object runs neither its assignment operator nor its destructor - and clang refuses): REFUSED. `= 0` / `= nullptr` is not a
zero-init spelling for an existing C++ class object with no viable operator= or converting constructor. Test consequence: two err_
legs; `x = 2.5` / `long q; x = q` stay refused (narrowing). Turns a compiling program into an error.
CLOSED (Box 19 BVALUE: does not reproduce, master already = clang; record only). B7 (item 16, KMPAREN `new KM(x, {1, 2})`; PARENT MEANING, clang accepts): ACCEPT, value and counts = clang. One value leg.
CLOSED (Box 19 BVALUE e00e61cbb). B8 (item 18, KFOLD const `double` header global in a forwarding brace ctor, 50 vs clang 51; PARENT MEANING, clang's value): a
const floating header global binds as clang binds it (an lvalue of `const double`, not a folded prvalue); expected 51. Integer
globals keep folding where clang's pick is the same.
CLOSED (Box 19 BREFUSE e00e61cbb). B9 (item 20, ARRCAST wording; DEFAULT): OK to edit the read-only leg Test/errors/err_cpp_ternary_pointer_ref_arg.cb:22 to expect
"cannot bind a pointer rvalue"; the three sites share that one wording.
CLOSED (Box 19 BREFUSE: does not reproduce; record only). B10 (item 20, RELCONV c `RL < 5` with `operator long` + C++ `operator<(const RL&, long)`; PARENT MEANING, clang ambiguous):
REFUSED as ambiguous. One err_ leg. Turns a compiling program into an error.
CLOSED (Box 19 OPCONV e00e61cbb). B11 (item 22, RELOPS3 b `operator-(RN, CS)` with a CFlat `CS(int)`; PRECEDENT 2026-09-26 converting-constructor ruling "implicit
converting ctors for native, all one-arg" + C++ meaning): LIFT the operator exclusion - operator arguments use native converting
constructors like any call, equal-rank candidates are ambiguous. Test consequence: `a - 5` through CS(int) is a value leg; the
fix run lists every existing operator cell whose pick changes (core `string` operators first) before landing.
CLOSED (Box 19 BREFUSE e00e61cbb native set; the imported-callee shape does not reproduce). B12 (item 22, `h(double)` + `h(E)` with `true`; PARENT MEANING, C++ over C): bool -> enum is NOT an implicit conversion at a
call, so `h(E)` is not viable; the call then follows the existing rule for the remaining set (a floating-only set refuses bool,
BOOLFL). Test consequence: `h(true)` becomes "no overload" (today it runs and picks E). Turns a compiling program into an error.
B13 (item 26, `a + move a`; PRECEDENT explicit-move ruling "explicit `move x` leaves the source readable" + C++ `a +
std::move(a)`): stays accepted, operands evaluate left to right. No leg moves.
B14 (item 31, DERIVOP native `d - a` tier pick; DEFAULT, native set): stays - derived-to-base beats a user conversion in a NATIVE
operator set; the clang-faithful ambiguity is not adopted. The f(XN) / f(XP) declaration-order pick for an XM deriving from both
is NOT covered (that one is a bug: equal rank must be ambiguous, as ruled for nullptr in the interface-call file).
CLOSED (Box 19 CPPMOVED e00e61cbb). B15 (item 32, reading a C++ class value after an EXPLICIT `move a`; PRECEDENT explicit-move ruling (2026-07, maintainer) + bridge
R1 2026-09-20 "map directly onto C++ concepts"): ACCEPTED - the moved-from C++ object stays a live object in C++'s moved-from
state, readable and assignable, destroyed once at scope end. The implicit sink path keeps its use-after-move refusal. Test
consequence: the 24 FWDTPL cells become value legs with clang's values and counts.

Left open on purpose (each needs a build or a measured twin a read-only run cannot produce): `delete[_]` on an opaque pointee
(item 1; which allocator family owns the block is unmeasured); `gen<T>` returning `CM(1, v)` "cannot return alias" (item 2;
ownership of a comma result, no repro in the file); ALIASDBL int lvalue into a lone `alias i64` (item 20; refusing it would hit
every `alias K key` container call with a narrower argument, blast radius needs a build); RELOPS2 `5 - a` vs `a - 5` asymmetry
with RI(int) (item 20; no clang twin recorded); the native (RN, double) operator accepting an int rhs (item 22; conflicts with
"int -> floating is not viable at a native call", the 48-cell matrix has to be re-read); native `hm(double)` + imported C++
`hm(long)` as one overload set (item 22; a design item: cross-language overload sets).

## Rulings 2026-12-16 (Fable, delegated by the maintainer; the six items "left open on purpose" above, each spiked on master f68c2f7cd)

Probe header for C1, C4, C5, C6 (clang++ -std=c++20 twins define the same operators / functions in C++):
```cpp
namespace h8 {
struct Opaque;
inline Opaque* mkOpaque() { return (Opaque*)::operator new(16); }
struct RI { int v; RI(int x) : v(x) {} operator int() const { return v; } };   // converting ctor + operator int
struct RJ { int v; RJ(int x) : v(x) {} };                                      // converting ctor only
struct RD { int v; explicit RD(int x) : v(x) {} operator int() const { return v; } };
struct RE { int v; explicit RE(int x) : v(x) {} };
}
inline int hm(long x) { return 2; }
inline int hq(long x) { return 2; }
```

C1 `delete[_]` on an opaque pointee. RULED 2026-12-16 (Fable, delegated by the maintainer; PRECEDENT 2026-11-04 (maintainer) "the
two new / delete families must not be mixed - a documented error with no diagnostic"; veto open): STAYS ACCEPTED, no diagnostic.
`delete[_]` is the storage-only release and waives exactly the destructor that makes `delete p` refuse an incomplete type; whether
the block came from the C++ family is the user's contract until internal/plan/cpp-one-allocator-family.md phase 1 makes it one
family. Rejected: refusing it like `delete p`. No leg moves. Measured: `h8.Opaque* p = h8.mkOpaque(); delete[_] p;` rc 0, runs
(macOS); `delete p;` rc 1 "cannot 'delete' 'h8.Opaque': its type is incomplete here ..."; clang++ accepts `delete p` (warning).

C2 `gen<T>` returning `CM(1, v)`. LANDED 161c7bcc1 (CMRET): a function-like header macro's pointer result is a plain borrow in
returns, operands, casts, `?:`, `??`, `*`, `[]`, `->`. `return (1, v);` stays refused (tuple). MACBOR (owning argument) not decided.
Open, all as master before it: `#define CMF(a, v) ((a), (v))` with a `fnp*` argument (`int (*)(int)` pointer to pointer) - the
argument is spelled to C++ with one star too few and the header boundary has no type for `fnp*` (`static inline fnp* t(int, fnp*)`
finds no overload either): `#define DFP(a, v) ((a), (*(v))(4))` over `fnp* pz` crashes; `CMF(1, pz)` before `CMF(1, z)` in one
file is refused, the reverse order works; nested `CMF(1, CMF(2, fn))` refused; a macro yielding an array of function pointers
crashes as a `?:` arm. `return CM(1, std.move(v))` refused though the inline twin is accepted.

C3 ALIASDBL. RULED 2026-12-16 (Fable, delegated by the maintainer; PRECEDENT doc/LANGUAGE.md "`alias` Parameter": "a literal, a
converted value or a call result has no storage to borrow, so the caller spills it into a slot ... like binding a C++ `const&` to a
temporary"; veto open): an `int` lvalue passed to a lone `alias i64` STAYS ACCEPTED through a widened temporary; a write by the
callee lands in the temporary, as documented. It is widening, not a hole. Rejected: refusing it (every `alias K key` container
call with a narrower argument, e.g. `dictionary<i64, int>.add(intVar, v)`, would stop compiling). No leg moves. NOT decided:
refusing only when the callee WRITES the parameter (needs a callee write summary). Measured: `void bump(alias i64 x) { x = x + 1; }`
with `int n = 1; i64 w = 1; bump(n); bump(w);` leaves n = 1, w = 2; `d.add(k, 5)` with `int k` on `dictionary<i64, int>` rc 0.

C4 RELOPS2 `5 - a` vs `a - 5`. RULED 2026-12-16 (Fable, delegated by the maintainer; PRECEDENT B11 2026-12-05 (maintainer)
"operator arguments use converting constructors like any call, equal-rank candidates are ambiguous"; veto open): a free operator
is SYMMETRIC - a scalar LEFT operand reaches it through a non-explicit converting constructor exactly as a right operand does -
and when the built-in (through `operator int`) and the declared operator (through the converting constructor) each need one user
conversion, BOTH orders are ambiguous, as in clang. Rejected: master's split (declared operator on the right, built-in on the
left). Test consequence: with CFlat `int operator-(h8.RJ, h8.RJ) { return 200; }`, `5 - j` becomes 200 (today rc 1 "no operator
'-' for type 'h8.RJ'", clang 200; `j - 5` is 200 already); with `operator-(h8.RI, h8.RI) { return 100; }`, `a - 5` (today 100) and
`5 - a` (today 2) both become err_ legs (clang: "use of overloaded operator '-' is ambiguous" for both); `a - a` stays 100. Turns a
compiling program into an error (the RI shape only).

C5 native (class, double) operator with an int right operand. RULED 2026-12-16 (Fable, delegated by the maintainer; PRECEDENT
q08 680d9e8a + the 2026-12-05 standing rule "a native operator follows CFlat's ranking, clang is not the oracle"; veto open): BY
DESIGN, record only - int -> double is not a conversion at a native call, so the operator is not viable for an int operand; the
expression takes the next viable candidate or is refused. The "accepts an int rhs" cell does not reproduce. No leg moves (legs
300660 / 300661 already pin it). Measured: CFlat `int operator-(h8.RD, double) { return 11; }` gives `d - 5` = -2 (built-in
through `operator int`), `d - 5.0` = 11; for h8.RE (no `operator int`) `e - 5` rc 1 "no overload of 'operator-' matches"; clang:
`d - 5` ambiguous, `e - 5` 12. Native `int f(double)` called as `f(5)` is refused the same way.

C6 native + imported C++ functions of one name. RULED 2026-12-16 (Fable, delegated by the maintainer; PRECEDENT 2026-09-30 late
batch (maintainer) "C++ call arguments keep CFlat's strict conversions"; veto open): they ARE one overload set (master already
resolves across both), every candidate is judged by CFlat's call conversions, so `hm(5)` over native `hm(double)` + C++ `hm(long)`
picks `hm(long)`; clang's ambiguity is not adopted because int -> double is not a CFlat call conversion. No leg moves. Measured:
`hm(5.0)` 1, `hm((long)5)` 2, `hm(5)` 2 (clang: 1, 2, ambiguous).
Found by this spike, same family: a native function and an imported C++ function with the SAME signature (`int hq(long)` in both)
resolve silently to the C++ one (prints 2). RULED 2026-12-16 (Fable, delegated by the maintainer; PRECEDENT B1 2026-12-05
(maintainer) "CFlat owns its name" + 2026-09-30 "a user program may define a C library name and it must win"; veto open): the
NATIVE definition wins in CFlat code; C++ code keeps calling its own. Rejected: a redefinition error (header-only libraries define
common names). Test consequence: the `hq((long)5)` probe prints 1. Changes a runtime result.

## Rulings 2026-12-24 (C4 and C6: holds lifted)

C4. RULED 2026-12-24 (Fable, delegated by the maintainer; PRECEDENT B11 2026-12-05 (maintainer), clang's verdict; veto open): CONFIRMED as ruled
2026-12-16 - both orders are ambiguous for the RI shape. Refuses a running program: only a class that has BOTH a converting
constructor and `operator int`, used with a CFlat free operator on it and a scalar operand (`a - 5` 100 and `5 - a` -2 on master
3d918ddb8: one expression, two meanings by operand order). Worth it: the silent split is the worse result, and the fix is one cast
at the call. Test consequence as written under C4: two err_ legs, `5 - j` for RJ becomes 200, `a - a` stays 100. Ready to build.

C6, same signature in CFlat and in an imported C++ header. RULED 2026-12-24 (Fable, delegated by the maintainer; PRECEDENT B1 2026-12-05 (maintainer) "CFlat owns its name" + 2026-09-30 libc-name override; veto open):
CONFIRMED as ruled 2026-12-16 - the native definition wins in CFlat code, C++ code keeps calling its own; no redefinition error.
Changes a running program: `hq((long)5)` prints 1, was 2 (the user's own function was silently ignored). Worth it: a definition
the user wrote in the calling file must not lose to a header. Test consequence: one value leg in test_cpp_interop.cb. Ready to build.

## Box 23 RULCXX (ec14b6688, 2026-12-24)
C6 CLOSED: the CFlat definition wins in CFlat code (calls, operators, function pointers, namespaces, extern "C" names, defined before or
after the call); C++ code keeps its own; a prototype without a body does not shadow.
C4 still OPEN: a first version was taken out again because it refused programs that master and clang run. The next try must keep:
```cflat
// Num { int v; Num(int); operator int() const; bool operator==(int) const; } from a C++ header
bool operator==(Num a, Num b) { return a.v == b.v; }
extern int main() { Num n = Num(3); if (n == 3) { printf("eq\n"); } return 0; }   // eq: the C++ member is the better match
```
Also: a CFlat overload exact for an enum operand (`a - E.X`), and `5 == a` when the class converts only from `const char*`, `void*` or
another enum: ask whether the constructor takes this scalar type, and rank the C++ members and friends before calling it ambiguous.
