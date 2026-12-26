# Lambda captures: borrow while it stays, move when it leaves (design, 2026-12-16)

Status: PHASES 0-3 LANDED (box 22 LAMSELF, LAMMOVE, LAMMOVE3; phase 3 by assumption), PHASE 4 LANDED b3a0be17f (box 23 LAMMOVE4), 5 RULED 2026-12-24 (holds lifted, see "Rulings 2026-12-24" at the end). Fable design 2026-12-16, main-session reviewed. The section 7 questions were put to the
maintainer the same day; answer: "I don't have time to answer questions. Carry on what can do." Nothing here is a maintainer ruling
except the fixed direction below. Working assumptions (main session, veto open), chosen so that no program that compiles today
changes its result: (1) a plain-data struct MOVES into a leaving closure; (2) closure `.copy()` unchanged until phase 5; then a compile
error unless every capture is provably copyable; (3) a null `Lambda<>` call at run time prints a message and aborts; (4) the name is in
scope in its own lambda initializer (C++ meaning). Held until 2026-12-24, now ruled: phase 4 (string captures stop being copied: it
changes running programs with no diagnostic) and phase 5 (`g = f` moves: it turns compiling programs into errors).
Open issues beside the plan: p2/closure-in-returned-tuple-shares-environment, p2/bonded-closure-escapes-through-conditional-return. Related: lambda-return-type-inference.md.

Fixed direction (maintainer): "CFlat unlike C++ will prefer to move and make copy (non trivial) explicit."
Master f68c2f7cd, Release exe. Probes + run.sh: scratch/box22/lam_fable/ (p*.cb, q*.cb). [M] = measured here, [I] = inferred.

## 1. Today [M unless marked]

| Captured variable | What happens now | Probe |
|---|---|---|
| int / float / bool / char* / raw `T*` | copied; closure owns the copy, writes persist; outer unchanged | capint, p14 |
| `string` | deep-copied implicitly; outer reassign invisible (48 vs 1); outer may be moved away after | p01, p02 |
| POD struct, class with dtor, list / dictionary | by reference; closure is bonded: return / global / wider field / consuming param refused | p11, p11b, capcls, p06, p07 |
| ... same, stored in a same-scope local holder or list | accepted (bond follows the holder); wider-scope holder refused | p04, p05, p04b, p05b |
| `unique T*` | the SLOT is borrowed; outer reassigned -> closure sees the new object; outer moved away -> exit 139 | p09, p09b |
| `unique<T>` (library) | by reference, dtor once | p21 |
| another `Lambda<>` | env deep-cloned (implicit copy); refused if the inner one is bonded | p12, p12b |
| interface value `IS s = q` | fat pointer copied, NOT bonded: returned closure runs after `~Sq` (silent use-after-destroy) | p13b |
| `unique IS` | bonded, return refused | p13c |
| raw pointer parameter, `alias T*`, `this` | pointer copied, closure may be returned (lifetime is the user's) | p14, p26, p15 |
| by-value struct parameter | by reference, return refused (bonded) | q09 |
| owner raw local `T* p = new T` / `move T*` parameter | pointer copied, closure may be returned, pointee freed at scope exit: "~5 2", silent use-after-free | p31, q10 |
| `g = f`, `g = f.copy()` | both deep-clone the env (string capture: g 51, f 50), 0 leaks under `leaks --atExit` | p03, p27, q01 |
| `g = move f`; then `f()` | compile error "use of moved variable 'f' (it is null after the move)" | p08 |
| pass `f` to a `Lambda<>` parameter | borrowed, state shared (3 then 3) | q08 |
| `Lambda<..> f;` (no initializer) | NOT null: garbage. Warning text "struct and class is not initialized on the stack", crash at exit | p33 |
| `Lambda<..> f = default; f()` / null `function<>` call | exit 139 / 139 (the brief's 138 is the garbage form above) | q03, q05 |
| `fib = (n) => .. fib(n-1) ..` | captures a clone of the still-null fib: exit 139; `static` local same; file-scope global works (55) | q04, p19c, p19b |
| `f = (x) => f(x) + 1` over a non-null f | wraps the OLD f (prints 2) | q02 |
| mutual recursion of two locals / through a holder field | exit 139 / "bonded value cannot be stored in a struct field" | p18, p19 |
| thread | `Thread.start` takes `function<int(void*)>` only; a capturing closure cannot reach a thread | core/thread.cb:200 |
| capture list `[move t]` | parse error | capmove |

Two documents disagree with the code: doc/LANGUAGE.md "Value capture" (string copied implicitly) and the 2026-09-30 ruling
("non-trivial types are never implicitly copied into a closure"). The code follows the doc. The model below follows the ruling.

## 2. Recommended model

1. **Plain values are copied.** Numbers, bool, char, enums, raw pointers, `function<>`, borrowed interface values, `this`. The copy is
   the closure's own (2026-09-30 ruling). A pointer carries no ownership; its lifetime stays the user's (function-boundary rule).
2. **Everything else is never copied: a closure that stays borrows it, a closure that leaves takes it.** Struct, class, `string`,
   containers, `unique`, owner raw locals, other closures. Stays = sees and makes changes in place, exactly today's reference capture.
   Leaves = the value is moved into the closure when the lambda is created; the outer name is moved-from and any later use is the
   ordinary "use of moved variable". The closure destroys it once, when the closure dies.
3. **The compiler decides stay or leave; there is no spelling.** A closure leaves when the literal, or the local it is bound to, is
   returned, stored to a global / static / pointer-reached field / wider-scope variable, written under `move`, or passed to a `move` or
   consuming parameter - precisely the places that report "bonded value ..." today. Called, passed to a borrowing parameter, or kept
   in a same-scope holder = stays. What the function does not own (borrowed parameter, `alias`, `bond`, foreach element, static
   local) cannot be taken: a leaving closure that names it is refused with the copy hint; `bond` parameters keep today's rule.
4. **A copy is something you write, before the lambda:** `T c = t.copy();` then capture `c`. Same for a closure: `g = f` moves,
   `g = f.copy()` copies.
5. **Inside a lambda, the name it is being assigned to is the closure itself.** Not a capture; recursion works and survives a move.

| Kind | Closure stays | Closure leaves | Outer afterwards |
|---|---|---|---|
| primitive, enum, raw pointer, `function<>`, `this` | copy | copy | usable, independent |
| borrowed interface value (`IS s = q`) | copy of the fat pointer | copy | usable; lifetime untracked, like `T*` |
| POD struct | borrow | move (see question 1) | stays: usable, shared. leaves: moved-from |
| struct / class with destructor, C++ class value | borrow | move (C++: its move constructor [I]) | same |
| `string` | borrow (CHANGE: copy today) | move (CHANGE: copy today) | same |
| list / dictionary / queue / stringbuilder | borrow | move | same |
| `unique T*`, `unique<T>`, `unique IS` | borrow the slot | move, outer slot nulled | leaves: moved-from |
| owner raw local (`T* p = new T`), `move T*` parameter | copy of the pointer | move (closes the p31 / q10 use-after-free) | leaves: moved-from |
| another `Lambda<>` | borrow (CHANGE: clone today) | move (CHANGE: clone today) | same |
| by-value struct parameter, `alias`, foreach element | borrow | refuse, hint `.copy()`; `bond` parameter as today | usable |
| static local | borrow, never bonded (today) | borrow (program lifetime) | usable |
| the variable being assigned (rule 5) | self | self | n/a |

The move happens at CREATION, also for a named closure that leaves later (Rust and C++ both do; one env layout, no runtime promote).

## 3. Rejected models

**B. Always move (Rust `move ||`).** Sinks the documented program in doc/LANGUAGE.md "Reference capture":
`Counter c; Lambda<void()> inc = () => { c.value = c.value + 1; }; inc(); printf("%d", c.value);` -> "use of moved variable 'c'".
Cost, heuristic upper bound (lam_fable/count.py: struct or container captured, outer name used after the lambda): Test 153, example 148,
cflat/core 2. E.g. Test/test_function_ptr.cb:911 (Counter), :997 (RefCapCounted), Test/test_collection_leaks.cb (22 sites),
example/ui/07-testing/todo_app.cb:106 (interface values inflate the example count), cflat/core/sci/optimize.cb:630. It also reverses
"borrow by default". The recommended model breaks none of these: it only gives meaning to programs that are errors today.

**C. A capture list or keyword (`[move t]() => ..`, `move () => ..`).** Sinks on `return () => { return t.id; };`: the only legal
capture there is a move, the compiler knows it, and the user must still annotate (philosophy: inference over annotation; the `drop`
statement precedent). `[` at expression start also collides with the attribute spelling (`[unique]`, `[cpp]`). Cost: 0 broken sites,
new grammar in both passes, and every escaping lambda in the tree stays an error until annotated.

(Also weighed: move at the LEAVE point instead of at creation. Friendlier by a few lines of user code, but needs a runtime
"promote", a second env layout and maybe-moved state on every captured local. Not worth it; no parent does it.)

## 4. Prior art

| Decision | C | C++ | C# | Rust |
|---|---|---|---|---|
| scalar capture | n/a (no closures) | `[=]` copy, `mutable` to write | shared variable (hoisted) | copy (Copy types) |
| owning value, closure stays | n/a | `[&]` borrow, unchecked | shared, GC | borrow, checked |
| owning value, closure leaves | n/a | `[t = std::move(t)]`, at creation, spelled | shared, GC | `move ||`, at creation, spelled |
| copy into a closure | n/a | `[=]` implicit | none (reference) | explicit `let c = t.clone();` before |
| copy of a closure | fn pointer copy | closure type copyable iff captures are; `std::function` copies | reference copy | Clone iff captures are; `Box<dyn Fn>` never |
| self recursion | named function | `[&fib]` on a `std::function`, or C++23 `this auto self` | declare, then assign: works | not possible; use `fn` |
| null callable call | crash (UB) | `std::function` throws bad_function_call; raw pointer UB | NullReferenceException | cannot be null (`Option`) |

## 5. Worked answers

**Q3 - explicit copy.** No new syntax; `.copy()` exists on string, containers and every struct [M q06, p32].
```c
Lambda<int()> mk(list<int> xs) { list<int> c = xs.copy(); return () => { return c.count(); }; }   // c moved into the closure
```
Today: "returning bonded value whose source 'c' is not a 'bond' parameter" [M p17]. After: prints 1. Without the copy line, after:
`cannot move borrowed parameter 'xs' into a closure that leaves this scope; copy it first: 'list<int> c = xs.copy();'`
Known price: three handlers sharing one `string key` (cflat/core/ui_native/winui.cb:2306-2317) need two written copies. Rust is the same.

**Q4 - `g = f`.** A closure is an owning value; `=` already "moves a non-copyable owner" (assignment-transparency ruling).
```c
string s = "abcd"; Lambda<int()> f = () => { s = s + "!"; return s.length(); };
Lambda<int()> g = f;  printf("%d %d\n", g(), f());
```
Today: two independent clones, no diagnostic (p03: g 51, f 50). After: `use of moved variable 'f' (it is null after the move)` (existing text, p08).
Write `g = f.copy()` to keep both. A closure the compiler can see owns nothing non-trivial (scalar captures, borrows, a plain function)
still copies - that is a trivial copy; the proof exists already (FNWRAP capture-triviality, p3/cpp-capturing-closure-to-std-function).
A source that is not a named local (`p->fn`, `arr[i]`, a parameter) needs the written `move` or `.copy()`, as FNWRAP already demands.

**Q5 - recursion.** Rule 5. By value is null, by move is impossible, borrowing the slot dies when the closure moves; self does not.
```c
Lambda<int(int)> fib = (int n) => { if (n < 2) return n; return fib(n - 1) + fib(n - 2); };
printf("%d\n", fib(10));                    // today: "Undefined variable fib". After: 55
struct H { Lambda<int(int)> fn = default; };  H h = default;  h.fn = move fib;  h.fn(10);   // after: 55, no bond, no cycle
```
The body's `fib` is `{own code, own env}` with the env marked borrowed (the untagged-env path in core/function.cb), so nothing is
captured, the closure may be returned, moved or stored, and later rebinding `fib` does not change what the body calls.
Costs: `f = (int x) => f(x) + 1` over a live f wraps the old f today (2, q02) and would recurse; 0 such sites in Test / example / core
[M selfref.py]. Wrap is written `Lambda<int(int)> old = move f; f = (int x) => old(x) + 1;`.
Mutual recursion of two locals: under rule 2 each borrows the other's slot, so the local form works (today exit 139). If either
leaves: `closure 'ev' leaves this scope but calls local closure 'od'; two closures cannot own each other - use functions or keep both
local`. C++ dangles here, Rust refuses, C# relies on the GC.
`Lambda<..> f;` with no initializer becomes null, not garbage (compiler-safety: its destructor frees a garbage env today, p33).

**Q6 - null calls.**
```c
Lambda<int()> f = default;  printf("%d\n", f());     // today: exit 139, no text
```
After, where provable (never assigned, assigned nullptr, moved-from on every path): compile error `call through 'f', which is null
here`. Otherwise at run time, for `Lambda<>` only: `call through a null Lambda<int()>` then abort (one compare on the fat call).
`function<>` is a bare C function pointer and stays a C crash, plus the same compile-time check. See question 3.

## 6. Staging (each phase lands alone)

| Phase | What | Compiler sites (names grepped) | Test legs |
|---|---|---|---|
| 0 SELF - fixes the p2 crash, needs nothing else | rule 5; decl-init name in scope; no-initializer closure local is null; interim refusal `'od' is captured before it is assigned` for a null sibling | `CollectLambdaCaptures`, `ParseLambdaExpression`, `LambdaLocallyBindsName` (MainListener_PostfixExpression.cpp:21053, :21243); warning site MainListener_Declarations.cpp:18510; `__closure_env_clone` borrowed path (core/function.cb) | add legs to Test/test_function_ptr.cb (55; returned, moved, field); none flip |
| 1 NULL | compile-time null call; runtime text for `Lambda<>` | `CreateIndirectCall` (LLVMBackend_ControlFlowAndFunctions.cpp:675), the nulldf fixpoint | new err_ legs; none flip |
| 2 LEAVE-LITERAL (unique<T> captures stay refused until phase 5) | literal written directly at return / global / static / pointer field / `move` or consuming argument moves owned captures | `CaptureInfo::ByReference` -> a three-way kind (MainListener.h:8652; decision at PostfixExpression.cpp:21174; loops at :21547, :21604, :21791, :22091); env cleanup fn widened from string to any destructor; `RejectLambdaReferenceCaptureEscape` (Declarations.cpp:7572), `AllowBondedClosureFieldStore`, `IsBondedClosureContainer` (Assignment.cpp:171, :277) | of the 65 "bonded" expect_error legs (err_bond_lambda_escape.cb, err_bond_to_move.cb, err_bond_source_reassign.cb, err_cpp_closure_fnwrap_refusals.cb) the literal-at-site ones with an owned local source flip to clean or to "use of moved variable"; borrowed-source legs keep refusing with the new hint |
| 3 LEAVE-NAMED | a named closure that leaves later: pre-scan the function for `return f`, `move f`, non-local store of `f`; a leave the scan cannot see (consuming parameter) keeps today's error and says "write 'move f'" | same sites + a per-function pre-scan | rest of the 65 legs; p31 / q10 shape gets a leg |
| 4 STRING + CLOSURE captures join rule 2 | drop the two by-value exceptions at :21174 | as phase 2 | flips Test/test_function_ptr.cb:685-688 ("string capture stable"), :786-825 ("source intact"), :828-834 ("mutated capture outer len"), :858, :1182 area; upper bounds (count.py): string written after capture 14 Test / 4 example / 1 core (silent change when the closure stays), string used after capture 35 / 12 / 14 (error when it leaves) |
| 5 CLOSURE COPY | `g = f` moves unless provably trivial; `.copy()` rule of question 2 | `CloneClosureFromNamedSource` (Declarations.cpp:22009), `CloneTernaryClosureValue` (Conditional.cpp:3878) | Test/test_function_ptr.cb:645 stays (int capture); <= 99 heuristic assignment sites, most are plain functions or scalar captures [I] |
| 6 DOC | doc/LANGUAGE.md ~925-990 rewritten to the five rules | - | - |

Phases 2-5 change no TypeAndValue / StructData field if the capture kind stays on `CaptureInfo` [I], so no --init serializer work.
Phase 4 is the only one that silently changes a running program (a staying closure now sees outer string writes); land it alone.

### Phase 3 as landed (box 22 LAMMOVE3)

A literal bound to a named local f moves its captures when f reaches a leave after that binding and before any rebinding
(per-binding scan, declaration-keyed). Kept refused: any reference to a captured variable between the binding and the leave;
leaves in a loop or a nested lambda; fixed-array captures; `take(move f)`. Another closure k capturing the same variable is
dead after the move: a later reachable use of k (copy, call, store, capture) is refused "use of moved variable 's' through
another closure"; a plain rebind of k ends it; only `return` exits the function for reachability. Accepted false refusal
(conservative, main-session assumption, veto open): a `return` reached only inside a loop body after the move does not count
as an exit, so `if (b) { g = () => s.id; for (..) { switch (c) { default: return; } } } k();` is refused (master runs it).

## 7. Questions for the maintainer

1. **A plain-data struct in a closure that leaves: move or copy?**
   `P p; p.x = 7; return () => { return p.x; };` then `p.x` used again in the function. Today: refused (bonded) [M p11b].
   C++ `[=]` copies; C# shares; Rust copies if the type is Copy, else moves.
   - Move (pick): one rule for every struct; `p` is moved-from, so a staying closure and a leaving one can never silently disagree
     about whether `inc()` changed `p`. Cost: a later read of `p` is an error the direction does not strictly require.
   - Copy: allowed by the direction (the copy is trivial), outer stays usable. Cost: the same lambda shares `p` when it stays and
     snapshots it when it leaves, with no diagnostic.
2. **Copying a closure that owns something that cannot be copied.**
   `unique T* t = new T(1); Lambda<int()> f = () => { return t->id; }; keep(move f);` and inside keep: `g = f.copy();`
   Today: cannot arise (the capture is refused). C++: such a lambda is not copyable and cannot enter `std::function`; C#: n/a;
   Rust: `Box<dyn Fn>` is never Clone.
   - `.copy()` only where the compiler sees every owned capture is copyable, else compile error `cannot copy closure 'f': it may own
     a move-only capture` (pick; mirrors the FNWRAP proof). Cost: `.copy()` on a closure parameter or field is always refused.
   - `.copy()` everywhere, abort with a message at run time on a move-only capture. Cost: a runtime failure for a type error.
   - Remove `.copy()` on closures. Cost: breaks q01-style code; factories must be called twice.
3. **Calling a null `Lambda<>` at run time.** `Lambda<int()> f = default; f();` Today: exit 139, no text [M q03].
   C: crash. C++: `std::function` throws; raw pointer crashes. C#: NullReferenceException. Rust: cannot happen.
   Not in question: the compile-time error where the null is provable, and `function<>` staying a bare C pointer.
   - Message + abort for `Lambda<>` (pick; it is the `std::function` analogue). Cost: one compare per closure call.
   - Leave the crash, as for any null pointer. Cost: no text; exit code only.
4. **The name inside its own initializer.** `Lambda<int(int)> fib = (int n) => { .. fib(n - 1) .. };` Today: "Undefined variable
   fib" [M selfinit]. C++: in scope. C#: error, must declare then assign. Rust: error.
   - In scope for a lambda initializer only (pick; shortest program, rule 5 makes it safe). Cost: one scoping special case.
   - Keep the error; recursion needs `Lambda<..> fib = default; fib = ...;`. Cost: two statements, C# habit.

Answered by precedent or the direction, so not asked: string is no longer copied (direction + 2026-09-30); `g = f` moves
(assignment transparency); move at creation (C++ and Rust); no capture list (inference over annotation); borrowed sources cannot be
taken (2026-09-03 slot-move rule); raw pointer and `this` captures stay untracked (function-boundary rule).

Not filed anywhere (read-only run), worth an issue each: p31 / q10 use-after-free through an escaping closure; p13b closure outliving
a borrowed interface value's object; p33 garbage in an uninitialized `Lambda<>` local.

### Leave completion as landed (box 23 LAMLEAVE cd39efda3, 2026-12-25)

A closure LITERAL moves its captures wherever a borrow would be refused: a field or a store through a pointer, an element,
`list.add` / `d[k] =`, a consuming argument, a wider scope, also in a loop when the source is declared in the loop. Kept refused:
a destination whose root local is itself captured, a source another staying closure still borrows, `outerloop` (source declared
outside the loop). `return s` after `p.h = () => s.v` reports the moved variable. Overwriting an element of a list / dictionary
LOCAL whose address never escapes releases the old closure; through a pointer, parameter or heap object it still leaks.
Open, by weight:
- A callback that replaces itself (`gb.h = ...`, `this.h = ...`) and then reads a capture is a use after free: globals and own
  fields release the old environment at the store. Older than this change for captures of an int; a literal over an owned local
  now reaches it too. Cure: a busy mark in the environment header, set around each closure call and freed by the last leaving
  call; that would also allow releasing through pointers.
- A capture of a move-only type (owns a pointer or `unique` and has no `copy()`) stays refused at every leave until phase 5,
  because a closure can still be copied; at a field store the message is still "bonded value cannot be stored ...".
- Refused although fine: a closure over `s` as an earlier call argument (`count(d, (int x) => x > s.v); p.h = () => s.v;`), or
  `&s` passed to a call before. `T c = s.copy();` and capturing `c` works; the message does not say so.
- `f.bs.get(0).h = () => f.n` (accessor instead of `[]`) moves `f` into its own element: leaks with no message.
- `b.h = nullptr` leaks the environment (`= default` releases it).

## Rulings 2026-12-24 (phases 4 and 5: holds lifted)

Phase 4. RULED 2026-12-24 (Fable, delegated by the maintainer; PRECEDENT 2026-09-30 (maintainer) "non-trivial types are never implicitly copied into a closure" + the fixed direction above; veto open):
BUILD IT - a `string` and a captured `Lambda<>` join rule 2: borrowed by a closure that stays, moved into one that leaves, never
copied; a snapshot is written `string c = s.copy();` before the lambda. Changes a running program with no diagnostic: a staying
closure sees later writes to the outer string (scratch probe q4: `f=1` becomes `f=2`); a leaving closure makes a later use of the
string "use of moved variable". Worth it: it is the maintainer's rule, the code is the exception, and struct / list captures
already behave this way. Test consequence: the phase 4 row of section 6 (test_function_ptr.cb 685-688, 786-825, 828-834, 858,
1182 area). Lands alone; the fix run lists every Test / example / core site where a captured string is written after the capture
(upper bound 14 / 4 / 1) and reviews each by hand.

Phase 5. RULED 2026-12-24 (Fable, delegated by the maintainer; PRECEDENT fixed direction (maintainer) "prefer to move and make copy (non trivial) explicit" + assignment transparency; veto open):
BUILD IT - `g = f` MOVES a closure that owns a non-trivial capture; `g = f.copy()` copies, and only where every owned capture is
provably copyable (else a compile error). A closure that owns nothing non-trivial (scalar captures, borrows, a plain function)
still copies, so after phase 4 every STAYING closure still copies. Refuses a running program: a use of `f` after `g = f` when `f`
owns a moved capture - existing text "use of moved variable 'f'". Probe q4 is unchanged (`g=2,3 h=2`, int capture). Test
consequence: test_function_ptr.cb:645 stays; <= 99 assignment sites to check. After phase 4. The working assumptions 1-4 in the
status paragraph (plain struct moves, null `Lambda<>` call aborts with a message, name in scope in its own initializer) stand.
