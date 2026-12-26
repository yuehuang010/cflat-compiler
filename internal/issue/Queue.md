# Fix queue: ship gate (p1 + p2) first, then the p3/p4 backlog

Rebuilt 2026-10-22 around the ship gate (bucket ruling 2026-10-21: zero p1, every p2 fixed or refused with a located
error). Earlier builds (2026-09-27 C++ interop queue, 2026-09-28 regroup) survive as the Backlog section below.
Refreshed 2026-11-02 after box 9: rows of closed issues dropped, every open issue file listed (native issues in their
own sections). Workflow is `internal/skill/fix-orchestrator/SKILL.md` (main session) and `internal/skill/fix-issue/SKILL.md` (agents; full mode by default, batch mode only where marked).
Refreshed 2026-11-23 after box 16 (closed 02:26, buildci green): state table, batched runs, rule-issues sweep.
Sorted 2026-12-24 (maintainer: p4 = tracked, WON'T FIX; p2 / p3 keep only what is important for a developer): 26 files moved
from p3 to p4, each with its reason on top; rows that name a p4/ file are records, never work to launch.
The main session owns this file: agents never edit it (see the worktree-agents rule). A landed row is removed (git log
carries its hash), and its issue file is deleted in the fix commit.

## Landing gate (every row)

Green on the rebased branch, run by the main session before `git merge --ff-only`:

```bash
./cmake_build.sh release && x64/Release/cflat --init-local
bash test.sh Release -j 4          # 0 failed
bash test_example.sh               # 0 failed
./test_libs.sh -j 2                # tier 1 (incl. eigen, std_full): 0 FAIL; an XPASS means a DISABLED marker comes off in the same commit
./test_libs.sh -t 3 -j 1 torch     # torch 11/0 - required for any change under cflat/*CInterop*, *Overloads*, C++ call/ctor/operator paths
```

**Maintainer 2026-10-06: both the Mac and the Windows box are in interactive use - no perf / wall-clock measurements on either; gates report pass/fail counts only; libs_perf.sh skipped.** **Maintainer 2026-10-06: tier 3 (torch) is SKIPPED until further notice** - stdlib is the focus; the gate is tiers 1-2
(plus test.sh / examples). libs_perf.sh torch legs are skipped with it.

Resource rule: agents never run the torch tier and run tiers 1-2 at `-j 2` at most (torch compiles
are ~2 GB each). Only the main session runs torch, at `-j 1`, one run at a time.

**Compile-time gate (maintainer, 2026-09-28): no fix may regress test_libs cold or warm time.** Before
each ff-merge the main session runs `scratch/libs_perf.sh <run-id>` on the rebased branch (cheaders
wiped = cold with core warm, then warm; tiers 1-3 at -j 1, plus `scratch/cmp/parity.sh 3`) on a quiet
machine and compares it with the baseline `scratch/libs_perf_master-60effbe4.log`. Baseline: tiers 1-3 31/0, cold sum 170 s (torch 5-7 s per case), warm sum 3 s, parity clang++ 3.26 / warm 0.47 / cold 5.25 s (load ~2-3). A case whose cold or
warm time rises past noise (> 1 s or > 10% on the tier totals, or parity cold/warm median up > 5%) blocks
the merge until explained or fixed; re-measure once before blaming the branch (load moves these numbers).
The new master's log becomes the next baseline. Batched landings measure once per batch. Agents never
run it (torch tier); agent briefs say "a fix that adds clang requests or re-parses on a hot path must
say so in the report".

Every C++ behaviour leg is checked against a `clang++ -std=c++20` oracle program (value AND overload
pick), per the skill. Cache-touching rows (type G) add a cold + warm torch run to the gate.

Timing note (2026-11-14): a build-stamp flip over a full local cache now costs ~1% (test.sh 545 s vs 542 s
cleared); clearing before a timed run is no longer needed.

## How to read the groups

Rows are grouped by the KIND of fix, which decides the mode and the reviewer's focus:

| Type | Kind | Mode | Reviewer focus |
|------|------|------|----------------|
| A | crash / assert / link failure | full | root cause, not the symptom; LogError for any user-reachable assert |
| B | wrong value / wrong overload pick | full | clang oracle on every sibling spelling |
| C | wrongly accepted (adds a rejection) | full | false-refusal sweep: tiers 1-3 + test_cpp_interop* |
| D | wrongly refused (acceptance gap) | batch where marked, else full | new accepts match clang pick + value |
| E | temporary lifetime / leak / dangle | full, opus-tier area | ctor/dtor counts, ASan-style probes |
| F | diagnostic text / surfacing only | batch | message text, `clang: ` prefix rule |
| G | request cache / incremental infra | full | cold + warm + rebuild equivalence |
| N | native ownership / move / borrow | full, opus-tier area | ctor/dtor counts, false-refusal sweep over Test/ |
| L | native language surface (types, generics, tuples) | full | value + diagnostic, generic and non-generic spellings |
| P | plans and large staged work | plan | one phase per branch |

A **run** is one worktree + one branch. Issues that share a function go in the same run (never two
concurrent runs on the same function). Line numbers in old rows predate the 2026-10-31 move-only splits
(LLVMBackend_CInterop.cpp -> seven TUs, MainListener_Expressions.cpp -> six TUs); grep the function name.

## Ship gate (p1 + p2)

p1 = 0. p2 = 3 open.



- p2/raw-new-local-escaped-to-outer-local-freed-at-scope-exit - narrowed by CHAINESC and HOLDESC; the global pointer target waits for the maintainer.
- p2/cold-cpp-interop-compile-peaks-23-27-gb - 9.51 GB cold since the regroup (e1c9f2121; was 20.33 GB); accepted until plan P10 lands (RULED 2026-11-18).
- p2/test-suite-over-time-budget - run G7: phase timing first; a fixture split needs the maintainer's OK.

Run the Windows gate on the master tip once per box.

## In flight

Box 23 (opened 2026-12-21 22:55, reopened 2026-12-24 09:07, runs until 2026-12-26 22:55; log scratch/resume_box23.md): Landed: OVRGIVE 1e7642d5b, DELPPABI 1e7642d5b, GLOBDYN 1e7642d5b (plan phase 1), IFACETRIP 1e7642d5b, LAMRET 1e7642d5b (plan phase 1), CLOABI 1e7642d5b, DISCMOVE 1e7642d5b, CMRET 1e7642d5b, STATFLD 1e7642d5b (static struct fields, plan phase 1), AUTOPTR 1e7642d5b (`auto` generics returning a pointer), LAMGEN 1e7642d5b (lambdas to generics, plan phases 2-3), GLOBCXX 1e7642d5b (C++ class globals, plan phase 2), STATGEN 1e7642d5b (static fields of generic structs, plan phase 2), VIRTBRACE 1e7642d5b (virtual C++ calls and derived pointer arguments in a brace list), SELFNEST 1e7642d5b (nested struct fields with a constructor are built in their slot, any declaration order), TRITEMP 1e7642d5b (a register-passed C++ class value has one owner), FLDINCR 1e7642d5b (each struct field initialized once, in order; defaults copy owning siblings; `{.a = f()}` string leak), CACHEPOIS 23e17e873 (a cached C++ class global re-resolves its type, so compile order no longer matters), REFMEM 23e17e873 (a C++ class read through a reference member crashed the compiler), TUPSTR 23e17e873 (tuple literals own their temporary strings, moved ones and closure slots), CPPCTORARG 23e17e873 (a `[cpp] struct` constructor reads its by-value C++ class argument, not a dead copy), CTORARR 23e17e873 (a brace value over an array field the constructor filled destroys the old elements once), STRARM 23e17e873 (a string returned by a closure call is freed once; a string `?:` into a `const char*` field no longer dangles), NCDBL 23e17e873, CACHEOWN 23e17e873 (cached headers, `.c` objects and the up-to-date check name the macOS SDK), DESIGBRACE 23e17e873 (designated nested braces into an imported aggregate build in one object and unwind once), SINKOWN 4be9c9dc5 (a `unique<T>` result into a `move T*` parameter, borrowed pointers out of `move` returns, closure array elements freed once), STATDYN 4be9c9dc5 (static struct fields that own memory or start at run time are shared by every instance), GLOBALIAS 4be9c9dc5 (global and static `alias T*` reads; `&&`, `||`, `??`, `?.` in struct field defaults of globals and local arrays), MOVSTR 4be9c9dc5 (`new T(x)` consumes a `move` argument like the declaration form; a string viewed in a temporary is copied where it is stored), CXXLIST3 4be9c9dc5 (`return {f()};` into a C++ class builds the constructor argument in place), IFACERECV 4be9c9dc5 (a temporary interface receiver lives to the end of the statement), GLOBOWN 4be9c9dc5 (owning globals with a run-time initializer, built in place), FLDBYTES 4be9c9dc5 (a C++ class field default is built in the field's own slot), POSARG 4be9c9dc5 (an extra input file that is not a C source is an error, not ignored), STATNEST 4be9c9dc5 (statics of nested structs are shared, static-fields plan phase 4), STATRET 4be9c9dc5 (returning a static, a global or one of their fields gives a copy), LSPSMALL 4be9c9dc5 (editor diagnostics in a small file that uses `unique<T>`), BYVALSTR 4be9c9dc5 (a CFlat struct with a C++ class field as a by-value parameter), CRASH3 4be9c9dc5 (endless generics refused, closure over a static array, variadic returning `move T*`), BORSINK 4be9c9dc5 (a proven borrow into a `move T*` parameter is refused; `take(p?.w)` transfers), COALSTR 4be9c9dc5 (`p ?? value` on a nullable class reads the object), GLOBLIST 4be9c9dc5 (struct brace lists at global scope), IFACEOWN 4be9c9dc5 (owned interface values destroyed like pointers), TERNARG 4be9c9dc5 (`?:` arms passed to a sink freed once), IFACENULL 4be9c9dc5 (null interfaces: `is` answers false, borrowed elements refuse delete), IFCONSTREC 4be9c9dc5 (class recursion on a smaller instance behind `if const`), GENARG 4be9c9dc5 (generic bodies fold `G<K - 1>`, `G<J>`, `G<sizeof(T)>`), PARAMSHADOW 4be9c9dc5 (a value named like a generic value parameter is refused, not ignored), OPSELF 3d42dc6ec (binary member operators such as `l << 3`, `*p - 1` run on the object itself, not a copy), PUSHNEW 3d42dc6ec (`v.push_back(new T(..))` on a `std::vector<T*>` stores the pointer; `?:` and `??` arms too), STRPTR 3d42dc6ec (a non-char pointer, array or view is never read as text; own operators for it win), FORPTR 3d42dc6ec (the loop variable of every for-in is checked against the element type), UVALPARAM 3d42dc6ec (generic value parameters fold and read as their declared type), TERNRECV 3d42dc6ec (operators on `(c ? a : b)` run on the chosen object), STRUCTORD 3d42dc6ec (declaration order of structs in a file no longer matters), MOVEFWD 3d42dc6ec (owned pointers moved through C++ forwarding parameters), PTRSWITCH 3d42dc6ec (a type switch needs an interface; `string + nullptr` refused), FOREACHPAIR 3d42dc6ec (C++ calls a lambda taking a class by value with the C++ ABI), CSTACK 3d42dc6ec (arm64 C structs under 8 bytes on the stack), TUPFWD 3d42dc6ec (tuples and generics from functions defined below their use), FORMOVE 3d42dc6ec (a for-in variable owns an element its `get()` hands over), UPTRCTOR 3d42dc6ec (`move p` into a C++ constructor hands the object over once), IFACEPARM 3d42dc6ec (a moved `A*` is owned by a `move IV` parameter), GENTMPL 3d42dc6ec (compiler crash on a generic struct with a `list<T>` field), LAMCOAL 3d42dc6ec (compiler crash on a discarded `z ?? (c ? p : q)`), DTORGEN 3d42dc6ec (generic instances named only in destructors, field initializers or globals; untaken `if const` arms skipped in ordinary bodies), OPOWN 3d42dc6ec (operator operands carry the ownership of call arguments: double free into `move` parameters, temporaries freed), COALOWN 3d42dc6ec (`s ?? t` copies class arms, pointer `?? 7` and discarded owners refused), CVNULL 3d42dc6ec (null into a C++ `T*&&`, non-pointers refused), THINABI 3d42dc6ec (C++ classes by value to callbacks as clang passes them). B2ADJ d6465c93a (derived pointers to C++ `T* const&` / `T*&&`, `??` between related classes), MOVCALL d6465c93a (a call that uses an object in one argument and moves it in another is refused; `(move x)` is `move x`), TMPCALL d6465c93a (methods, operators and compound assignment on struct temporaries: double frees), RULLIB d6465c93a (`append(char)` adds the letter; JSON / XML list elements and floats that do not fit are skipped), ZEROCTOR d6465c93a (`T a = 0` runs `T(0)`; a literal keeps its int identity at `new`, `+=`, defaults), CONSTFOLD d6465c93a (constants keep their declared width and sign when folded; `where sizeof` folds), CXVAR d6465c93a (CFlat callbacks taking C++ classes by value get the right registers), GENHOLD d6465c93a (a generic type may hold containers of itself; `where T : I` accepts generic classes), ZEROTRIP d6465c93a (returning a borrow of a dead owner is refused), RULCXX d6465c93a (own function wins over the imported C++ one; C4 and the [cpp] move-discard stay open), BRACEDEF d6465c93a (a field given in braces never evaluates its default), ANONUNION 8c8c6ded2 (C unions and unnamed nested structs are passed and assigned by clang's verdict), CONSTTWIN 8c8c6ded2 (`get()` / `get() const` on a native struct are two functions), HOLDESC 8c8c6ded2 (a list or tree built with chained `new` survives being returned), DEFSCOPE 8c8c6ded2 (a field default reads the struct's names, not a parameter or local of the same name; bitfield defaults apply; each brace element is a full expression), LAMLEAVE 8c8c6ded2 (a closure literal takes its captures wherever it leaves), TEMPORDER 8c8c6ded2 (CFlat temporaries of a statement die in reverse order, by-value arguments included), ASGORD 8c8c6ded2 (the right side of an assignment runs before a native destination: `l[0] = grow(&l)`, `nodes[i] = nodes[alloc()]`), FRESHELEM 8c8c6ded2 (a fresh struct stored through an element, slot or pointer moves in; `= default` builds once), CTORINIT 8c8c6ded2 + 8c8c6ded2 (member initializer lists on plain structs and classes, step 1), CTORPARAM 8c8c6ded2 (a constructor that writes its by-value parameter freed the caller's value), STRFLD 8c8c6ded2 (`y += s; a = y;` and `s = mk(); p.name = s;` freed twice; `x = d.n` copies; `o.n = d.n` leaked), STRIDX 8c8c6ded2 (`q.f = q.a[i]` freed twice; calls inside interpolation and user operators run before the destination), BRACUNIQ 8c8c6ded2 (a brace or constructor-list field stores each `?:` / `??` arm as if it stood alone; `{ f = q }` moves a unique local or parameter in), LAMMOVE4 8c8c6ded2 (a captured string or closure is borrowed while the closure stays and moved when it leaves), BRACEARG 8c8c6ded2 (`l.add({ x = 3 })`: a brace argument picks its struct from the overloads the call can reach), ASGCXX 8c8c6ded2 (ASGORD phase 1: a C++ class destination takes the right side first; `a[i++] = a[i]` reads i first), ASGMIR 8c8c6ded2 (`a[i] = i++`, `arr[i] = i = 1`: the right side runs first there too; ASGORD done), CTORIN2 8c8c6ded2 (initializer list step 2: const fields, several arguments `k(a, 2)`), UNIQRAW 90768ec46 (`return mk(1);` of an owned result as a raw pointer refused, `unique G* t = new K(1)` of an unrelated class refused, `if (mk(1))` / `&&` / `||` conditions free it; left: `if (c ? mk(1) : mk(2))`, `f.p = mk(4)`, `bool b = mk(1)` leak, a unique C++ class returned raw leaks), ALIASTERN 90768ec46 (`return c ? a : b;` from an `alias` function was garbage at -O2; left, also in the `if` form: forwarding a callee whose other arm is a global or field dangles), NCCXX 90768ec46 (`cx.C d = p?.c;` double free, `(p?.a).c` wrong address; move-only by-value reads refused; left: `(p?.pair).t = 5` on a native struct writes a copy), OWNJOIN 90768ec46 (`?:` / `??` with owned arms is one owner when returned, passed, stored or declared, also arms of different classes into `unique IA`; left: a plain `IA` parameter leaks the `new` arms, `unique IA u = mkg() ?? new G()` refused), CLOSBUSY 90768ec46 (a closure that replaces, clears or deletes its holder while it runs keeps its captures until it returns; left: releases behind function pointers, interfaces or `std::function`, abandoned fibers), DELALIAS 90768ec46 (a block deleted through a second pointer is not freed again at scope exit, where the free is certain; left: frees on some paths only, pointers kept under another name in longer-lived places, an alias handed to a `move` parameter that keeps the block leaks), SDKDLG 90768ec46 (test.sh opened the macOS developer tools install dialog), UNIQRAW2 90768ec46 (owned results tested out of `?:` / `??`, through a member call or as bool are freed; left: a receiver whose method may store `this`, a tested `new G(5)`), KEEPRAW 90768ec46 (an owning local handed to a helper that keeps the raw pointer longer than the local lives is refused; left silent: a holder reassigned or moved on in one branch, lists of owners, runtime conditions), HUNT5FIX 90768ec46 (a list or dictionary element is copied into a string field; `??` on a string and C-style array texts; left: `div` through <cstdlib>, `&d[k]` of an alias parameter). GLOBARR 90768ec46 (110: every file-scope or multi-dimensional `unique T*` array owns its slots: replaced elements are freed; whole arrays and rows never unwrap like one owner; left: a C++ class with friend unary and binary `-`, a generic struct with a member binary and a free unary operator, `alias auto r = g[1]`), HUNT6FIX 90768ec46 (111: enums and constants of an imported file as `case` labels, array sizes, defaults; a string read out of a view element is copied into a field or return; texts for a C++ class in a base clause and `std::x`), IFACERET 90768ec46 (112: a method must return its interface's type; before, a mismatch read a wrong register), UNIQIFACE 90768ec46 (113: a `unique C*` lends itself to an interface on assignment, as an argument and in braces; `move` hands it to a `unique I`), UNIQKEEP 90768ec46 (114: a `unique N* x` local whose helper keeps the pointer past its life is refused like a plain owner), LIBFIX 90768ec46 (115: `pop` / `dequeue` / `peek` on an empty container and `nextInt` with max < min stop with a message; text joins and list shifts copy in blocks; the guides name the real threading types), HUNT7FIX 90768ec46 (116: `x / 0` and a literal index outside a fixed array are errors; `"n=" + n` into a string is refused with advice; a number compared with a string literal; empty statements; clearer messages), CTORTMP b7c1a0dde (117: an owned temporary passed to a constructor is destroyed with the statement unless the constructor keeps it), CONSTAUTO b7c1a0dde (123: an `auto` local from a literal has the literal's type by name: `auto z = 2;` is an `i8` (maintainer, 2026-12-26: the documented literal rule stays), an `int` or `long` for C++ calls; `int*` to it is refused; captures, interpolation and constant folds work), LISTPTR b7c1a0dde (122: `l[i] = q` on a list or dictionary of plain pointers is `set(i, q)`; `p ?? make()` owns the new object and never frees `p`; `char[6] c = "abc"` as a field default), CASELOCAL b7c1a0dde (121: a local `const` integer, bool, char or enum is a constant in case labels; narrow ones fold in `int[z]` and `if const` too), IFLDDEF b7c1a0dde (120: `unique I w = um(4);` and `?:` of `new` arms work as field defaults; an interface default that cannot take its value is refused instead of null), MEMINIT b7c1a0dde (119: `: b(p)` on a constructed field calls its constructor; a pointer or text no constructor takes is refused in field defaults, braces and `new`), IFACEARG b7c1a0dde (118: interface parameters with defaults, `nullptr`, unique factories and parent owners work like the pointer forms; a plain `I` return lends; temporaries boxed for a call are freed). In flight: none. Parked 2026-12-26: TMPRECV (the object of `mk().method()` leaks when the method does more than read; branch fix/tmprecv 15568d30e, eight rounds; left: `q = mk().add(1); q.reg();` with a method that stores `this` frees the object too early and `S* y = p ?? mk().add(1); keep(y);` is refused, because `AdoptLaunderedOwningTempResult` passes the argument value to `ParameterIsExactlyReturned`: drop it there, then check the later life of the variable). Dropped 2026-12-25 (maintainer: several `++` in one statement are to be discouraged, not supported): INCSEQ (`(*p++ << 8) | *p++`), advice added to doc/LANGUAGE.md. Next: `return {};` in a value function falls through silently and waits for a ruling. Candidates: IFACEOP, STATGEN2, TEMPELEM (elements and pointers taken out of a container temporary in `?:`, calls, field chains) (repros scratch/box23/next/, list scratch/box23/closeout.md). The Windows gate is still owed for box 22 (47 fixes) and box 23 (host not available).

## Ruled 2026-12-16 and 2026-12-24 (Fable, delegated by the maintainer; veto open on every row, text in each issue file)

| Run | Issue(s) | Work | State |
|-----|----------|------|-------|
| VIEWRET | p3/borrowed-view-fields-passed-through-retaining-calls | per-parameter retention summary | ready |
| RULCXX | p3/cpp-crash-hunt-leftovers-after-cxxcrash C4 (C6 landed); p3/cpp-ternary-move-join-leftovers item 2 | both-order ambiguity; native definition wins; `_ = move` on a [cpp] struct | RULED 2026-12-24, buildable |
| CTORINIT 3-5 | p3/lowered-cxx-field-structs-leftovers-after-t528 | Initializer list: array / union fields, delegating, `[cpp]` fields | steps 1 and 2 landed 8c8c6ded2, 8c8c6ded2; RULED 2026-12-24 |
| ALLOCFAM | internal/plan/cpp-one-allocator-family.md phases 1-3 | free by address range; retire an allocator with live C++ blocks | RULED 2026-12-24, plan phases in order |
| (open) | p3/self-pointer-struct-return-not-in-place | declarations, returns, generic instances, ternary declarations, by-value parameters landed; non-call ternary arms, `[unique]` / `unique<T>` params, function<> / Lambda params open | ready |
| LAMMOVE | internal/plan/lambda-capture-ownership.md phases 2-3 | landed box 22 (1513f6f26, LAMMOVE3) | done |
| LAMMOVE5 | internal/plan/lambda-capture-ownership.md phase 5 | `g = f` moves an owning closure | RULED 2026-12-24; phase 4 landed 8c8c6ded2; phase 5 open |
| - | p3/cpp-ternary-move-join-leftovers item 3 | stays refused | closed by ruling 2026-12-24 |

## State of the 110 open files (2026-11-23)

Box 16 landed ~80 code commits and the count moved 108 -> 106 (p2 + p3): the runs chased review findings that had no
file, and "leftovers" files gained as many lines as they lost. From this box on a p3 landing does not reopen or extend a
p3 file (fix-issue skill), so a run is done when its file is deleted. What the 110 files are:

| State | Files | What moves it |
|-------|-------|---------------|
| Fix-ready, ruled | 2 p2 + 4 p3 | the five runs under Ready to start |
| Fixable backlog, never scheduled in box 16 | 55 p3 | the 26 runs under Batches 2026-11-23 |
| Ruled 2026-12-05 (was: waits on the maintainer) | see the table "Ruled 2026-12-05" | fix runs / plans from that table |
| Plan-bound (needs its plan phase, not a fix run) | 1 p2 + 12 p3 | P2, P4, P6, P7, P9, P10, the native return / param ABI plan, the raw-array desugar |
| Record only / by design (no code owed) | 8 p3 | one doc run: move the record to fix-issue-lessons.md, delete the files |
| Windows host only | 8 p3 | the Windows box |
| Perf / infrastructure measurement | 1 p2 + 7 p3 | a quiet perf session, never mid-box |

Record only: uninitialized-new-array-reads (residue: alloc_zeroed measurement). The other 8 record-only files retired
2026-11-27 to the lessons digest ("Design records 2026-11-27").
Windows only: windows-grouped-err-check-clang-layout-stack-overflow, msvc-postfix-expression-frame-965kb,
cpp-constrained-twin-default-argument-ranking, edge-fill-winui, listview-dark-column-rules,
cpp-override-callee-destroyed-byvalue-param-double-move, cpp-unwind-cleanup-gaps-ctor-new-temporaries (item 3),
cpp-new-remaining-allocator-gaps (MS-ABI names). Plan-bound: lowered-cxx-field-structs-leftovers-after-t528 (P2),
cpp-virtual-base-layout-gaps (P4), no-incremental-build-and-no-up-to-date-check (P6),
run-cxx-runtime-link-and-exit-gaps (P7), member-type-path-remaining-gaps (P9), cpp-std-header-survey-refresh (P3),
self-pointer-struct-return-not-in-place + ctor-lambda-this-closure-relocation + moved-from-struct-leftovers-after-t490
(one native return / by-value param ABI plan, not written yet), moved-raw-heap-array-ternary-destroys-one-element
(raw-array count desugar). Perf: cpp-deferred-special-members-mid-size-harvest-cost, cpp-demand-bodies-torch-cold-cost,
cpp-signature-registration-projects-records, header-cache-residual-growth,
generated-code-is-roughly-twice-the-size-msvc-emits, lsp-slow-after-aborted-interop-compile, clang-tidy-performance-backlog.

## Ready to start

The `ready` rows of the table "Ruled 2026-12-16" above. One run = one worktree; the issue file is the brief's source.

Closed by ruling 2026-11-23 with no code (sections kept as records inside files that have other open items):
alias-return-byvalue-param-leftovers-after-b21 item 3, cpp-ternary-move-join-leftovers conversion-operator return,
the IFERES leg flip.

## Ruled 2026-12-05 (rule-issues run; the maintainer accepted every pick - each ruling is in the issue file)

`buildable` = a fix run can be briefed from the issue file alone; `plan first` = a plan stub exists under internal/plan/;
`closed` = by design, the next records run moves the paragraph to the lessons digest and deletes the file.

| Issue | RULED 2026-12-05 | State |
|-------|------------------|-------|
| p3/relational-call-args-parsed-as-generic-args | RELGEN scope-lookup half ratified | lands with stack131 (fix/relgen 20cc76726), no change |
| p2/expect-error-substring-source-check-loose | end placeholder absorbs one atom | run LINTRATCH (2026-12-16) |
| p3/function-slot-null-zero-spellings (`T{...}` value expression) | brace value expression accepted | plan first: internal/plan/brace-value-expression.md |
| p4/cpp-forwarded-closure-refusals-after-t525 + p3/cpp-capturing-closure-to-std-function | refusals stay; lambda returns inferred; globals initialize dynamically | plan first: lambda-return-type-inference.md, global-dynamic-initializers.md |
| p4/localize-relayed-clang-diagnostics | no translation, prefix only | closed as a question; the unprefixed-sink audit stays |

Already ruled by the maintainer before this run (rows were stale): p3/three-way-comparison-operator (2026-10-02, landed 2026-11-07),
p3/runtime-sized-arrays-vla (2026-11-18), p4/owning-nullable-string (2026-11-18).

## Waits on the maintainer

Nothing (2026-12-24): Fable, delegated by the maintainer, ruled all 18 open questions; veto open on each, text in the issue and plan files,
rows in the table "Ruled 2026-12-16 and 2026-12-24". Earlier list, for the record; not reached on 2026-12-16:
p3/self-pointer-struct-return-not-in-place (native return ABI), p4/cpp-wrapper-request-group-omits-type-dependencies and
p2/cold-cpp-interop-compile-peaks-23-27-gb (cache and budget meaning), p3/chained-assign-raw-inner-into-unique-refused (design).

Log-only box 16 questions with no issue file (not filed, by the p3 filing rule; raise if they matter): CPPCOPY4 item 3
(copy of a unique_ptr-field holder at its last use stays refused, pinned by err_cpp_struct_copy_move_only_field - follows
M10 ruling 4, no change proposed); CPPCOPY5 `queue.enqueue` slot move (owned-param predicate; breaks
test_collection_leaks:4716); IFACECOPY move-qualified interface param with a copy-only class copies once; OVDEPTH2 a
function-pointer `N*&` given a named `p` is refused where the direct call accepts (a bug by bridge transparency, not a
ruling); STRJOIN bare all-move join statement keeps both arms.

## Residue open (rest of the issue landed)

| Issue | Open |
|-------|------|
| p3/moved-from-struct-leftovers-after-t490 | callee destroys by-value params always (RULED 2026-10-29, CFlat ABI; T499 attempt backed out), conditional consumes need the callee drop flag - plan-bound |
| p3/interface-call-overload-ranking-and-conversion | native ConstMask hole (needs core const annotations), first-not-ambiguous picks (nullptr ambiguous + identity wins landed Box 19 IFACERANK e00e61cbb; CONVPTR RULED, buildable), interface single-slot widen, native pointer-field const carry (const twins landed box 23, 8c8c6ded2) |
| p3/ctor-lambda-this-closure-relocation | by-value return of a this-capturing-closure holder awaits the native return ABI plan |
| p3/self-pointer-struct-return-not-in-place | RULED 2026-10-25: C++ guaranteed elision for every ctor-/dtor-bearing native struct (sret + in-place new); plan first |
| p3/cpp-mixed-class-conditional-value-return-argument-refused | (MIXRES 8de9bcd37 landed by-value param / member-callee lvalue arms, nested call-argument `?:`) S3 sret copy, nested mixed at a generic callee, CFlat/C++ temp order, win64 cross-compile refusal |
| p3/alias-return-byvalue-param-leftovers-after-b21 | items 1, 2, 4, 6 open; item 3 closed by ruling 2026-11-23; item 5 ratified, no code |

## Backlog (p3/p4 and plans; groups from earlier builds)

### A - crashes, asserts, link failures

| Run | Issue(s) | Site | Notes |
|-----|----------|------|-------|
| A3 | p3/cpp-incremental-retry-dropped-declarations | ModuleBuilder / IncrementalAction GenModule | latent (t14-t16, t31 cold retries); known trigger closed |
| A4 | p3/cpp-incremental-retry-dropped-declarations | [cpp] struct TU emission | intermittent test_cpp_interop rc, not reproduced; evidence in the file |
| A5 | p4/debug-assert-sweep-leftovers | Debug (assertions-on) builds | residue of the 2026-11-01 Debug sweep |
| A6 | p3/windows-grouped-err-check-clang-layout-stack-overflow + p4/msvc-postfix-expression-frame-965kb | Windows stack depth | MSVC 965 KB ParsePostfixExpressionInner frame; grouped --check overflow in clang layout |
| A7 | p3/run-cxx-runtime-link-and-exit-gaps | --run C++ runtime | Windows link failures, macOS exit() teardown after WINRUN; RULED 2026-11-04: two new/delete families now, one-family plan P7 |

### B - wrong value / wrong overload pick

| Run | Issue(s) | Site | Notes |
|-----|----------|------|-------|
| - | p3/cpp-virtual-base-layout-gaps | virtual base re-exposed by `using` | with P4 virtual-base layout |
| - | p4/cpp-macro-constant-leftovers-after-t98 | macro identity + brace fold | residue: `auto&&`, anonymous-enum lvalue deduction / joins, comma lvalue category |
| - | p4/cxx-byvalue-prvalue-arg-moved-not-elided | prvalue C++ class into a by-value param | conditional / recursive / mk2(mk(1)) callees closed by RETELIDE c6d973843; residue: a later converting argument beside a deleted / private-move prvalue (refused, clang accepts); PRVARG2 2c561d55b closed defaults / literal / operator / converted last args / repeat calls; residue: cvv (blocked by nt_cvv crash), member-template conversions (pinned legs), DELMOVE (pinned err test), non-last derived-to-base order |
| - | p3/cpp-reference-member-leftovers-after-t47 | ref members | REFMEM3 2c561d55b landed brace-form order / mutable-ref by-value param / ref-member aggregate prvalue; residue: see the file head, non-inert-arg wrapper path, elided-range prvalue/array, REFCTX raw-pointer/self-field refusal, return-gate untracked spots (frame pointer via local, CFlat callee, lambda capture); opaque-fn alias refusal and `&f` element RULED 2026-10-29 (stay as is) |
| - | p3/auto-local-of-arithmetic-takes-cflat-width-type-at-cpp-calls | auto local at C++ template call | float and native-call residue |
| - | p3/cpp-call-overload-and-copy-count-parity-leftovers | C++ copy ctor / copy-assign pick | template-ctor return pick + CFlat-callee elision landed c6d973843 (RETELIDE); lambda-capturing callee copy gate dropped for non-escaping lambdas (Box 19 CAPGATE 9e1e9910c; copy-ctor parity file closed), CALLPAR landed c5c01f6e0 (competing `?:` default, bare default ambiguity, ADL, template-only deferral); leftovers file = remaining pre-existing parity shapes |
| B5b | p4/cpp-constrained-twin-default-argument-ranking | MSVC: same-mangled constrained twins share one emitted body | clang-cl residue only |
| G6 | p3/header-cache-residual-growth | in-version prune age rule (sigbase, dead request configs, cxxdemand) | NEW 2026-09-29 (split from G5) |
| G7 | p2/test-suite-over-time-budget | test.sh phases / test_cpp_interop critical path | NEW 2026-11-17: idle warm 357 s, cold 675 s vs ~200/~300 budget; phase timing first, fixture split needs OK |

### C - wrongly accepted (adds a rejection)

| Run | Issue(s) | Site | Notes |
|-----|----------|------|-------|
| - | p4/cpp-brace-overload-ambiguity-leftovers-after-t314 | C++ call / brace-arg ranking | open: fn-name vs fn-pointer param differing by noexcept / nested return, template candidate with a braced list, a tie across two conversion operators by value, cosmetic candidate-list spelling |

### D - wrongly refused (acceptance gaps)

| Run | Issue(s) | Site | Mode |
|-----|----------|------|------|
| - | p3/function-slot-null-zero-spellings | grammar | OPEN residue: `rv.G{0}` expression form does not parse (data-pointer null casts landed e1c9f2121) |
| - | p4/cpp-class-converting-ctor-global-init-and-interface-copy | converting-ctor path | CFlat global dynamic init landed 1e7642d5b; interface holder prvalue landed 2c561d55b (GLOBINIT); CONVPTR 8de9bcd37 / CONVREST 8de9bcd37 landed the rest |
| - | p3/cpp-virtual-base-layout-gaps | virtual inheritance in imported classes | with P4 virtual-base layout |

### E - temporary lifetime, leak, dangle (one issue per run, opus-tier area)

| Run | Issue | Notes |
|-----|-------|-------|
| E3 | p3/cpp-unwind-cleanup-gaps-ctor-new-temporaries | item 2 landed e1c9f2121; item 3 Windows funclet cleanup not exercised |
| E4 | p4/cpp-new-remaining-allocator-gaps | by-design / out-of-scope residue only (bare `Sx(...)` in a reopened namespace beside a global function), Windows MS-ABI array new / delete names; volatile copy closed by ruling 2026-11-18 |
| E7 | p3/cpp-ternary-move-join-leftovers | TERNLEFT c6d973843 + TERNREST c6d973843 closed discarded / nested / place-arm joins and [cpp] mixed decls; residue: argument order, const leaf in nested join, [cpp] mixed return, no-move discard of place + prvalue, const by-value params |
| E8 | p4/nrvo-leftovers-after-t130 + p4/cpp-paren-aggregate-prvalue-member-move | return / NRVO / paren-aggregate elision vs clang; brace-element in-place build landed c5c01f6e0 (BRACEELIDE: unreachable local reads, call/temp args, char* const* params, field/array call slots); residue: see "Still open" in the nrvo file |
| E9 | p3/cpp-unbound-wrapper-later-write-overloaded-byvalue | residue: same-arity overload sets, later C++ default param, mixed template arity (bound-wrapper divergences recorded) |
| E11 | p3/lowered-cxx-field-structs-leftovers-after-t528 | with P2 (cflat-struct-nontrivial-cxx-fields) |
| E12 | p3/cpp-override-callee-destroyed-byvalue-param-double-move | override and caller side fixed (OVRDBL, TRITEMP 1e7642d5b); left: `[cpp] struct` constructor with a by-value class parameter, capturing closure into std::function |

### F - diagnostics only

| Run | Issue(s) | Mode |
|-----|----------|------|
| F1 | p4/localize-relayed-clang-diagnostics + p4/cpp-sink-refusal-cause-lost-under-harvest-suppression | `linker: ` prefix landed c6d973843 (LINKPFX; clang driver line keeps `clang: `); open: audit of unprefixed clang sinks (batch), translation question, harvest-suppression half (full-mode review) |

### G - request cache and incremental infrastructure

| Run | Issue(s) | Mode | Notes |
|-----|----------|------|-------|
| G4 | p3/cpp-noinc-mode-divergences | full | calloc / operator= / esfts base landed 83ef536b0; eager bodies, CRTP 431, __cflat_user 3504, static_assert text landed NOINC2 15d58fbbc; residue: std::map over CRTP [cpp] (no one-shot dropped-decl retry), fixture first stops template 628 / bridge 4047 / interop 2987, wording |

### N - native ownership, move, borrow (opus-tier area)

| Run | Issue(s) | Notes |
|-----|----------|-------|
| N-MOVESINK | p3/unique-field-assign-source-not-marked-moved | indirect-root consumes landed c6d973843 (MOVESINK; move-sink-leftovers file closed); residue (items 1 + 5 LANDED 2c0221a2b NUFIELD; open: 2 static q11 diag, 3 may-reinit family, 4 operator re-init): sink-path false refusals through pointer roots, global/static implicit consume error, conservative misses, operator-call re-init, do-while condition |
| N-RAWOWN | p4/raw-local-owner-bit-leftovers + p3/owning-pointer-release-withheld-when-alias-may-reach + p3/runtime-null-coalesce-new-into-local-leaks | raw owner bit: counter-dependent first-iteration sink, alias-withheld release (leak only), `g ?? new T` leak |
| N-JOIN | p3/moved-raw-heap-array-ternary-destroys-one-element | OBJOIN c5c01f6e0 + CONSTJOIN 8de9bcd37 landed the join; residue waits on the raw-array-count desugar ruling |
| N-VIEW | p3/borrowed-view-fields-passed-through-retaining-calls + p3/move-borrowed-view-field-refused | run VIEWMOVE (Ready): non-move parameter and local assignment RULED 2026-11-23 (copy) |
| N-BORROW | p3/consolidate-named-variable-borrow-provenance + p3/iface-return-call-borrow-precision + p4/deref-of-moved-pointer-guard-inside-callee | borrow provenance of named variables; interface return precision; false positive behind a terminating callee |
| N-RULED | p3/chained-assign-raw-inner-into-unique-refused | parameter half landed 2026-11-18 (a pointer parameter adopts like a local); raw fields never own (RULED 2026-12-05); chain split form landed Box 19 CHAINRAW 9e1e9910c; left: by-value lambda capture of an adopted parameter leaks |
| N-TEMP | p4/statement-temp-gep-leaks | two conservative retention cases, no free |
| N-CONST | p3/native-auto-copy-drops-transitive-const + p3/const-gaps-c-depth-auto-copy-and-named-alias-signatures + p3/trailing-const-leftovers-after-c08 | no branch (deleted 2026-11-18, redo from the issue files); C global exact levels; const plan phase 8 residue |
| - | p4/uninitialized-new-array-reads | ruled 2026-09-03; no detection today |

### L - native language surface

| Run | Issue(s) | Notes |
|-----|----------|-------|

### P - plans and staged work

| Id | Item | Notes |
|----|------|-------|
| P1 | plan converting-constructors (`internal/plan/converting-constructors.md`) | ruled 2026-09-26; eigen_05; absorbs D-row converting-ctor rows. Largest item, own staging |
| P2 | plan cflat-struct-nontrivial-cxx-fields (`internal/plan/cflat-struct-nontrivial-cxx-fields.md`) | ruled A 2026-09-27. Phases 1-4 one per branch. Absorbs E11 |
| P3 | p3/cpp-std-header-survey-refresh | re-run the std header L0/L1 survey on macOS and Windows to refresh the gap list; untouched headers need a CFlat-surface ruling |
| P4 | virtual-base layout (item 2 of p3/cpp-virtual-base-layout-gaps) (`new VB()` record in the lessons digest 2026-11-27) | refused today ("layout cannot be reproduced"; `new VB()` RULED 2026-10-25 by design until the layout lands); needs a plan |
| P5 | p4/owning-nullable-string | RULED 2026-10-21: finish `T?` as a planned feature, plan `internal/plan/nullable-types.md`; RULED 2026-11-18: `T?` stays a built-in nullable pointer, `string?` a borrow, optional values deferred |
| P6 | p3/no-incremental-build-and-no-up-to-date-check | RULED 2026-08-22; whole-program builds |
| P7 | plan cpp-one-allocator-family (`internal/plan/cpp-one-allocator-family.md`) | RULED 2026-11-04: one new/delete family so C++ allocates from a `program` thread's allocator; two families until it lands |
| P8 | p3/runtime-sized-arrays-vla | RULED 2026-11-18: `T[n] a` with a runtime bound = C VLA, optional feature; zero bound and owning elements not ruled; refused until built (run ARRBOUND) |
| P9 | plan cflat-static-fields (`internal/plan/cflat-static-fields.md`) | RULED 2026-11-18: `static` struct field = shared storage (C++ / C# meaning); 4 phases, not started; issue p3/member-type-path-remaining-gaps section 1 |
| P10 | plan cpp-import-module-reuse (`internal/plan/cpp-import-module-reuse.md`) | RULED 2026-11-08 + 2026-11-18: dependency reached through its own module, no candidate skip; phase 1 design spike; issue p2/cold-cpp-interop-compile-peaks-23-27-gb |

### Platform, runtime library, tooling

| Issue | Notes |
|-------|-------|
| p3/cross-target-compile-gaps | cross-target (-p win64) leftovers |
| p4/os-abstraction-process-cb-not-converted | cheap singleton |
| p3/no-tls-in-core-network | TLS unsupported on Linux |
| p3/thread-cannot-go-raii | two independent blockers |
| p3/generated-code-is-roughly-twice-the-size-msvc-emits | codegen size vs MSVC |
| p3/lsp-slow-after-aborted-interop-compile | LSP ~491 s after an aborted interop compile |
| p3/edge-fill-winui + p3/listview-dark-column-rules | Windows UI; Windows box only |
| p4/clang-tidy-performance-backlog | ~232 string building left; profile-gated or turn the check off |

### New or rewritten 2026-09-29 (leftovers from landed rows)

| Run | Issue | Summary | Status |
|---|---|---|---|
| N3 | p3/cpp-virtual-base-layout-gaps | loop back-edge const-pointer dataflow, virtual-base twin | open |
| N15 | p4/cpp-demand-replay-chunk-order-and-prefix | C++ header default-wrapper batch chunk stores a stripped prefix (latent replay failure) | scheduled as CHUNK |
| N28 | p4/cpp-deferred-special-members-mid-size-harvest-cost | R1 deferral costs +1-2% cold on 64..~500-record harvests (interop fixtures); cutoff adjustable later (maintainer) | perf |
| N31 | p3/cpp-interpreter-drops-cc1-only-flags | -Xclang cc1-only flags silently dropped by the Interpreter driver (pre-existing, H1 review) | perf |
| N34 | p3/cpp-deployment-target-env-core-cache-miss | Non-default MACOSX_DEPLOYMENT_TARGET misses the core bitcode cache every compile (R4 review) | perf |
| N35 | p4/cpp-demand-bodies-torch-cold-cost | R4 costs +4.4% cold instructions on torch (json -28%); verdict writes batched in 93b361f6 (-0.55%), rest is clang instantiation | PART 2026-09-29d |
| N37 | p4/cpp-signature-registration-projects-records | Registration projects every record a signature names; -3.6% torch only by skipping projection, which breaks overload order (D4) | perf |
| N42 | p4/cpp-header-unreferenced-global-initializers-skipped | residue: root-const `if const` order (qualified-const landed 2c561d55b GLOBINIT), non-inline extern destructible shared global, same guard macro in two files | p3 |

### std_full tier-2 gaps (test_libs/std_full DISABLED cases; plan internal/plan/std-library-tier2-suite.md)

`DISABLED_WIN` / `DISABLED_MAC` disable a case on one platform only (MSVC-only / libc++-only gaps). Fixing a row removes the DISABLED marker of its case(s) in the same commit (`./test_libs.sh -t 2 std_full --include-disabled` shows XPASS).

| Issue | DISABLED case | Summary |
|---|---|---|
| p3/member-type-path-remaining-gaps | (none) | item 1 CFlat `static` field -> plan P9; item 2 open: `if const` C++ static above int32 |

### Grouped runs 2026-10-10 (ranked; landed rows removed; ready runs are listed under Ready to start)

Score = value / (complexity x risk), value 1.5 per p2 + 1 per p3; C = S/M/L, R = L/M/H (H = C++ overload / CInterop
wrappers / request cache / ownership, or torch). Cheap = fits a Haiku implementer (anchored, risk L-M). Sites marked (u)
come from issue text only - confirm by grep before the run. The sections above stay the per-issue record; after Ready to start, schedule from
this table.

| # | Run | C/R | Issues | Shared site / root cause | Not concurrent with | Cheap |
|---|-----|-----|--------|--------------------------|---------------------|-------|
| 1 | DIAG-TEXT | M/L | p4/cpp-sink-refusal-cause-lost-under-harvest-suppression | shared KIND only (relayed clang / refusal text) (u) | F1 | yes |
| 16 | REFPARAM | M/H | p3/cpp-reference-member-leftovers-after-t47 | conversion-gaps file closed by REFCONV c5c01f6e0 (`operator X&&()`, inherited ref operators, nonzero-offset base); residue: reference members | CTOR-VIABILITY | no |
| 20 | FNWRAP-RES | L/H | p4/cpp-forwarded-closure-refusals-after-t525, p3/cpp-capturing-closure-to-std-function | residue after FNWRAP (see issue files) | ELIDE (P2 plan) | no |
| 22 | CHUNK | M/H | p4/cpp-demand-replay-chunk-order-and-prefix | chunk store, CxxIncrementalGroup ParseRequest | CACHE-KEY, A3 | no |
| 25 | CONSTTWIN | L/H | p4/cpp-constrained-twin-default-argument-ranking | residue: MSVC shared-symbol body choice (Windows host) | CONSTPOINTEE | no |
| 26 | SRCTYPE | L/H | p3/auto-local-of-arithmetic-takes-cflat-width-type-at-cpp-calls | residue: floating auto local (float/double) at C++ calls | - | no |
| 27 | CACHE-KEY | L/H | p4/cpp-wrapper-request-group-omits-type-dependencies (template-argument-headers LANDED 15d58fbbc) | residue after e1c9f2121 (key + cold/warm tiers fixed): wrapper-body refusal guard; CFLAT_CPP_INCREMENTAL=0 calloc overload | CHUNK, G3 | no |
| 28 | BORROW-PROV | L/H | p3/consolidate-named-variable-borrow-provenance | borrow provenance of named variables through helpers; design first (N-BORROW) | N runs | no |

Cheap singletons (S, risk L): p4/os-abstraction-process-cb-not-converted.
Overload/ctor selection family (never two at once): PTRRANK, CTOR-VIABILITY, CONSTTWIN.

### Consolidation 2026-11-23 (user request; every p2/p3 file reread, named sites grepped; map scratch/consolidate/map.md)

Merged (members verbatim under `## From <old>`, 0 lines lost): p3/cpp-virtual-base-layout-gaps <- 4 files (P4 plan work,
FlattenCxxLayout / RejectUnsupportedCxxLayout); p3/cpp-incremental-retry-dropped-declarations <- 2 (ParseRequest retry +
DropBlamedDeclarations, repro first); p4/cpp-demand-replay-chunk-order-and-prefix <- 2 (one replay block in ParseRequest;
the stripped-prefix half may already be fixed). p3 101 -> 96.
Corrections to the Batches table below: NCONST is three unrelated sites (LSP RegisterResolvedCall, MapRawGlobal, auto
inference); TERNARY's discard-ternary item 7 (native converting ctor from a call result, `A a = mkB()`) CLOSED 2c0221a2b (was still
refused) and cpp-static-local's open item is global dynamic init; GLOBINIT's real shared root (CFlat globals have no
dynamic initializer) is a design question under the global/static storage ruling; DIAG view-element-gate needs a
decision (scorer refusals vs drop the hint); DRIVER's cross-target-compile-gaps is maintainer-deferred.
Only batch-mode group found: B1 CACHEHYG (LANDED 15d58fbbc: residual growth, LSP resolved-call closed; chunk-order numbering landed, poisoned-entry half + lsp-slow open): cpp-demand-replay-chunk-order-and-prefix, header-cache-residual-growth,
lsp-slow-after-aborted-interop-compile, trailing-const-leftovers-after-c08 (LSP half). Full-mode order after it:
cpp-mixed-class-conditional-value-return-argument-refused (Opus), discard-ternary item 7 (CLOSED 2c0221a2b), cpp-incremental-retry-dropped-
declarations, copy-count files one at a time, request-cache files one at a time.

### Batches 2026-11-23 (the 55 fixable p3 files never scheduled in box 16)

One batch = ONE worktree and ONE implementer working the files in the order given, one review per round for the whole
batch, one bar at landing. A file is done when it is deleted; a batch that cannot empty a file says why in the file
and stops (no new p3 file, no appended review findings). Groups come from the row notes above (sites marked (u) there
stay unconfirmed - grep before the brief). After Ready to start, schedule from this table, top down.

| # | Batch | Type | Files (order) | Shared ground | Not concurrent with |
|---|-------|------|---------------|---------------|---------------------|
| 1 | TERNARY (LANDED 98b1f320e, residue in each file) | E | cpp-ternary-move-join-leftovers, (discard-ternary CLOSED 2c0221a2b), cpp-mixed-class-conditional-value-return-argument-refused, cpp-static-local-derived-to-base-and-lvalue-ternary-copies | `?:` joins of C++ classes: arm category, move / copy, discard | COPYCOUNT |
| 2 | COPYCOUNT (LANDED 2c561d55b: member set, leading packs, unbound defaults / ?: arms, sole aggregate element; rest OUT per file) | B/E | cpp-call-overload-and-copy-count-parity-leftovers, cxx-byvalue-prvalue-arg-moved-not-elided, nrvo-leftovers-after-t130, cpp-paren-aggregate-prvalue-member-move, cpp-unbound-wrapper-later-write-overloaded-byvalue | copy / move counts and elision vs clang at calls and returns | TERNARY, CPPASSIGN, overload family |
| 3 | CACHE (reach guard LANDED 15d58fbbc CACHE2; noinc LANDED 15d58fbbc NOINC2; --check stores + warm refusal diagnostics LANDED 15d58fbbc CACHE3) | G | cpp-wrapper-request-group-omits-type-dependencies, (template-argument-headers LANDED 15d58fbbc), (check-mode CLOSED 15d58fbbc), cpp-noinc-mode-divergences | request-cache key and the non-incremental path | CHUNK |
| 4 | CHUNK | G/A | cpp-demand-replay-chunk-order-and-prefix, cpp-incremental-retry-dropped-declarations | incremental action, chunk store | CACHE |
| 5 | NBORROW (partial LANDED 98b1f320e; design file untouched, residue in each file) | N | consolidate-named-variable-borrow-provenance (design first), iface-return-call-borrow-precision, deref-of-moved-pointer-guard-inside-callee, unique-field-assign-source-not-marked-moved | borrow provenance / moved-state dataflow | every N batch |
| 6 | NRAWOWN (LANDED 2c0221a2b: in-block re-own, swap adoption, `??` assignment; residue in each file) | N | raw-local-owner-bit-leftovers, owning-pointer-release-withheld-when-alias-may-reach, runtime-null-coalesce-new-into-local-leaks, statement-temp-gep-leaks | raw owner bit, conservative releases (leaks only) | every N batch |
| 7 | NCONST (LANDED 98b1f320e: both files closed; trailing-const file closed earlier) | N | native-auto-copy-drops-transitive-const, const-gaps-c-depth-auto-copy-and-named-alias-signatures, trailing-const-leftovers-after-c08 | const plan leftovers (redo from the files, the old branch is gone) | PTRCONST |
| 8 | BRACE | B/C | cpp-brace-overload-ambiguity-leftovers-after-t314, cpp-macro-constant-leftovers-after-t98 | LANDED 2c561d55b (backing file closed; pointee-const fn-name ranking); residue: noexcept / nested-return fn-name ranking, macro-constant items stopped (`auto&&` needs a ref-declarator ruling, anon-enum lvalue cells matched master) | overload family |
| 9 | GENERIC (LANDED 98b1f320e: C++ template instance as value, overload-join pins; residue auto-local file) | L | generic-instantiation-value-leftovers, generic-overload-not-joining-concrete-overload-set, auto-local-of-arithmetic-takes-cflat-width-type-at-cpp-calls | generic / template deduction and the deduced type at C++ calls | - |
| 10 | DRIVER | cheap | (cc1 flags + deployment-target cache LANDED 15d58fbbc) cross-target-compile-gaps (maintainer-deferred) | driver flags and target keys; no codegen | - |
| 11 | CLOSURE (RULED 2026-12-05: refusals stay, lambda returns inferred, dynamic global init; plan first) | D | cpp-forwarded-closure-refusals-after-t525, cpp-capturing-closure-to-std-function | CFlat closures into std::function | P2 plan |
| 12 | GLOBINIT (LANDED 2c561d55b: interface holder prvalue, qualified if-const; rest = design / ruling) | B/D | cpp-header-unreferenced-global-initializers-skipped, cpp-class-converting-ctor-global-init-and-interface-copy | dynamic initialization of globals | - |
| 13 | DIAG | F, batch mode | cpp-sink-refusal-cause-lost-under-harvest-suppression (box 18: needs a harvest-time capture design, not one site) | message text only | F1 |

Singles (one file, one run): cpp-reference-member-leftovers-after-t47 (REFPARAM), cpp-virtual-base-layout-gaps (N3),
alias-return-byvalue-param-leftovers-after-b21, function-slot-null-zero-spellings (grammar),
debug-assert-sweep-leftovers (A5), os-abstraction-process-cb-not-converted, no-tls-in-core-network, thread-cannot-go-raii,
cpp-incremental-retry-dropped-declarations (not reproduced; needs a repro before a run).

Three implementer slots without collisions: one of {TERNARY, COPYCOUNT, BRACE, PTRCONST, CPPASSIGN} (C++ call / overload
ground), one N batch, one of {CACHE, CHUNK, DRIVER, GENERIC, DIAG, GLOBINIT, CLOSURE}.

### Parked - needs a maintainer ruling before any work

Moved up: see "Ruled 2026-12-05" and "Waits on the maintainer".

### Conflict map (never concurrent)

The overload/ctor family (PTRRANK, CTOR-VIABILITY, CONSTTWIN, CONSTPOINTEE, REFPARAM) all touch
LLVMBackend_Overloads ctor/argument selection - run them one after another. CONVOP and the operator ranking in MainListener_BinaryOperators share operator dispatch.
A3 and CHUNK share the incremental action. CACHE-KEY -> G3 share the request-cache key. N runs share the ownership
dataflow in MainListener / nulldf - one native ownership run at a time.
