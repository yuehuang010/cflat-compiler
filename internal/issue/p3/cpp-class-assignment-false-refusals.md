# Same-class C++ assignments clang accepts that cflat still refuses

**Summary.** Found while fixing CPPOPEQ (fix box 16, 2026-11-19). ASGACC (same box) fixed the by-value
call-result source (`a = ra.mkPub();` 109 - a register-returned class, any spelling: namespace / static /
member function, CFlat generic, field / `*p` / element destination, chained) and the prvalue destination
of a class with a user-declared copy / move operator= (`(ra.mkPub() = b).v` 107, counts match clang).
Status 2026-12-06: item 4 CLOSED by ruling (keep cflat's text, no change); item 5 CLOSED (Box 19 REFASGN 8101973c9); item 6 CLOSED
(Box 19 PRVASGN 8c40a467a). Only item 7 (evaluation order) is open. Earlier text: items 4, 5 and 6 each needed a maintainer ruling; 7 is an evaluation-order gap. Item 2 (`[cpp]`
struct assignment, member-wise, `h = g` needs move) and SLICEPICK k_assign_mv landed in 57a203b37 (CPPASSIGN).

**Fixture** (`opeq.hpp`, used by every repro below):

```cpp
namespace ra {
struct Pub { int v = 1; Pub() {} Pub(const Pub&) = default;
  Pub& operator=(const Pub& o) { v = o.v + 100; return *this; } };
struct Prot { int v = 1; Prot() {} Prot(const Prot&) = default;
  protected: Prot& operator=(const Prot& o) { v = o.v + 100; return *this; } };
struct MoveOnly { int v = 1; MoveOnly() {} MoveOnly(MoveOnly&& o) : v(o.v) {}
  MoveOnly& operator=(MoveOnly&& o) { v = o.v + 50; return *this; }
  private: MoveOnly& operator=(const MoveOnly&); };
inline Pub mkPub() { Pub t; t.v = 9; return t; }
}
```

**4. CLOSED by ruling 2026-12-05 (no change). Wording only:** an lvalue source of a class whose only usable assignment is the move
(`ra::MoveOnly`: private copy; `cppas::MoveOnly`: deleted copy) is refused (correct) with cflat's
`cannot copy-assign C++ class '...': it has no copy assignment operator cflat can call, ...` for EVERY
lvalue spelling - `a = b`, `a = (b)`, `a = *p`, `a = h.m`, `a = k > 0 ? b : c` - where clang says
`'operator=' is a private member of 'ra::MoveOnly'` (or its deleted text). Classifying an all-variable
`?:` join as an lvalue at RefuseUnassignableCxxSource (tried in ASGACC) flips
Test/errors/err_cpp_move_only_lvalue_assign.cb:33 (`t = c > 0 ? a : b;`, pinned to cflat's text) and
would split the join from the plain `t = a` leg (line 24, same pin). Taking clang's text means
rewriting those legs for every lvalue spelling together.

**5. CLOSED (Box 19 REFASGN 8101973c9). Kept accepted until the 2026-12-05 ruling below is built (wrongly accepted vs clang):** a class whose assignment clang
implicitly deletes because of a reference member (`struct BraceRefInner { int& r; int v; double d; };`
in Test/library/cpp_interop_ref_member.h) still assigns in cflat, rebinding `r`; clang says `object of
type 'cppref::BraceRefInner' cannot be assigned because its copy assignment operator is implicitly
deleted`. CPPOPEQ exempts that deletion cause (CClangExtract.cpp ResolveSameClassAssignment) because the
REFESC legs in Test/errors/err_cpp_ref_return_escape.cb (`result.inner = replacement;`, `if (c) result =
stable;`, loop overwrites, r4 forms) assign such aggregates to test reference-escape tracking. Refusing
like clang means rewriting those legs; a class with a user-declared copy constructor and a reference member
was already refused before CPPOPEQ.

**6. CLOSED (Box 19 PRVASGN 8c40a467a). Prvalue destinations kept on the old path (pinned):** clang accepts `(ra::mkTriv() = b).v`
(`struct Triv { int v = 1; }`, implicit copy assignment) and `box[0] = box[0]` on `cpppa::ImplicitBox`;
cflat refuses both with `Left side of assignment is not an addressable lvalue.`, pinned by
Test/errors/err_cpp_proxy_assign_refused.cb (first leg). A class with no user-declared copy / move operator= (`cpppa::ProxyInt`, only `operator=(int)`) also keeps
the old prvalue path through that same gate: `proxyInts[0] = proxyInts[1] = 3;` writes 3 to both slots
(Test/test_cpp_interop.cb, leg 3531), while clang copy-assigns the proxy temporary from the inner result
(slot 0 stays 0, clang twin returns 3). A ref-qualified operator= on a prvalue is refused with cflat's
text for both qualifiers: `&` (clang: `no viable overloaded '='`) and `&&` (`(mkRQ2() = b).v`, clang
accepts, 104).

**7. Evaluation order (pre-existing):** `=` evaluates its left operand before its right (C++17: right
first). `rv.refI(1) = rv.sideI(2)` gives 12 on master and ASGACC, clang 21; the new prvalue-destination
path inherits it (`(mkO(1) = mkO(2))` ASGACC 12, clang 21).

**Fix direction.** 4, 5 and 6 are ruled below (2026-12-05); the ASGACC prvalue
reroute (MainListener_Assignment.cpp, `mk() = b` -> ordinary class path) is where 6 would widen.

## Rulings (proposed 2026-11-23 by the main session, RULED 2026-12-05)

RULED 2026-12-05 (maintainer, accepted the rule-issues pick; DEFAULT - no parent meaning is at stake, only wording; proposed
2026-11-23), item 4: keep cflat's own text for every lvalue spelling; no leg changes. Rejected: relaying clang's private /
deleted wording with the `clang: ` prefix (would rewrite err_cpp_move_only_lvalue_assign.cb:24 and :33 together).

RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PARENT MEANING, clang's verdict; proposed 2026-11-23), item 5:
REFUSE assignment of a class whose copy assignment clang implicitly deletes for a reference member (cflat rebinds `r` today,
which C++ cannot express). Rejected: keeping the rebind. Test consequence: the REFESC legs in
Test/errors/err_cpp_ref_return_escape.cb that assign such aggregates (`result.inner = replacement;`, `if (c) result = stable;`,
the loop overwrites, the r4 forms) are rewritten to construct a fresh object, and one err_ leg pins the refusal. Turns a compiling
program into an error. NOT decided: a class with a user-declared copy assignment and a reference member (already clang's answer).

RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PARENT MEANING, clang's verdict; proposed 2026-11-23), item 6:
accept assignment to a class prvalue where clang does (`(ra::mkTriv() = b).v`, `box[0] = box[0]`, `&&`-qualified operator=), and
copy-assign the proxy temporary in `proxyInts[0] = proxyInts[1] = 3` (slot 0 stays 0, the statement's value is 3). Rejected:
keeping the old prvalue path. Test consequence: the first leg of Test/errors/err_cpp_proxy_assign_refused.cb becomes a value leg,
Test/test_cpp_interop.cb leg 3531 takes clang's value (slot 0 stays 0 - a runtime result change), `(mkRQ2() = b).v` is 104; an
`&`-qualified operator= on a prvalue stays refused. NOT decided: item 7 (evaluation order of `=`), which stays open.
