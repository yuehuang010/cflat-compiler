# Lessons from the fix-issue rounds

Durable, cross-cutting lessons accumulated while working `internal/issue/` entries through
2026-07-28..30 (the `as`/`is` family, interface boxing, the return dangle, generic-interface
registration, and the four layers of the generic namespace key space).

These are here rather than in `internal/issue/` because they outlive any single issue. An issue
file is deleted when its bug is fixed; a lesson that changed an outcome more than once should
not be deleted with it. Every note below cost at least one confirmed defect to learn, and most
of them cost the same defect twice.

Active issues live one file per issue under `internal/issue/` (`p1/`-`p3/` bugs by severity, `p4/` tracked but WON'T FIX (maintainer 2026-12-24), `hold/` parked or awaiting a ruling; the `ui/` bucket was retired 2026-10-21 into p3). The old
`internal/issue/interface-issue-queue.md` index was retired on 2026-08-08; its durable lessons
were folded in below and its landed design records survive as the digest at the bottom of this
file. `internal/testing-notes.md` holds the mechanics of the suites.

---

## On reviews

- **A review round found a confirmed defect in nearly every round of this work. Never skip
  them.** Reviews repeatedly caught the fix agent's REASONING while its code was fine.
- **The generic-interface work took SIX rounds and produced SIX confirmed defect sets, every one
  found while `./test.sh` was GREEN** (522, 526, 530) - a SIGSEGV, a silent wrong-value
  miscompile, a stdlib-breaking false rejection, two dead checks. Layers 3 and 4 repeated it.
  **Read that correctly: not one of those defects was a leg asserting something too weak.** The
  suite asserts VALUES, not "it compiled", and it caught everything in its scope. Every miss was
  a shape with no discriminating input - no leg at all, or a leg whose only spelling could not
  reach the path. So the conclusion is not "distrust green"; it is that green answers only for
  the inputs someone chose to write, and that choice is made before the fix (see "On tests").
- **Scope each review round to what the last round CHANGED, and say what not to re-verify.**
  Rounds that re-covered settled ground burned budget; the rounds that found the worst defects
  (laundering, dead backstops) were the narrowly-scoped ones.
- **A "safe with listed fixes" verdict is not "clean".** Read the list; twice the listed items
  included a factually false diagnostic and a test that could not reach its leg.
- **Run the review BEFORE the test merge, not beside it.** Launched in parallel to save
  wall-clock, the review found two silent wrong values *after* their tests had already been
  folded into `Test/`, and the merge agent deleted the scratch directory the review was still
  drawing witnesses from. The parallelism saved less than it looked like it would.
- **Build a PRE binary early and keep it until the very end.** A detached worktree at HEAD plus
  `cmake_build.sh release` is one command, and it converts "the agent says this is a tightening"
  into a verified before/after. It caught a report that framed a REGRESSION as a tightening, and
  separately caught a tightening whose claimed witness did not compile on PRE at all - the claim
  was true, the evidence was not.
- **Keep the PRE binary OUTSIDE the repo**, in a detached worktree at the merge base, referenced
  by absolute path (2026-08-03: one parked in `scratch/pre/` was deleted by an agent tidying up). A
  copied exe is not a PRE binary. **Verify its identity before quoting it** - exit 127 on every
  probe is a missing binary, not a compiler verdict.
- **A stalled or failed review agent is not a clean review.** One round's reviewer died mid-run
  with no report; treating the silence as "nothing found" would have shipped an unverified cache
  round-trip.
- Point reviewers at the TRUE master binary (`x64/Release/cflat`); make them rebuild BOTH sides
  and verify the master binary's identity themselves.
- **Verify the PROOF, not just the answer.** One proof drove both binaries with `--check`, was
  vacuous, and still reported the right conclusion. Demand real `-o` codegen. (Correction:
  `--check` DOES reach the zero-implementor rebox diagnostic.)
- Make reviewers state how they validated their own harness is non-vacuous. One ran its
  classifier against known-differing files in both directions first, and caught that 2 of its 3
  real diffs were HIDDEN because `expect_error` output looks like a diagnostic on both sides.
- Never let the agent that wrote a fix be the only one to hunt for its consequences. Rounds 6
  and 7 of the `if const` attempt each INTRODUCED the next defect while fixing the previous one.

## On the reference you are matching

- **When the fix is "make X agree with Y", Y is an ORACLE and must be verified
  independently before you trust it.** On 2026-08-02 `S gs = {1,2};` at global scope silently
  zeroed while the identical local spelling was rejected, so the fix was specified as "make the
  global declarator agree with the local one". The agent copied the local path's gating
  condition (`initializer->initializerList()`), which carried the identical hole: a second brace
  spelling lives on `initDecl` directly, so `S gs {1,2};` bypassed the new guard entirely and
  the filed bug survived its own fix. **Agreement with a broken reference is invisible to a
  strategy built on agreement** - every check available to that strategy said the two scopes now
  matched, and they did, including in the hole. The measurement that exposed it was running the
  ORACLE against itself: local `S ls = { a=1,b=2 }` gives `a=1 b=2`, local `S ls { a=1,b=2 }`
  gives `a=0 b=0`.
- Corollary for the axis list: a construct's SYNTAX spellings are a separate axis from the types
  and scopes it appears in. That enumeration covered struct/union/class, global/local,
  namespaced, `static`, `const`, containers, arrays and nesting, and never asked how the
  initializer itself could be written. The existing spelling-axis lesson is about NAME spellings
  (bare/qualified/aliased); this is its syntactic twin and was missed because the first pattern
  matched so readily.

## On claims of equivalence between two binaries

- **"Pre-existing" / "unchanged" / "not a regression" is a MEASUREMENT, and it must be taken in
  the exact spelling the claim is about.** Two such claims were wrong in a single 2026-08-02
  issue. A filed P1 said its repro was "identical on both the pre-change and post-change
  commits" using the bare spelling; measured, `S* p = {a=1}` really was identical (`0x1` both sides) while
  `S* p {a=1}` went from `ptr undef` to `inttoptr (i64 1 to ptr)` - changed by the very commit
  filing the issue. Separately a coverage cell reported as "now deep-copies exactly like the
  named-local spelling" in fact leaked 16 bytes the named-local form does not.
- Both errors have the same shape: equivalence INFERRED from a sibling spelling rather than
  measured per spelling. In an issue where two spellings behaved differently pre-fix - which was
  the whole finding - inference between them is exactly the step that cannot be taken.
- Cost: one round-trip each, after the fact, on work already believed finished. Requiring a
  measured pre/post pair with every equivalence claim is cheaper than any of them.

## On changing approach vs. patching

- **When site enumeration misses twice, change the method - do not add two more sites.** The
  generic-interface fix cycled reject-at-end-of-compile -> reject-at-site -> delete-the-check
  before landing on **record-then-resolve**: record `{name, file, line, col, role}` where the
  facts are local, resolve once where the tables are complete. Recording cannot reject, so a
  MISSED site degrades to "no diagnostic" instead of to a false rejection.
- **Defer the decision to where the facts are complete, but capture location and role where you
  have them.** Two independent fixes (the return-dangle record and the generic-interface
  registration record) converged on this from opposite directions.
- **Check whether your precondition is TRANSIENT before rejecting on it.** "In
  `genericInterfaceInstances`, not in `interfaceTable`" reads like a bug state and is the normal
  state during monomorphization (`LLVMBackend.h:16301`). Deferring turned three legitimate
  shapes from rejected into working - the check was not merely mis-worded.
- **When you widen a ROUTING predicate, every VALIDATION predicate keyed on the narrow one
  becomes a hole.** `GetType`'s `isInterface` was widened; `IsInterfaceType` was not; an
  early-out then laundered a 1-slot vtable into an 8-slot interface. A 68-site sweep was needed.
- **Do not reuse a predicate across a change of QUESTION.** The return-dangle pass reused
  `CallIsPointerOpaqueIntrinsic` for its neutral set; that helper also admits `llvm.mem*`, sound
  for ITS question (a pointer value's escape) and wrong for this one, where a memcpy into the
  slot is a real write. The codebase already knew - the sibling `AllocaIsLoadStoreOnly` comments
  exactly this.
- **A deleted safety check needs its harm argument tested, not reasoned.** "A fat pointer with
  no vtable must crash at the first method call" was true of the CALL path and false as a
  general claim - the unrouted type is a PIPE you assign through. One experiment settled what
  three paragraphs of reasoning could not.
- **When an agent cites a justification, check it still holds AFTER the change it is
  justifying.** One justification was true when written and false after its own edit.
  Over-broad candidate sets are SAFE for suppression and UNSAFE for blame.
- **A "this is dead code, so it needs no handling" justification is a deferred bug.** Make the
  agent prove the grammar constraint it depends on.

## On guard polarity

The recurring failure mode of this whole family, stated once:

- **Prove what you reject; accept what you cannot prove.** The primitive-array boxing guard
  proves three things before rejecting (registered interface target, builtin-primitive source
  element, provably pointer-shaped source) and accepts everything else. A 493-file sweep plus
  ~30 probes found no false rejection.
- **An allowlist has the opposite polarity and fails.** The closure-widening fix's intermediate
  version accepted only a named function, an `IsFunctionPointer` value, or null - and
  false-rejected a legal `io.lam(k > 0 ? a : b)`, because a `?:` join carries none of the three.
  It had to become "reject only what can be PROVEN to be data".
- **Reading a helper's `false` as a negative claim is how false rejections start.**
  `IsOwningValue` answers only a `LoadInst`; treating its `false` as "not owned" produced one.
- **The polarity can invert when you move a check.** Boxing `?:` arms early skipped the
  whole-expression owned-return check entirely - which cured a false rejection and equally
  removed the check for arms that own nothing, turning a rejection into a compiling double free.
  The check had to move INTO the per-arm walk, with the opposite polarity from the outer one.
- **A guard placed after an implements check has more copies of that early-out.** Go find them:
  the fourth boxing site was missed on the first pass for exactly this reason.
- **Build the accept-set BEFORE the guard, not after.** Enumerate and freeze as value legs the
  programs in the same neighbourhood that master compiles and runs correctly, then write the
  rejection. Reviewed on 2026-08-02 across five issues: false rejections are the single largest
  consumer of rounds in this repo. Two issues were parked having landed nothing after three rounds
  each (the funcptr-signature round, four false rejections; the delete-borrowed-box round, five), and a third
  spent a full fix+review round adding a rejection site and taking it back out. The accept-set gets
  built either way - the reviewer cannot judge a guard without it. Building it first costs a
  fraction of building it as review findings.
- **Do not add a site to a rejection because a probe printed a strange number.** Establish that the
  site is broken from the `--no-opt` IR. On 2026-08-02 a named-argument site was rejected on a probe
  reading `(int)(i64)p`; the number was a truncated stack address of a correctly materialized temp,
  and that site had never had the bug. Its three genuinely-broken siblings returned the packed field
  bytes (`0x1`, `0x200000001`) - an address versus field bytes is the whole distinction, and it is
  invisible in the decimal value. The rejection's own message was false at that site.

## On the code

- **`LogError` THROWS - treat it as a control-flow edge.** Three bugs traced to state or an IR
  bracket left open on the unwind path. It also never returns on the CLI path (`exit(1)`), so
  code after it is dead - one "reports every offender" loop ran a single body and its dedupe set
  and RAII restore were dead code. Brief every fix agent on both halves.
- **State that steers name resolution must not survive a reset.** `currentNamespace_` steers the
  generic key space; `LogError` unwinding past a hand-rolled save/restore left it stale, causing
  FALSE REJECTIONS in every later file of a batched `--check`. Clear it in `ResetForReanalysis`
  and make every save/restore RAII. `test.sh` runs one file per process and **cannot express
  this class of regression**; `test.bat` and LSP re-analysis are the batching consumers.
- **Struct nesting and namespace nesting share ONE dotted key space.** A template in
  `namespace Outer` and one nested in `struct Outer` are both keyed `Outer.Box`. Recovering a
  declaring scope with `rfind('.')` on the key is therefore always wrong. This was the single
  most expensive mistake in the generics family - it shipped two silent wrong values. Record the
  scope in a parallel map at registration; never derive it from a key string.
- **A name must be RESOLVED once, where the scope that gives it meaning is still current, and
  the resolved result RECORDED.** Never re-derive a declaring scope from a key, and never
  re-resolve a spelling downstream. Learned four separate times in one feature.
- **Before tightening a name-only discriminator, sweep `core/` and `example/` first.** A
  name-only rejection once turned `int C()` in a lock group - which master compiles and runs
  correctly - into a hard error with a factually false message, and **the suite could not see
  it: no in-repo `.cb` used the construct.**
- **`--init` is load-bearing.** Any new field on `TypeAndValue` / `StructData` /
  `AnnotationValue` that an analysis reads, and any key or mangled-name change, MUST move the
  cache round-trip in `LLVMBackend.cpp` in the SAME change, or it is silently dropped on a warm
  cache and `expect_error` tests stop firing. The cache is a named-key JSON map, not a
  positional record, so an absent field is an unambiguous absence and cannot desync later ones.

## On tests

- **Assert VALUES, never "it compiled".** Every leg in `Test/` gives the wrong answer a
  different observable value from the right one (`Test("gf_collision_ns", Gf1NS.f(), 11)`), and
  the ambiguity legs assert both halves together so a collapse onto one instantiation cannot
  hide. This is why a green run is worth trusting for what it covers: the failure family here
  includes binding to the wrong template, which links cleanly and would pass any compile-only
  check. Keep this property when adding legs.
- **Assert the RESOURCE, not only the value, when the change touches ownership or lifetime -
  and for EVERY owning type the change can reach.** On 2026-08-02 a unique-field fix wrote 23
  value legs that rigorously asserted destructor counts (`no_early_free`, `freed_once`,
  `source_nulled`) for the `Node*` it was reasoning about, and asserted values only for the
  `string` case. The values were correct - the leaked buffer was the OLD destination, not the
  one being read - so the leg passed while the commit leaked 16 bytes. Nothing in the suite said
  so; the evidence was `Test/test_move.cb` itself moving from 13 allocations / 256 bytes to
  14 / 272 under `leaks --atExit`. The discipline was present and applied to one axis; the
  defect landed in the neighbouring one.
- **A leg that cannot fail is worse than no leg, because it reads as coverage.** Literal `Test(name, lit, lit)`
  legs are linted (`utilities/lint_test_legs.py` check 4); still sweep for legs that pass with the fix reverted.
- **One spelling tests one code path - so enumerate the axes BEFORE writing the legs.** This,
  not assertion strength, is where the misses came from. Two axes were each missed twice: the
  **spelling axis** (bare vs qualified vs aliased vs inferred use of the same name) and the
  **collision axis** (the same name declared in two scopes, plus its unique-name twin - the twin
  is the only form that proves the bare spelling reaches its OWN key rather than being absorbed
  by a same-named global). Layer 4's first cut had value-correct legs for every shape and still
  could not see the bug, because all of them used the colliding spelling.
- **A test can PASS while unable to reach the leg it claims.** Two negative tests did - one
  pinned a shape caught by an EARLIER record site, the other passed only because a declaration
  and a conversion shared a line number. Both were caught by review, never by the suite. When a
  test pins a diagnostic several sites can emit, pin the ROLE-specific wording and prove which
  site fired. **Mutation-test it: delete the record, the test must fail.**
- **Build the test corpus BEFORE the fix**, recording each leg's verbatim pre-fix behaviour. A
  leg that passes on both the before and after binaries is testing nothing. This is the one
  process step that has worked every time.
- **Retire the corpus when its legs are merged.** A tracked corpus outside every test glob is
  run by nothing, so the next diagnostic or mangled-name change breaks it silently and someone
  spends an afternoon on a stale red file that was never authoritative. Move the verbatim
  pre-fix tables into the design record and delete the corpus with the issue.
- **Verify a negative test is non-vacuous against the RIGHT baseline.** A test can be vacuous vs
  master yet still be a real tripwire for a defect introduced mid-work. Record which binary it
  discriminates against rather than labelling it vacuous.
- **`expect_error` is fail-fast by design: a bare leg's error ends the check.** Dead legs are linted
  (`utilities/lint_test_legs.py` check 1, PASS lines tied to legs); put a bare leg alone or last in compile order.
- **No path, drive letter or `$`-mangled name in an `expect_error` substring** - linted (`lint_test_legs.py` check 3);
  pin the basename + (line,col) tail.
- **A deferred (end-of-compile) diagnostic cannot be caught by a SCOPED `expect_error` block.**
  The block closes first and prints `FAIL: expected error ... did not occur`, then `exit(1)`s
  BEFORE the real diagnostic - so the stated reason is the opposite of the truth. Use the bare
  file-scope form for anything deferred, and say so in the file.
- Bugs needing 2+ `expect_error` legs in ONE function are a recurring blind spot.
- **Docs must not sell an unreachable guard as the safety story.** Apply such a correction to
  the COMMIT MESSAGE too, since that outlives the doc.
- **A `test_cpp_interop` "FAIL compile" whose output stops at a PASSING `expect_error` line is
  the heavy-test timeout, not the branch.** A header cache version bump makes the first landing
  bar compile the fixture cold (~430 s at load ~10, limit 480 s in test.sh). T101 and T103 both
  hit it on 2026-10-11. Confirm with one standalone compile under gtimeout 900 (cold, then warm
  = 0 s) and its run exit before landing; never weaken the leg or the limit to get green.
- **`expect_error` matches the `LogError*` format-string text, not the printed `en.json` text** (T110). Copy the
  substring from the code. `lint_test_legs.py` check 2 catches en.json copies and, since LINTRATCH (box 22),
  any new substring no format string can print (older ones are listed in `lint_test_legs.baseline`).
- **A Mac-green leg that leans on `long` width or a non-fixed enum's width is Windows-red.** LLP64: `long` is 32-bit
  (so `long*` converts like `int*`), and MSVC keeps a non-fixed enum `int`. Fix box 2026-10-15 shipped three such legs
  (T276 header twin, T296 and T298 `long` pointees), all red only at the close gate. Spell the 64-bit case `long long`,
  guard header twins with `#if !defined(_MSC_VER)`, and the CFlat leg with `if const (!__WINDOWS__)`.

## On agent reports

- **Agents have reported work that did not exist** (a status update posing as an implementation,
  0 commits; a "clean" review that was still RUNNING). After every agent report run
  `internal/skill/fix-issue/branch.py status <worktree>` - commits ahead, porcelain, diff stat,
  live processes - and read the diff before believing any of it. A live process means the worktree
  is occupied (an orphaned child or a resumed agent): never escalate into it (2026-07-31
  near-clobber).
- **Counterexample worth trusting**: an agent reporting a bug ITS OWN tests caught is doing real
  work. Fabricated reports do not contain self-inflicted findings.
- When an agent proposes diverging from the issue file's fix direction, treat it as a RISK.
- Tell agents to work in their own `scratch/<prefix>/` directory and never run `git stash`.
- **When an agent overrules your instruction and explains why, check whether it is right** - it
  often is. Twice on 2026-07-31 an agent rejected a key I suggested (`ElementOwningUnique`,
  which is only ever set for a case that could never match) and corrected my arithmetic about
  test counts. Both corrections were right. An agent that pushes back with a reason is
  displaying exactly the behaviour you want.

## On concluding something is unused or unsupported

- **A repo-wide grep proves the SPELLING is unused. It proves nothing about whether the
  CAPABILITY is real.** On 2026-07-31 `function<T>*` was rejected wholesale on the reasoning
  that master's success looked like a constant-folding coincidence and that no file in `Test/`,
  `example/` or `core/` used it. Both premises were checked; the conclusion was still wrong -
  the out-parameter had genuine store-through IR (`store ptr %storemerge, ptr %slot`), and the
  rejection removed a working language feature. It was also trivially bypassed by a type alias,
  so it was not even self-consistent.
- **Read the IR before calling a behaviour accidental.** "It only worked by luck" is a strong
  claim about the compiler's semantics and needs the same evidence as any other. If the emitted
  code does the right thing for the right reason, the capability is real.
- **A fix can be HALF DONE along a spelling axis you did not enumerate.** The same
  `break`-without-dims bug lived in both the direct `function<T>` branch and the function-type
  ALIAS branch. Two rounds fixed only the direct one while the issue file was already staged for
  deletion - the P1 would have been "closed" while still reproducing under `using Cb = ...`.
  Before deleting an issue file, re-run the repro through every spelling that reaches the same
  code path: alias, generic argument, namespace-qualified, nested.
- **When a widely-read type flag changes, audit every guard that READS it.** Setting `Pointer`
  on the function-pointer parser branch was correct and fixed real bugs - and it silently
  disarmed the `unique`-field shape guard (`!f.Pointer || f.ElemPointer`), so a
  `unique Lambda<T>*` field started compiling and freeing a CODE address. Found only by the
  third review. The blast radius of a type-flag change is every predicate mentioning that flag,
  not the feature you were working on.

## On issue files and severities

- **Probe an issue before scoping work from it, even a carefully written one.** Consolidating
  three files took under an hour of probes and corrected all three: one claimed a severity its
  repro does not support, one asserted a shape works that does not, and a queue note claimed two
  issues shared a fix that they do not. A filed root cause is a hypothesis with a citation, not
  a measurement.
- **A severity recorded from a repro DIRECTION is unverified.** Both "silent miscompile" claims
  that were never actually run turned out to be false rejections instead.
- **Verify crash claims with `-o` before believing them.** One "compiler crash, zero output" was
  the PROGRAM segfaulting: `--run` JITs in-process, so the two are indistinguishable.
- **Issues filed while looking at feature X tend to be described as X bugs.** Three separate
  files called the generic key-space bug an interface problem; it affects every generic template
  kind. Probe the neighbouring kinds before fixing - it is cheap and it sets the real scope.
- **Consolidate on the shared ROOT, not the shared symptom, and say what you did NOT merge.**
- Issue files can be wrong: one repro did not reproduce as written, another described a fault
  milder than reality. Have the fix agent verify the repro FIRST and report what it saw.
- **A stale crash SIGNATURE does not mean a healthy area - re-measure the area, not the
  signature.** `llvm-cannot-select-sign-extend-on-const-array-index` was named for a fatal error
  that stopped reproducing on every one of 12 probes; re-running the axes it had never enumerated
  found four live failures in the same area, one of them a compiler SIGSEGV worse than the crash
  the file was named for. Renaming it to describe the measured behaviour
  ([[fixed-array-storage-guards-miss-four-axes]]) was worth the churn of updating three
  references: a slug naming a dead symptom sends the next reader looking for the wrong thing.
- **"The shape that fed it is rejected now, so there is no live repro" is a hypothesis about
  every OTHER shape.** It has been written twice in this repo and been wrong twice. Enumerate
  the axes - decl-init, assignment, compound assignment, global, join, parameter, return, field,
  element-of-multidim - and only then write it.

## On the differential corpus sweep

- **The strongest available evidence for "did any behaviour change?" is a whole-corpus A/B, not
  hand-written probes.** Build the parent commit in a separate scratch worktree, run `--check`
  (or compile+run where values matter) over EVERY `.cb` in `Test/` and `example/` with both
  binaries, and diff. One review did this across 417 files and found exactly two differences,
  both the intended new test legs - which settled a false-rejection question that no amount of
  targeted probing could have closed.
- Reach for it whenever a change touches something every program flows through: a guard
  predicate, overload resolution, symbol mangling, type-flag semantics. Targeted probes only
  prove the shapes you thought of, and the dangerous shapes are the ones you did not.
- Tell the reviewer to report the scratch worktree path so it can be removed afterward; a
  forgotten one shows up in `git worktree list` later and reads like an abandoned fix branch.
- **Hand the corpus over; do not build it twice.** The fix agent's probe corpus stays in `scratch/`
  until the merge, and the reviewer spot-checks it rather than reconstructing one. Measured over
  2026-08-02's rounds, fix agent and reviewer each spent roughly 130k tokens on probes, and the
  duplicated half never found anything: every real defect came from attacking an axis the fix
  agent's corpus did not cover. Re-measure a sample to confirm the report's pre/post pairs are
  real - that is cheap - and spend the rest of the budget on the gaps.
- **A zero-difference sweep rules out NOTHING when the corpus performs no crossing.** The sweep
  answers "did any file I already have change behaviour", never "is the new rule correct". On
  2026-08-02 a funcptr comparator swept 424 files with zero differences and was then shown to
  hard-error on three programs master runs correctly, each reachable in about three lines. No
  corpus file crossed a signedness or namespace boundary at a `function<>` argument, so the sweep
  structurally could not see it. When the change adds a REJECTION, the sweep is the weaker half of
  the evidence: the stronger half is a TARGETED must-still-work corpus that deliberately crosses
  every equivalence boundary the new rule could mistake for a difference. Build that first.
- **A macOS sweep never compiles the Windows-only core.** `core/com.cb` and `core/ui_native/*.cb`
  are not in the swept set on this host, and they are where some type spellings are dense. A green
  sweep here says nothing about them - reason about the affected spelling instead of counting files.
- **A sweep run with `--check` cannot see a codegen crash.** `--check` stops before the backend,
  so a program that segfaults the compiler under `-o` can pass `--check` with exit 0. Measured
  2026-08-02: `char[2][8] b = default; b[0] = "hello";` gives `--check` rc 0 and `-o` rc 139 with
  zero output. If the change touches anything that lowers, sweep with a real compile on at least
  a sample, or the sweep's green is only about the front end.
- **Do not pipe the compiler into `head` and then read `$?`** - you get `head`'s exit code, not
  the compiler's. Two "exit 0" readings in the 2026-08-02 array sweep were this mistake.
  Redirect to a file, then check `$?`.

## On concurrent agents sharing a worktree

- **Git state alone cannot tell "not started" from "in progress".** A delegating agent's "no live
  children" notification fired with zero commits and a clean tree while its build was still
  running. `branch.py status` lists live processes. On Windows it sees command lines and exe paths
  but not a relative-path build's cwd, so a quiet worktree there still deserves a look.

## On squashing a branch onto master

- **Squash only with `internal/skill/fix-issue/branch.py squash`.** A hand-rolled
  `git reset --soft master` on a branch not based on current master silently reverts every landing
  since the fork (D5 2026-09-29; V15 2026-10-01, -759 lines), and `git rebase ... | tail -1 && next`
  launched a review on a conflicted tree twice (2026-10-10). The script rebases, refuses on a
  conflict or a non-ancestor master, squashes, prints `--stat`, and exits 1 on any failure.
- **A test binary's exit code is main's return mod 256, and heap-audit LEAK lines are not failures.**
  test_cpp_interop prints ~124 `heap-audit: LEAK` reports on master and still exits 0 (legs `new` without
  delete). A failing run that exits 140 means a leg returned N with N % 256 == 140 (396, 908, 7052...);
  grep the candidate returns. T102 2026-10-10 lost a whole retry chasing the leak lines.

## On deciding whether a deferral was correct

- **A deferred item is often two sub-cases with different answers.** A fix agent deferred a
  field-to-field leg saying it needed the SOURCE predicate widened. Testing the plain spelling
  showed it already diagnosed, which looked like proof the reason was wrong - so the deferral got
  called wrong. It was not. The leg was MIXED (plain source into generic destination - closable
  by re-keying the destination alone) plus FULLY GENERIC (both sides substituted - genuinely
  needs the source predicate, because the source gate short-circuits independently). The agent
  was correct-but-incomplete; the correction overcorrected.
- Before overruling a deferral, enumerate the sub-cases and test each. "The plain spelling works"
  proves the machinery exists, not that every spelling reaches it.
- Record the overcorrection in the issue file too. A confident wrong correction in the history is
  worse than the original gap, because the next reader trusts it.

## On calling something a regression

- **Permute the input before declaring master correct.** A branch turned a program that printed
  `106` on master into one printing `206` - an apparently clear regression. But master printed
  `206` for the same program with the two overload declarations SWAPPED: it was never resolving
  by shape, just picking the first-registered symbol. The regression was real, the "previously
  correct" framing was not, and the fix ended up strictly better than master rather than a
  restoration.
- For anything order-, arity-, or declaration-sensitive, run the permuted form on the OLD binary
  before writing "previously correct" into a review or a report.

## On proving a test leg reaches the arm it names

- **A test leg must be proven to reach the arm it names, not just to fail on master.** A
  regression leg was written to pin a specific overload-resolution arm - the multi-candidate
  "take the first slot" fallback in `ResolveInterfaceMethodSlot`. It declared two overloads,
  `lam(function<int(int)>)` and `lam(int, int)`. Those have DIFFERENT arities, so for a
  one-argument call the arity filter left a single candidate and the LONE-SLOT arm ran instead -
  the arm an earlier leg in the same file already covered. The leg did fail on the pre-fix binary,
  so the usual non-vacuity check ("fails on master, passes on the branch") PASSED and hid the
  problem: it failed for the wrong reason. Deleting the gate the leg was written to protect would
  have left the suite green. The correct construction needed two candidates of the SAME arity
  (`lam(function<int(int)>)` and `lam(double)`).
- Why it matters: "fails on master" proves the leg is not vacuous; it does NOT prove the leg tests
  what its comment claims. When a leg is written to pin a SPECIFIC branch of a resolver, the check
  has to be that the branch is reached - e.g. by confirming the discriminator that selects it
  (here, candidate count after the arity filter), or by temporarily reasoning through the filter by
  hand. State the discriminator in the test's comment so the next person can see the leg's
  validity condition.
- **The two `expect_error` forms have DIFFERENT multi-leg semantics; do not carry one file's rule
  over to the other.** The SCOPED-BLOCK form (`expect_error("...") { ... }`) supports many legs in
  one file: each block is armed and checked independently, so a later leg IS self-proving. The
  BARE-SEMICOLON form is the one that stops at the first error, because the expectation covers the
  rest of the enclosing scope. On 2026-08-02 the main session told two fix agents "one reject leg
  per file, a file exits at the first error"; both agents tested it rather than complying, and both
  disproved it for the scoped-block form by mutating each leg separately and watching the file flip
  to exit 1 every time. **The agents were right and the instruction was wrong.** The real rule is
  the mutation test itself: mutate each leg individually and confirm the file fails for that leg.
  That works for both forms and needs no assumption about file semantics.
- **Verify a leg fires the NEW guard, not a pre-existing one.** In an area that already rejects
  several neighbouring shapes, a leg can pass for a reason the diff did not create. One 2026-08-02
  matrix recorded three cells as "already rejected by a pre-existing guard" and one of them was in
  fact ACCEPTED and a live double free - recorded on the safe side without being run.

## On issue files referenced by a commit before it lands

- **An issue path named in a commit message is a promise about HISTORY.** A commit once cited an
  untracked follow-up file as the record of a deferral. `branch.py squash` refuses such a message.
  For a commit made by hand, run `branch.py check-msg <msgfile>` first.

## On the baseline binary a severity claim is measured against

- **Pin the baseline to a binary you verified is the merge-base, in the configuration you name.**
  On 2026-08-02 the main session filed a P1 whose headline was "the compiler SIGSEGVs, exit 139,
  zero output" for `char[2][8] b = default; b[0] = "hello";`. A review re-measured it against a
  verified merge-base Release build: the compiler exits 0, links, and the program RUNS to exit 0
  printing garbage. It is a SILENT MISCOMPILE, not a crash. The 139 came from a stale binary, and
  a stale Debug binary in the same tree asserts with rc 134 - three different "baselines", three
  different severities, one program.
- The false claim had already been committed into a test-file comment, so the record outlived the
  measurement. Before writing an exit code into an issue file or a test comment, confirm the binary
  you measured with: check its mtime against the source, and confirm the commit it was built from.
- **Severity CATEGORY, not just the number, drives triage.** Crash / silent-wrong-value /
  hard-error are ranked differently by this queue, and a wrong category sends the next round after
  the wrong evidence. Here the corrected category was WORSE than the filed one, so the P1 survived
  on its merits - do not assume a correction always demotes.
- Corollary: the same construct can be a crash in one containment and a miscompile in another.
  `u.a[2] = 9` on a `union U { int[4] a; double d; }` really is a compiler SIGSEGV on the same
  master where the plain local miscompiles silently. "It crashes" and "it does not crash" were both
  true of neighbouring spellings, which is exactly why the repro must be quoted verbatim with its
  measurement.

## On a fix that MASKS a pre-existing defect

- **A new rejection can hide a crash rather than fix it; check what the guard is standing in front
  of.** The 2026-08-02 array-storage branch false-rejected every element write into a union array
  field. That same false rejection also suppressed a genuine pre-existing compiler SIGSEGV on
  `u.a[2] = 9`. Removing the false rejection is correct AND re-exposes the crash, so the fix round
  has to carry both. A guard that turns a crash into a hard error looks like progress in the suite
  and is not, if the programs it rejects are correct ones.
- **The mirror: UNBLOCKING compilation moves a program onto runtime paths a rejection was hiding,
  and those paths can be keyed on a spelling your fix just changed.** The generic-closure-element
  lowering fix made a
  lambda literal into a generic-substituted field compile for the first time (it had died in the
  module verifier), and the program promptly ran onto the `=` path's closure OWNERSHIP-transfer
  arm - which tested `TypeName == "__closure_fat_ptr"` and therefore skipped the encoded name. The
  env was freed while the field still pointed at it: wrong value, then SIGSEGV, i.e. a compile-time
  rejection turned into a miscompile. When a fix newly ADMITS a construct, enumerate the ownership,
  destructor and lifetime predicates that construct will now reach, and check each for a
  SPELLING-keyed test that should have been a REPRESENTATION-keyed one. A sibling site getting it
  right (here `EmitOneFieldInit` keyed on `val->getType() == GetClosureFatPtrType()`) is the tell.
- **An axis-at-a-time coverage matrix silently drops CROSSES.** The same round's matrix listed
  "capturing literal" on the operation axis and "fat element" on the type axis, and had no cell
  where both held - fat literals were probed non-capturing, capturing literals only against thin
  destinations where they are rejected before any ownership path runs. The miscompile lived exactly
  in the missing cross. Freezing an accept set per axis is not the same as covering the product;
  before declaring a matrix complete, name the crosses you are NOT taking and say why.

---

# Additions distilled from the retired issue queue (2026-08-08)

Everything below was extracted from `internal/issue/interface-issue-queue.md` when it was
retired. The lessons extend the sections above; the digest at the end is the permanent record
of the landed design records - every "do not retry" in it is a settled decision, measured and
in most cases already attempted and reverted once.

## On issue files and root causes (additions)

- **"The compiler has no way to know X" in an issue file is a claim about the CODEBASE, and it
  is often already false - probe whether the signal exists before designing one.** The
  temp-source unique field stores issue file said the temp-source provenance was missing;
  `MovableTempField` / `FromOwningTempField` already rode the exact spellings, and the only
  blocker was an unrelated gate. Two other records repeat it (the stack-or-global roots record:
  "globals have no `NamedVariable`" was false; the aliased-copy-at-declaration record: the filed
  direction would have false-rejected three correct programs). A filed fix DIRECTION is a
  hypothesis about the code, and it is wrong more often than the filed repro is.
- **Driving a queue's P1 COUNT to zero does not converge; scope the next campaign on the
  SEVERITY MIX.** Two campaigns each fixed six P1s and ended with the count unmoved, because an
  adversarial review in this area reliably splits out neighbouring defects. What converged was
  severity: closed items were silent double frees and zero-output crashes; the replacements were
  narrower and diagnosed. Ask "are there silent wrong values left", not "is the count zero".
- **An LLVM assert/fatal/verifier failure reachable from plain source is P1 whether or not it
  aborts** - a raw verifier dump with no `file(line,col):` prefix is "dies with no usable
  diagnostic", and a LOCATED diagnostic is the floor for such a row even when the underlying
  feature gap stays open.
- **The single largest source of entries in the retired queue was bookkeeping duplicated across
  sites, each copy carrying a different subset of the guards** (interface boxing at four sites,
  overload scoring as three hand-copied probe/replay pairs, generic name resolution with three
  disagreeing key conventions). And every fix in the boxing family was blocked on PLUMBING -
  getting the source `NamedVariable` to the guard - not on guard logic. **Look for the missing
  INPUT before writing a new check.**

## On where a gate has to be installed (repo inventories)

- **A value reaching a DESTINATION has at least nine distinct lowering paths in this codebase,
  and none of them share code.** The code-value-into-data-destination store fix needed nine gate
  sites, the closure-provenance assignment-leg fix
  seven, and each round found more by review, not by reasoning. The standing checklist: the `=`
  operator (`ParseAssignmentExpression` - alone covers local / field / nested field /
  through-pointer / array element / global), the declarator initializer, `return`,
  `EmitOneFieldInit` (brace field init - also the funnel for `new T{...}` and the `<Tag attr=>`
  sugar), `EmitPositionalFixedArrayInit`, `EmitArrayViewInferredInit`,
  `EmitGlobalFixedArrayInit`, `ParseFieldDefaultInitializer` (shared by FIVE default-ctor
  emitters; the union arm of `ParseStructDefinition` reads no field initializers at all), and
  `GenerateDefaultParamOverloads` (a parameter default - the call-site gate structurally cannot
  see it, because the wrapper rebuilds the forwarding `NamedVariable` with the DESTINATION's
  TypeName and launders provenance). `??=` used to be a tenth until the `??=`-shared-store-tail
  record routed it through the shared tail.
- **An ARGUMENT-position gate has four doors, and `CreateOverloadedFunctionCall` is only one.**
  `LLVMBackend::CallInterfaceMethod` (virtual dispatch) and `CreateIndirectCall` (a `function<>`
  value, thin and fat arms) lower their own argument lists and enter neither the scorer nor
  `ResolveInterfaceMethodSlot`; a monomorphized generic closure parameter is not
  `IsFunctionPointer` at all, so a gate keyed on that flag alone misses `list<function<>>::add`.
  the shape-mismatched-funcptr-argument record and the pointer-argument-by-value-parameter
  record each shipped a first cut covering only the direct path
  and each had a live SIGSEGV face found by review.
- **Count the registration sites empirically before applying the both-copies rule.**
  `ForwardRefScanner::ScanExternalDeclaration` has no `declaration()` dispatch arm, so a
  bodyless prototype never reaches the pre-pass and a mirrored guard there is dead code
  (the bodyless-prototype fixed-array-return record). The opposite also happened: the
  unresolved-generic-name-opaque-shell record's filed citation named
  one site, and a SECOND ungated copy lived in `ForwardRefScanner::ParseDeclarationSpecifiers` -
  gating the first left the headline repro compiling. Read the dispatch arms; assume neither
  "one site" nor "two copies".
- **An end-of-body deferred check runs only in the named-function path.** `RunNullDerefDataflow`,
  `RunInterfaceReturnDangleCheck`, `RunNullIfaceDispatchCheck` and
  `RunUniqueIfaceFieldStoreCheck` all share this: a flagged store inside a LAMBDA body is never
  settled. Record it as known residue rather than re-deriving it each round.

## On ledgers keyed by `llvm::Value` identity

- **Before keying a ledger on `llvm::Value*` identity, ask whether that value is a shared
  module-level constant.** A named function is ONE `llvm::Function` for every mention in a body,
  and `nullptr` is ONE `ConstantPointerNull` for the whole module. The code-value-evidence
  join-ledger record held its
  launder ledger for a whole function and one `void* v = (void*)ro;` laundered `ro` for every
  later gate in that function; the closure-widen-gate join record created and closed the mirror
  of the same hole
  when `(function<>)nullptr` made an unrelated join's null arm read as user-asserted code.
  Statement scope helps and is not sufficient - `RegisterDataValueCodeCast` had to STRUCTURALLY
  refuse `ConstantPointerNull` and `llvm::Function`. Contrast the temp-unique-field-escape record, where each
  temp-field read is a distinct `ExtractValue` and value identity is safe by construction; that
  difference is the thing to check, not the pattern to copy.
- **A statement-scoped ledger's retire point is `FlushOwnedTemps` at the block-item boundary**,
  which is also where an owning temp's destructor runs - an entry can never outlive the dangle
  it describes. Reuse that boundary rather than inventing a scope.

## On mirror gates and quantifiers

- **Two gates asking opposite questions need OPPOSITE quantifiers, and copying the sibling's
  polarity is a false-rejection generator.** `JoinCarriesCodeValue` (proving CODE) is correct as
  "ANY arm answers yes"; `JoinDeliversDataValue` (proving DATA) must be "EVERY arm proven, at
  least one proven, unproven means fail-open". The closure-widen-gate join record proved it by mutation: flipping
  every-arm to any-arm turned three mixed-arm legs into hard rejections of programs the merge
  base runs correctly.
- **ARM POSITION is its own axis, and `?:` / `??` arms are not symmetric.** A `?:` arm gets an
  explicit `FlushOwnedTempsSince` inside the arm block; the `??` path makes no such call, so its
  fallback-arm temps are never destructed. Measured in the temp-unique-field-escape record: `makeBox().t ?? nullptr`
  dangles (reject) while `p ?? makeBox().t` is never freed (accept - rejecting it would refuse a
  working program). The walk follows `Arms[0]` only; when the leak is fixed the exclusion must
  be deleted in the same change, with a leg pinning `dtors == 0` so it goes red at that moment.

## On diagnostics (additions)

- **A diagnostic's stated mechanism and its REMEDY are factual claims - compile the remedy
  before shipping the message, per destination spelling.** This cost a round at least six times:
  the temp-source unique-field-store fix shipped three messages whose remedies were invalid
  syntax, a closed loop, or an
  abort; the plain-`T*`-parameter escape-fact record inherited a remedy the compiler rejects;
  the code-value-into-data-destination store record had to drop the `(T*)` cast advice for `T[]` and `string` destinations
  because the advice sent the user into a second error; the shape-mismatched-funcptr-argument record hit the identical thing
  with `&` on a VIEW parameter. Freeze the working remedies as VALUE legs, not just as message
  text. A remedy named inside a generic body must be valid at EVERY instantiation
  (the empty-brace-split-by-target-type record names `= default` first for exactly this reason).
- **Never recover a user-facing name from a lowered LLVM artifact.** The array-view
  delete-guard record read a source
  name off an `llvm::GlobalVariable`, which carries LLVM's `.N` uniquifying suffix on collision
  with a runtime symbol - an ordinary `int[3] read;` was reported as `'read.1'`. Take identifier
  text from the AST. Same family: a message may not quote a mangled symbol unless the rendering
  is provably writable source - `Box__Box__i32` and `dictionary__string__int` are
  indistinguishable as strings, so `DisplayNameOfMangledType` returns the raw name with
  `writable = false` and the caller DROPS the advice clause rather than emit a half-demangled
  hybrid (repeated across the pointer-argument-by-value-parameter record, the closure-pointer
  generic-type-argument record, and the generic-closure-element lowering record).
- **A DEFERRED (end-of-compile) diagnostic must carry the FILE it was recorded in, not just
  line/col.** By resolve time `sourceFileName` is the MAIN file again, so
  the plain-`T*`-parameter escape-fact record's first cut blamed the importing file at a line belonging to a
  comment. Record `{file, line, col}` at the site; wrap the reporting scope in RAII, since
  `LogError` throws.
- **At a shared reject site, LEG ORDER decides which wording fires, and reordering is a
  behaviour change.** The temp's-`unique`-field-may-not-escape-the-statement record placed a new leg before the existing type-name leg
  and broke three legs of an existing error file. Place the new leg last and measure exactly
  which cells change wording.

## On the code (additions)

- **`""` / `0` on a newly-recorded field means NOT RECORDED, never "not a pointer" / "not a
  thing".** Established twice: `PointerDepth == 0` and `FuncPtrParam::ResolvedTypeKey == ""`.
  Only source-parse sites fill them; C interop, WinRT and synthesized signatures leave them
  empty and must keep binding. Any consumer reading the empty value as a negative claim is a
  false rejection waiting to happen.
- **When a call site reads a signature or parameter fact, it reads the one `ForwardRefScanner`
  registered - the SCANNER copy is the load-bearing one.** The last-two-funcptr-signature-items record filled only the
  three `MainListener` sites and the fix was a complete no-op for its own repro. A plan that
  says "codegen sites only" for anything the function table holds is wrong.
- **A new per-function field must join `BuilderState`'s snapshot in the same change, exactly as
  a new `TypeAndValue` field must join the `--init` round-trip.** `currentFunctionReturnTV` was
  added beside three snapshotted siblings and never joined them; a monomorphized instantiation
  mid-body then leaked its return shape into the enclosing function (`return 42;` came out as
  `ret ptr bitcast (i8 42 to ptr)`; a struct-value enclosing return was a compiler SIGSEGV).
  Take `createFunctionBlock`'s clear-list as the definition of "per-function state" and check
  each entry against `BuilderState`. That audit found a second, still-open instance:
  `aliasDomain_` / `aliasScopes_` / `viewScopeByOrigin_`, where `NoaliasScopeId` is a vector
  index that a nested emission renumbers.
- **Only `FullBuilderStateScope` is RAII; the other nine `SaveBuilderState()` call sites leak
  their bracket on a `LogError` unwind.** Such fixes belong in the shared struct, not in a
  hand-rolled save at the affected path.
- **Parentheses are a provenance-erasing token in this compiler.** A parenthesized primary is
  rebuilt in `ParsePostfixExpression` from a side channel carrying only type and storage, so
  every provenance flag is dropped - `q.p = (makeBox().t);` defeated a whole gate. Separately,
  `(T*)w` and `(T*)(w)` are DIFFERENT programs: the bare spelling materializes its own
  unledgered load inside `ParseCastExpression`. Probe both spellings; the bare one alone
  certifies dead checks.

## On changing approach vs. patching (additions)

- **When you decide "we cannot implement this, so carve it out", check whether REJECTING the
  carved-out shape was blocked by the same constraint - usually it is not.** Round 1 of
  the brace-list-globals-rejected record exempted `list`/`array`/`dictionary` globals because IMPLEMENTING
  global container construction was out of scope - and thereby preserved the exact filed
  silent-discard bug for those three types. Rejecting needed nothing the struct case lacked.
- **Prove completeness by ENUMERATING two sets and intersecting them, not by sampling.** The
  implied-move pointer guard lived in three copies and three successive rounds each fixed N-1
  of them (each unguarded copy a zero-output compiler SIGSEGV). What ended it: enumerating all
  19 `ConstantAggregateZero::get` sites against all 12 `MovableTempField` readers and showing
  exactly three intersect.

## On tests and measurement (additions)

- **When a fix corrects a TYPE whose wrong value is merely ABI-PERMITTED rather than
  guaranteed, assert the TYPE.** The `ftell`/`fseek` re-bound-to-`long` record's first regression test asserted
  `ftell(f) == 4` and was vacuous - the UCRT happened to zero the upper half.
  `typeof(rawEnd) == "long"` is what discriminates. This is the one documented exception to
  "assert VALUES, never it compiled".
- **An accept leg that passes on both binaries must be mutation-tested against the COMPILER,
  not against master.** Rebuild with the guard's polarity flipped, or the record site deleted,
  and confirm the specific legs go red (the closure-widen-gate join record and the
  boxed-object receiver-identity record both did).
  This is the only non-vacuity evidence available for a frozen accept set, and it names the
  defect the leg exists to prevent.
- **Leak counts and abort codes are functions of CACHE STATE, not just of the diff.**
  `Test/test_move.cb` is 13 leaks / 256 bytes warm and 15 / 304 cold, on pre- AND post-fix
  binaries alike; the recurring 2-leak "bitcode cache changes codegen" alarm was investigated
  and REFUTED - the real variable is the harvested libSystem stub flipping the
  `LC_BUILD_VERSION` sdk stamp (patching those 4 bytes reproduces the whole delta). Quote the
  cache state with every leak number; the `LC_BUILD_VERSION`-sdk-cache-independence record makes pre-2026-08-05 figures
  incomparable with later ones.
- **A runtime discriminator can be a property of the LINK, not of the program.**
  `MallocScribble=1`'s `1431655765` (0x55 fill) shows only in an `ld64.lld`-linked build; a PRE
  binary linked another way shows allocator-reuse values instead. Do not compare the fill
  across differently-linked binaries - re-prove a UAF with destructor counts plus a
  reallocation-aliasing witness. (When it applies, `MallocScribble=1` turns the temp-uniq
  family into a one-bit discriminator.)
- **Refinement of the deferred-diagnostic `expect_error` bullet:** the SCOPED form works for an
  end-of-body deferred check if the block wraps the ENTIRE function - it is a scoped block
  inside the function that closes first. Both spellings are in use
  (`err_unique_field_to_field.cb` wraps whole functions; `err_iface_field_missing.cb` uses
  scoped blocks because the check resolves at end-of-body inside the same hook).
- **The second brace SPELLING, cited so the next reader does not re-derive it:** `CFlat.g4:286`
  `initDeclarator: declarator '{' initializerList? ','? '}'` hangs its list on `initDeclarator`
  where `typeValue.Initializer` is null, so gating on `initializer->initializerList()` alone
  leaves it reproducing. Sprung three times (the brace-list-globals-rejected record, the
  struct-field-default-brace-list record, the non-aggregate-global-brace-list record); fixed
  structurally by `DeclTypeAndValue::BraceInitializer` +
  `FieldDefaultBraceList()`.

## On the differential corpus sweep (additions)

- **Compare PRE and POST in the same cache state (both warmed with `--init-local`).** Caches have
  been build-stamped since 2026-10-21, so a foreign build's entries are no longer replayed. Under
  `CFLAT_CACHE_BUILD_STAMP=0` the old phantom-diff and false-regression hazards come back.
- **Capture rc into a variable BEFORE any command substitution.** `echo "$(basename $f) rc=$?"`
  reads `basename`'s exit code, reported a clean zero, and looked exactly like the answer the
  change wanted (recurred twice: the code-value-evidence join-ledger record and the
  closure-pointer generic-type-argument record, with `grep` at the end
  of a pipe). Same mistake as the `head` pipe, in a new costume.
- **Establish the noise floor by running the PRE binary TWICE before diffing PRE against
  POST.** Every reliable sweep did it (8-10 inherently nondeterministic rows: timings,
  addresses, pids). It doubles as the harness's non-vacuity check and is what lets a residue be
  dismissed honestly rather than assumed.
- **Report the sweep's COMPOSITION, not its file count.** One 447-file sweep broke down as 157
  compile-rejections, 208 `Test/errors/` fixtures (53 producing no binary at all), and roughly
  SIXTY programs that actually ran. The zero-difference conclusion was real and covered far
  less than "447 files" suggests.
- **The cheap detector for a non-crossing corpus is an INSTRUMENTED build that prints a marker
  whenever the new path fires.** A marker count of ~0 means the sweep proved nothing about the
  change, not that the change is safe (the value-keyed-boxing record's marker fired in exactly one file).

## Refinements to earlier bullets

- Refines "When a widely-read type flag changes, audit every guard that READS it": the trigger
  is not only a flag changing VALUE but a field becoming newly NON-NULL or a carve-out becoming
  newly REACHABLE. The simd-slot-splat record's recording of the simd array dimension sprang two such traps in
  one commit, one of which turned a clean hard error into a silent miscompile. Re-audit readers
  under the NEW conditions - a site classified from master's conditions is not audited.
- Refines "Do not reuse a predicate across a change of QUESTION": the mirror case is refusing
  to UNIFY two rules that look identical. The funcptr BIND site legitimately uses a looser
  arity rule than the ARGUMENT sites (`Test/test_program.cb` depends on it); the first attempt
  unified them and broke that test. **Do not unify the two arity rules.**
- Refines "Y is an ORACLE and must be verified": the same applies to reusing an existing HELPER
  as the oracle. `ParameterRetainsArgument` looks like the escape question
  the plain-`T*`-parameter escape-fact record needed; driven through a destructor-count oracle it called a
  local field store, `return n`, recursion and a vararg callee all "retaining" - every one a
  false rejection. Verified, then deliberately not used.
- Refines "A test that pins a PATH in `expect_error` breaks on the other platform": the
  mangled-NAME twin is the same hazard and it FIRED - two unrelated `expect_error` legs broke
  when `MangleTypeArg` changed. Prefix-pin, or pin the source spelling, until
  [[mangled-generic-name-leaks-into-diagnostics]] is fixed.

---

# Landed design records digest (from the retired interface-issue-queue.md)

One entry per landed/ratified record. Each captures the ratified behaviour and any approach
that was tried and must NOT be retried. Roughly chronological; entries are keyed by date and
description rather than by commit hash or branch name. The full records - with the original
branch names and commit hashes, coverage matrices, and verbatim witnesses - survive in git
history of `internal/issue/interface-issue-queue.md` before its 2026-08-08 deletion.

- **The 2026-07-28 session**: `as`/`is` fall-through replaced by `ClassifyCastSource`, a
  positive routing decision - the two fall-through shapes needed OPPOSITE answers (ternary must
  BOX, array must be REJECTED). Filed severity was wrong: `--run` JITs in-process, so the
  PROGRAM's SIGSEGV looked like the compiler's. Fixing named arguments on the interface path
  made call-site and declared-parameter indices diverge, exposing three downstream sites plus a
  false rejection and a `u8 200 -> -56` miscompile.
- **The 2026-07-29 session**: primitive-element array boxing - the mechanism was UNREACHABILITY
  behind a `StructImplementsInterface` early-out; the global/local divergence is purely
  Constant-vs-Instruction (a ConstantExpr bitcast verifies clean and detonates in
  SelectionDAG). `?:`-join interface return: boxing alone is not enough - each arm must be
  LEDGERED and each owning arm's source nulled in its own block. Duplicate-constructor crash:
  the filed "runaway recursion" guess was WRONG; the message's noun is picked by "declares a
  typeSpecifier" - do not "simplify" that back. Closure param widening must REJECT ONLY WHAT IT
  CAN PROVE IS DATA, never key off `isPointerTy()`. The `as`-boxing prerequisite (plumbing the
  source `NamedVariable` into `ParseTypeCheckExpression`) was built and verified
  behaviour-neutral BEFORE any guard was added - do it in that order.
- **Consolidation record (2026-07-30)**: 64 -> 58 issues, merged only where files named a
  shared ROOT and a shared fix vehicle, never a shared symptom; the four "namespace" gaps were
  deliberately NOT merged (registration scope, dispatch, lookup order, parser gap share only
  the word).
- **The return dangle, resolved on the fourth attempt**: never asks REACHABILITY; deferred
  to the end-of-body hook where the CFG is complete, an existential question over the returned
  local's use-list; every unrecognised user ACCEPTS. The null-store knob is `true` (null store
  = ACCEPT evidence) - `false` produced four confirmed false rejections. Rejected alternative,
  do not retry: a source-level "tainted binding" property (a missed assignment site becomes a
  FALSE REJECTION). Widening the extra-user whitelist is the direction that produced the
  earlier false rejections.
- **Generic-interface registration, resolved by record-then-resolve**: recording CANNOT reject,
  so a missed site degrades to no diagnostic. Four earlier shapes must not be retried: reject
  at end-of-compile over every syntactic occurrence (false-rejects uninstantiated template
  bodies); reject at each materialisation site (site enumeration failed twice, each miss a
  SIGSEGV); delete the check (reopens vtable laundering); and any at-site check at all, because
  "in `genericInterfaceInstances`, not in `interfaceTable`" is a legitimately TRANSIENT state.
  The struct-wins tiebreak must allow COEXISTENCE - the suggested "name in both maps" backstop
  `LogError` was deliberately NOT shipped.
- **Namespace key space, layer 1 (the template BASE)**: five ratified behaviour
  changes T1-T5 (bare spelling of a namespaced generic interface no longer reaches outside;
  inner scope wins for bare generic names; a namespaced generic struct no longer vetoes a
  global generic interface; templates nested in a struct now work; use-before-declaration now
  fails). Step 4 (key the struct-wins tie-break on the declaring module) was implemented,
  REVERTED and re-filed - "different module -> interface wins" contradicts ratified
  `Test/test_interface.cb` assertions; it needs a disambiguating spelling or a collision
  diagnostic, not a tie-break.
- **Namespace key space, layers 2, 3 and 4**: the one rule - a name must be
  RESOLVED once where its scope is current and the result RECORDED; never re-derive a scope
  from a key and never re-resolve a spelling downstream. Layer 2 resolves type ARGUMENTS
  through `ResolveTypeArgBaseName` whose accept set is TYPES ONLY; layer 3 resolves a
  substituted name from the ROOT (`forceRoot`), including six field-initializer sites found
  only in review; layer 4 adds `genericFunctionTemplates` to `IsGenericTemplateKey`.
- **The two P1s of 2026-07-31**: `IsProvableNonHeapAddress` is
  one-sided BY CONSTRUCTION - do not widen it. The array-element leg is keyed on GEP SHAPE, not
  on `ElementOwningUnique` (written in exactly one place, matches nothing here). DO NOT RETRY
  rejecting `function<T>*` wholesale - round 2 did, on the false premise that master's support
  was a constant-folding coincidence; the out-parameter has genuine store-through IR and the
  rejection was alias-bypassable. RATIFIED: `Pointer` is set on the function-pointer parser
  branch; `Lambda<T>[]` rejected while `Lambda<T>[N]` WORKS; `unique` on a funcptr/closure
  field rejected. Any `ParseDeclarationSpecifiers` fix touches four sites (direct + alias
  branch, in BOTH copies).
- **Non-heap addresses rejected at call sites, not just store sites**: a GLOBAL
  address is exactly as un-`free()`-able and as provable as a stack address, so
  `IsProvableStackAddress` became `IsProvableNonHeapAddress` in `LLVMBackend`; the check also
  runs on call arguments gated on `IsMove` or `uniqueAutoSink`.
- **Generic-substituted `unique` field ownership, and its destination gate**: STANDING HAZARD - `IsUnique`
  (written) and `IsUniqueTypeArg` (substituted) are two flags while destructor synthesis ORs
  them; any new ownership check written against `IsUnique` alone must be checked against
  `IsUniqueTypeArg`. Fix is `IsOwningUniquePointerField` re-keying the DESTINATION gate in BOTH
  field-store paths.
- **The SOURCE gate re-keyed onto `IsOwningUniquePointerField`**: closes what
  the destination-gate record left open. Ratified: reading a generic `unique` field out of a `move` PARAMETER now
  REJECTS instead of silently double-freeing - do not "fix" it back; `move other.t` is the
  correct spelling. Do NOT reflexively widen `IsUniqueFieldRead`'s GEP-shape test to reach the
  temp/call-result and container-element residues - each needs its own provenance signal, and
  widening over-matches a borrow read through a cast.
- **Separating `function<T>` from `function<T>*`; rejecting `Lambda<T>*`**: the
  scorer compares a three-state indirection SHAPE (`FunctionPointerShapeOf`: array / pointer /
  value); the promotion tier prefers fewer shape mismatches before the old move-score rule.
  `Lambda<T>*` (pointer to a FAT closure) is rejected at the declarator in both funcptr
  branches; thin `function<T>*` is unaffected. The shape marker rides the generated PREFIX
  (`cfuncptrPtr_`), not the tail, where it collided with a trailing pointer parameter.
- **Closure widening gated on the direct call path; interface argument slots
  type-gated**: the gate proves a MISMATCH; it does not require proof of a match. An earlier
  revision gated on "the scorer found no match" - WRONG POLARITY; scorer silence is absence of
  a rule, not proof of incompatibility. Both interface slot-picking arms must share the gate.
- **The fixed-array shape on the decl-init path**: TWO RATIFIED LANGUAGE
  DECISIONS, do not "fix" back - (1) `auto x = <fixed array>` deduces the VIEW `T[]`, a
  borrow, because `auto` introduces no storage; (2) `T[N] b = a;` IS a copy, lowered as a
  memcpy. The interface symptom was fixed by the DEDUCTION, not by widening the boxing guard
  (considered and rejected). The copy branch only INTERCEPTS an array-shaped source. On a fixed
  array the element's pointer-ness lives on `Pointer`, not `ElemPointer`. Whole fixed-array
  ASSIGNMENT is rejected; pointer-element `auto` is rejected rather than implemented.
- **Boxing keyed on the VALUE; the `??` join boxed per arm**:
  `RetireOwningSourceOfBoxedValue` is keyed on VALUE identity; widening `SoleCastOperandOf` to
  see through parentheses was explicitly REJECTED (a syntactic walk closes one spelling and the
  next binding-eraser reopens it). RATIFIED: the paren and `as`-through-paren spellings now
  MOVE their source. DO NOT RETRY a per-arm ownership transfer for the `?:` join -
  implemented, measured, reverted, and independently re-measured: it trades a double free for a
  use-after-null, and is unfixable IN PRINCIPLE because the consume-vs-borrow fact lives on the
  DESTINATION (a join into a plain interface local is a borrow by design).
- **`??` joins in RETURN and CALL-ARGUMENT position**: the
  return site reroutes through `UpcastPointerJoinToInterface` with
  `transferArmOwnership`/`armNotOwned` THREADED (dropping them silently regresses the working
  `?:` leg). For the ARGUMENT half there is no upcast site to reroute; failure is at SCORING.
  Do not retry the bare TypeName stamp: `IsTypeMatch` ignores `Pointer`, so a by-value class
  parameter scored a perfect match on a `Circle*`. The reviewer's suggested INVERSION ("bail
  unless every candidate is an interface") was evaluated and REJECTED. The pointer bail must be
  plain `param->Pointer`; narrowed to class-pointers it silently STOLE `f(void*)` / `f(char*)`
  / `f(int*)` calls.
- **Callee-side escape fact for the plain `T*` parameter
  (RATIFIED)**: `ParameterProvablyRetainsArgument` proves an escape only from a store whose
  destination outlives the call (global, caller-supplied memory incl. `this`, or a deref of
  either); UNKNOWN = ACCEPT is stated policy, and the walk is deliberately path-INSENSITIVE
  (three contrived correct programs now reject, accepted as the trade). Do NOT reuse
  `ParameterRetainsArgument` as the oracle (four measured false rejections).
  Record-then-resolve with `{callee, argIndex, name, access, FILE, line, col}`; one diagnostic
  per compile because `LogError` throws.
- **ONE borrow predicate for all five persist sites (RATIFIED)**:
  `SourceIsDanglingAliasBorrow` (`IsAlias || IsAliasBorrow`, minus `string`/closure/POD) is the
  single question at all five persist sites. A source-only rule must NOT be applied blindly: a
  by-reference lambda capture is also `IsAliasBorrow` and consuming it is CORRECT, so the two
  ADOPTING sites additionally require `BorrowAdoptionIsUnsound` (borrow lives in its own
  alloca/global slot).
- **Two distinct STACK-or-GLOBAL roots proved different (RATIFIED)**:
  `ProvablyDifferentObjects` strips the GEP chain and answers true only when both roots are
  DISTINCT `AllocaInst`/`GlobalVariable` - keyed on root KIND, never on `Value*` inequality.
  The issue file's preferred step 1 (give a global receiver a `CallerName`) was tried and
  REJECTED: the empty `CallerName` is load-bearing at several "this is a call result" checks
  and a dozen diagnostics.
- **The copy of an owning local aliased at its DECLARATION (RATIFIED)**:
  records `BorrowsOwningLocal` + `OwningLocalOrigin` + source slot at the declaration, decided
  by STORAGE IDENTITY not spelling; deliberately NOT `IsBorrowed` (~30 readers). The filed
  direction - arm it on the `alias` spelling - was measured and MUST NOT be retried: it
  false-rejects three programs master frees correctly, each with a LEAKING remedy. The proof
  retires at BOTH ends (`OwningLocalCopyStillAliases`); checking only the copy's own rebind
  false-rejected a correct program.
- **The four ownership facts a plain pointer COPY drops (RATIFIED)**:
  unique-field store (a store-side re-ask), container-element borrow (retires COPY-END ONLY,
  deliberately), `move` (destination-agnostic guard in `ParseMoveExpression`), and `?:`/`??`
  JOIN (`JoinKeepsOwner`, BOTH-ARMS rule, null literal arm neutral, MIXED join accepted).
  Reusing `InheritedKeepsOwner` for the join fact was tried and MUST NOT be retried -
  `MarkPointerRebound` also sets it on an implied-move store, which false-rejects a correct
  program. The arm proof records each arm's SLOT and re-asks it; recording only the NAME
  false-rejected seven correct programs.
- **A join arm PROVABLY parked at null is neutral (RATIFIED)**:
  `JoinArmIsProvablyNull` (null literal, or a load off a non-escaping alloca whose every store
  parks null, depth 3); its three refusals - no store, escaping slot, any non-null store - are
  the guard, and widening any to "could not tell" reopens the false-rejection direction. The
  boxed ledger needed a THIRD state (`SourceProvablyNull`), not a flipped bool; a PROVEN `move`
  on the surviving arm drops the whole fact.
- **2026-08-02 - one TYPE IDENTITY for overloads; the four sites a funcptr signature is read
  from**: `int` and `i32` are ONE overload, so declaring both is a redefinition error; canon
  lives only in `CanonicalPrimitiveSpelling`. Duplicate detection discriminates on source LINE
  and deliberately not on file (`currentSourceFilePath_` is unstable across LSP re-analysis).
  Do not unify the bind-site arity rule with the argument-site one. Do not trust a "this path
  is closed" claim that names a PATH rather than a SITE - all four sites read the signature
  independently.
- **Temp-source `unique` field stores; the implied-move guard in THREE copies**:
  the guard is required at the assignment, decl-init AND return paths; each unguarded copy is a
  zero-output compiler SIGSEGV, and three rounds each fixed N-1. Completeness was proved by
  enumerating all 19 `ConstantAggregateZero::get` sites against all 12 `MovableTempField`
  readers. `interface-field-self-assign-false-positive` was ATTEMPTED AND REVERTED - three
  discriminators must not be retried: variable NAMES, the interface locals' STORAGE, and a bare
  LLVM `Value` compare of the field address (each fat access re-loads, so even a true
  self-assign yields two distinct `LoadInst`s). Splitting the two-owner message on
  `MovableTempField` does not work; the discriminator is `OwningTempParent`.
- **Null interface access rejected at COMPILE TIME; runtime guard
  REJECTED**: RATIFIED BY THE MAINTAINER - reject as far as is provable, NO per-dispatch
  runtime null-vtable check, in debug builds or otherwise; `?.` is the language's answer. Zero
  codegen change, proved by byte-identical `--out-lli`. Rejection requires all three of: named
  local's own frame slot with plain `.`, address never leaves the frame, last write in the
  ACCESS'S OWN BASIC BLOCK is a whole-slot null store. Anyone widening the field axis must
  carry `Primary`'s defining `LoadInst` and require same-block - widening the anchor is a false
  rejection.
- **The array-view delete guard tracks the DECLARATION ONLY**:
  `ViewOfFixedArrayStorage` is set at the declaration only and ANY later plain `=` clears it
  permanently. Do not re-propose recomputing on reassignment (walk-order, not flow-sensitive -
  it false-rejected a correct program) and do not attempt full flow-sensitivity. Safe because
  `int[]*` is not a legal type, so `=` is the only rebind path. Cost accepted: one true
  positive stays accepted (`reassignHeapToStackNotDiagnosed`).
- **The thin `function<>` accept set; signature-aware binding**:
  the thin data-pointer hole is a LOWERING bug, not a scorer bug - the scorer's pointer clause
  STAYS permissive on purpose. The comparison is TYPE-CLASS level (`FuncPtrTypeClass`: i/f/p/v,
  0 = unknown), never SPELLING-level: a name-equality comparison was tried and hard-errored on
  six programs master runs correctly, and a corpus sweep structurally cannot see it.
  Signatures compare only at EQUAL indirection shape. A class-mismatched signature errors ONLY
  when no same-arity sibling can absorb the call.
- **The `CallerName` re-resolve only fires on a NAMED FUNCTION**: one
  condition, `llvm::isa<llvm::Function>(val)`, mirroring the two sibling re-resolve sites.
  Clearing `CallerName` on call results was NOT taken (it feeds `ScoreMoveAgreement`, the bond
  ledger and move tracking). A re-resolve test needs TWO OVERLOADS of the name to escape the
  single-overload early return.
- **`if const` leaf emission gated on insert-block LIVENESS**:
  `IsInsertBlockLive()` (non-null AND unterminated) replaces a non-null test; nothing clears
  the insert point at end-of-function, so at declaration scope the builder points at the
  previous function's terminated block. One predicate at the single leaf site covers all four
  `DecideIfConstCondition` callers; the tempting one-line "clear the insert point at
  end-of-function" is recorded as the wrong first move
  ([[insert-block-liveness-not-audited-repo-wide]]).
- **Brace-list globals rejected, both scopes and both brace spellings
  (RATIFIED)**: rejects a non-empty brace list on a struct/union/class/container global in
  BOTH spellings (`= {...}` and bare `{...}`, which live on different grammar nodes); bare
  NAMED local brace-init now works like the `=` form. Reject rather than implement: a global's
  initializer must be an LLVM `Constant` and neither the field-init nor the container path has
  a global counterpart. The round-1 container carve-out was wrong and was reverted. Ride-along:
  a primitive local with a value brace list now rejects (PRE read stack garbage); empty
  bare-brace zero-inits.
- **A brace initializer on a POINTER target rejected at four of five call
  sites (RATIFIED)**: four `EmitFieldInitializer` callers were broken (local declarator,
  fixed-array seed, default-parameter wrapper, `new T{...}` via generic substitution). The
  fifth - the named-argument site - was audited and found CORRECT; a first cut rejected there
  and removed a working feature. The tell: broken sites return packed FIELD BYTES (`0x1`,
  `0x900000001`), the correct one returns an ADDRESS. Rejection is role-named via
  `LogPointerBraceInitReject` so a test can prove which site fired; `int[] v = {1,2,3}` is
  `IsArrayView + Pointer`, so a bare `Pointer` test one branch earlier false-rejects it. Its
  `S*[N] a = {}` zero-init row is SUPERSEDED by the later empty-brace record.
- **Every unsized multi-dimensional bracket form REJECTED (RATIFIED)**: root
  cause is a dropped BRACKET (the grammar folds all pairs into one context, so empty pairs are
  invisible), not a dropped stride. The filed direction - carry `ConstInnerDimensions` on the
  view - cannot work and was NOT taken: a `T[][]` parameter has a per-call extent and a
  return/field/global has none; it fixes 2 of 11 miscompiling cells. One predicate at six
  sites. TWO working shapes are deliberately removed (`int[][] v = new int[10]`, and a 1-D
  array through an `int[][]` parameter) - they worked only because the bracket was dropped.
- **Empty `{}` split by TARGET TYPE (RATIFIED)**: `{}` yields a NULL
  `initializerList()`, so gates written on the list missed it. A NON-pointer `{}` seeds; a
  POINTER `{}` is REJECTED on an AMBIGUITY argument (null vs pointer-to-empty), which REVERSES
  the pointer-target brace-initializer record's ratified `S*[N] a = {}` zero-init row. Intended collateral, ruled on by
  the maintainer: a generic body's validity can now depend on its type argument (`T x = {}`
  with `T=S*` hard-errors); the rejection STAYS, since `T x = default;` works at every
  instantiation. `IsArrayView` is the ONLY exemption; a first cut also exempted `IsSimd` and
  stored a whole vector into an 8-byte pointer slot, aborting the compiler.
- **`ftell`/`fseek` re-bound to C's `long` (RATIFIED)**: Windows/LLP64-only
  defect; all three decl sites now say `long`. The fix is invisible in observed VALUES, so the
  test asserts `typeof(rawEnd) == "long"`. Standing notes: declaring the same extern twice
  with DIFFERENT types compiles clean and silently keeps the first (winner is import order),
  and `File` is capped at 2 GB on every platform.
- **A pure-rename `using` alias folded at MONOMORPHIZATION (RATIFIED)**:
  `list<MyInt>` and `list<int>` are ONE instantiation. The alias set is PRE-REGISTERED ahead of
  BOTH passes into a dedicated `manglingAliases_` map - a walk-populated map cannot work
  (`ScanGenericTypeUses` mangles before `ScanExternalDeclaration` sees the first `using`), and
  `typeAliases` is deliberately not consulted. `if const` arms and function bodies are
  deliberately NOT swept (`core/os.posix.cb` binds `win_size` to two widths). The new map is in
  the `--init` round-trip. PURE RENAMES only. Ratified tightening: `f(list<MyInt>)` +
  `f(list<int>)` now collides as a redefinition.
- **The last two funcptr-signature items (RATIFIED)**: the "make
  `FuncPtrParam.TypeName` qualified" direction was WRONG (that string feeds
  `BuildEncodedClosureName` and both passes must agree byte-for-byte); the resolved key went
  into SEPARATE fields and no mangled name moved. Narrowing is MEMBERSHIP-ONLY, and the
  ABI-canon hop must stay inside it or `Box<int>` vs `Box<i32>` false-rejects again. Inside a
  namespace, a bare spelling the walk could not qualify records NOTHING. The SCANNER copy is
  load-bearing. The `void*` gate keys on the ARGUMENT being code at
  `FunctionPointerShapeOf == 0` - a first cut keyed on "carries function evidence" and rejected
  `function<T>*` / `function<T>[N]` into `void*`, which are plain DATA pointers. Ratified:
  passing a `function<>`/`Lambda<>` VALUE to `void*` is an error.
- **A `simd<T,N>` slot that is NOT a vector no longer takes the splat
  (RATIFIED)**: "is `simd<T,N>*` supported?" is answered YES on measured evidence - answering
  NO (as `internal/simd-type.md` and a zero-hit grep suggested) would have false-rejected
  working parameter/global/field code. The decl-init splat is gated on the SLOT
  (`isa_and_nonnull<FixedVectorType>`), a ROUTING predicate not a rejection;
  `RecordSimdPointerAndDims` is shared by BOTH `ParseDeclarationSpecifiers` copies. Ratified:
  `simd<T,N>[N]` is real storage and `a[i]` is an ELEMENT (struct layout changes, `sizeof`
  16 -> 32); a scalar assigned into vector storage SPLATS every lane; a `simd<T,N>[N]` return
  is rejected like any by-value fixed-array return; `srcIsUnsigned` threads at all THREE splat
  sites.
- **A code VALUE no longer converts to ANY data
  parameter (2026-08-03)**: the gate is on the ARGUMENT being code (`ArgumentIsCodeValue`) and covers every
  data parameter the branch reaches, plus the implicit `char*`->`string` coercion. The oracle
  had two holes: variadic candidates are taken with NO per-argument scoring, so the gate is
  repeated in the variadic short-circuit over DECLARED parameters only; and
  `ParameterAcceptsCodeValue` must MIRROR the argument side's code shapes and must NOT be
  spelled from `IsEncodedClosureType` alone - that omits the literal `__closure_fat_ptr` a
  monomorphized generic parameter carries, which false-rejected a correct generic with a
  self-refuting message.
- **Name the guarding `if const` in the zero-implementor
  rebox error (2026-08-04)**: the conversion stays a HARD ERROR and the message names the class and the
  guarding arm chain; making it legal was considered and REJECTED (turns a compile error into a
  null-vtable segfault). Must not be retried: propagating uncertainty up the interface
  inheritance chain (tried and reverted); blaming classes under a generic TEMPLATE body
  (suppression only); using the last-component fallback of a qualified base spelling for BLAME
  (fabricated an implements-claim against an unrelated same-named interface). Twice-proven rule
  of thumb: over-broad candidate sets are SAFE for suppression and FABRICATE CLAIMS for blame.
  The registry is diagnostic-only and never serialized.
- **A temp's `unique` field may not escape the
  statement (2026-08-04)**: `IsOwningTempUniqueFieldEscape` at FIVE persist sites; `OwningTempParent` is the
  load-bearing half of the polarity (`FromOwningTempField` alone is also set for a BORROWED
  element - a gate keyed on it alone false-rejects correct code). The interface decl-init
  branch was missed on the first pass (its own ELSE), and PARENTHESES defeated the whole gate -
  fixed by widening the paren side channel, not the gate. Global scope is excluded on purpose
  so the truer pre-existing diagnostic survives. New leg sits AFTER the existing type-name leg.
- **A code VALUE no longer converts to a data pointer at a
  store (2026-08-04)**: nine gate sites along two axes read one shared destination-side predicate
  `CodeValueIntoDataDestination`. RATIFIED: `void* v = w;` is an error, agreeing with the
  `void*` PARAMETER rule. Do NOT retry the claim that three sites are "the whole set"
  (field/element/nested/global stores reach them only through the `=` OPERATOR; brace init,
  field default and parameter default are four more spellings); do NOT reuse the array-VIEW
  element-type derivation on the FIXED path (it silently disarms the guard for every `T*[N]`).
  Compound `+=` gets its own wording ("a code address is not an offset").
- **Receiver identity taken from the BOXED OBJECT,
  settled at end of body (2026-08-05)**: resolve each side's fat pointer back to the object its box wraps
  (`ResolveBoxedObjectOfInterfaceField` + `SoleStoreIntoSlot`) and feed the existing
  `ProvablyDifferentObjects`; RECORD at the store, settle at the end-of-body hook. Do NOT retry
  comparing variable NAMES (reverted; two names can denote one object), a bare `Value` compare
  of the field address (false-rejects the true self-assign - each access re-loads the fat
  pointer), or an at-site verdict (a loop can rebind the receiver afterwards).
- **A temp's `unique` field no longer escapes through a cast, a
  join, an array aggregate or a sink parameter (2026-08-05, RATIFIED)**: record-then-resolve keyed by value identity
  (`owningTempUniqueFields_`), read by the one predicate all five persist sites share. Do NOT
  retry "ANY arm answers yes" for `??` - the FALLBACK arm is never freed and rejecting it
  refuses a working program; do NOT gate on `FromOwningTempField` alone; do NOT touch
  `EmitGlobalFixedArrayInit` (a global keeps the truer pre-existing message). 40
  plain-`T*`-parameter cells and 10 `??=` cells left open by decision, not oversight.
- **A `?:` / `??` JOIN no longer erases the code-value
  evidence (2026-08-05)**: `codeValues_` + `codeValueDataCasts_`, read through `ArgumentIsCodeValue` so all
  nine store sites, the argument gate and the return gate are served from one source of truth.
  Do NOT hold the launder ledger for a whole function (round 1 did); do NOT "fix" it by
  reordering `isa<Function>` ahead of the launder check - mutation-tested, it false-rejects
  `c ? (Rec*)ro : n`. Widening was confined to `ArgumentIsCodeValue` and kept OUT of
  `ArgumentIsFunctionPointerish`, which the scorer's accept arm reads. RATIFIED:
  `void* v = c ? w : n;` is an error.
- **A `?:` / `??` JOIN no longer defeats the CLOSURE-WIDEN
  gate (2026-08-05)**: the declared mirror of the code-value-evidence join-ledger record; `dataValues_` + `JoinDeliversDataValue` with
  the OPPOSITE quantifier (every arm proven data, null neutral, unproven = fail-open). Do NOT
  copy `JoinCarriesCodeValue`'s any-arm polarity (mutation-proven to false-reject mixed joins).
  `RegisterDataValueCodeCast` must structurally refuse `ConstantPointerNull` and
  `llvm::Function` - statement scope alone was NOT enough. RATIFIED tightening: a `void*`
  holding a code address, joined, is refused; the remedy is the explicit `(function<...>)value`
  cast, and the message names it.
- **The emitted `LC_BUILD_VERSION` sdk no longer depends
  on cache state (2026-08-05)**: `sdkVer` resolved on BOTH branches, from `<cacheDir>/macsdk/SDKVersion`
  (written by `HarvestMacSystemStub` from `sysctlbyname("kern.osproductversion")`, NOT `xcrun`,
  so self-containment does not regress), trimmed to major.minor. `minos` stays `11.0.0`.
  Standing consequence: leak counts measured before this change are NOT comparable with counts
  after it.
- **A POINTER argument no longer binds a by-value
  parameter (2026-08-05)**: `IsTypeMatch` now refuses `Pointer && !other.Pointer` only - deliberately
  ASYMMETRIC and correct only at its one caller's operand order; `T` into `T*` keeps matching
  (a real capability, an implicit address-of proven from IR). Three doors, not one: the scorer,
  `DiagnoseProvableInterfaceArgMismatch` (virtual dispatch picks by ARITY and never consults
  the scorer; a by-value PRIMITIVE slot needed a second predicate because a primitive pointer
  argument carries an EMPTY TypeName), and `CheckIndirectCallArgShape` in both loops of
  `CreateIndirectCall`. Do NOT retry "the blast radius is zero" - `string*` into by-value
  `string` and a C by-value struct through the C binder both compiled and RAN before. Do NOT
  add a `Pointer` gate to the five `Parameters[0].TypeName == typeName` receiver-lookup sites.
  `Circle**` into `Circle*` deliberately left open
  ([[double-pointer-arg-binds-single-pointer-param]]).
- **Generic instantiation leaked its return TypeAndValue
  into the caller (2026-08-05)**: one-liner - add `TypeAndValue returnTV` to `BuilderState` and save/restore
  it with its three siblings. The filed "P2, nothing silently wrong" severity was wrong: a
  struct-value enclosing return is a compiler SIGSEGV and a `string` / owning-container
  enclosing return is a FALSE REJECTION blaming the user. The alias-scope registry
  (`aliasDomain_`, `aliasScopes_`, `viewScopeByOrigin_`) has the identical defect and was
  deliberately NOT folded in - it changes emitted alias metadata and needs an `-O2`
  verification pass neither suite performs.
- **A closure POINTER as a generic type argument: fat
  rejected, thin supported (2026-08-05)**: `ResolveTypeArgEntry`'s `functionPointerSpecifier` branch was
  dropping the `*` entirely (so `Box<Lambda<T>*>` and `Box<Lambda<T>>` resolved to ONE
  instantiation); three sites fixed, including the `functionTypeAliases` arm re-gated from
  `!hasPointer && !hasArrayView` to `!hasArrayView`, plus `RejectFatEncodedClosurePointerArg`
  at the pointer-suffix funnel. The filed repro had DRIFTED. `ClosureArgSpelling` is
  all-or-nothing about writability: a nested generic in the signature falls back to the raw
  encoded name rather than a hybrid.
- **Chained and nested joins boxed into an interface (2026-08-05)**:
  the filed direction - FLATTEN the chain at the ledger, splicing an inner join's arms into the
  outer entry - was measured WRONG and must not be retried: the inner arms' blocks are not
  predecessors of the outer join point, so the flat phi is invalid IR. What landed is RECURSION
  - box the nested join at its own join point (`CollectPointerJoinArms`,
  `NestedJoinArmsBoxable`, recursive `UpcastPointerJoinToInterface`). Flattening would also
  have silently changed four other ledger consumers, `JoinArmsKeepOwner` most sharply. Every
  cell moves reject -> accept; no accept-set cell changed (an earlier contrary claim is
  retracted as sibling inference).
- **A generic instantiated over a closure type lowers its
  element like the spelling it encodes (2026-08-05)**: the thin encoded closure's `{ i8* }` STRUCT backing
  was DELETED rather than patched at a third and fourth boundary; `GetType` resolves the
  encoded name straight to `BuildThinFnPtrType`. Do NOT re-introduce a wrapper representation.
  The `=` path's closure ownership-transfer arm is re-keyed on the REPRESENTATION
  (`IsFatEncodedClosureType`), not on `TypeName == "__closure_fat_ptr"` - the spelling key
  caused a review-caught miscompile strictly worse than the PRE rejection. One deliberate
  loosening (`Box<function<>>.item = vp` now matches its non-generic control) with the real
  hole filed as [[data-pointer-assigned-to-thin-function-value]].
- **A `sizeof` operand that looks like a generic type
  stays on the TYPE path (2026-08-06)**: `ParseUnaryExpression`'s character whitelist now admits `(`, `)`
  and `,` at generic-bracket depth >= 1 with balanced brackets. The filed framing was NARROWER
  than the truth - `sizeof(Pair<int,float>)` SIGSEGVs with no closure anywhere; the
  discriminator is the CHARACTER. Do NOT retry the obvious repair for the one cost cell
  (`sizeof(a<b,c>d)`): falling back to the expression path when the type lookup fails is
  precisely the fallthrough that reached `CreateCast` with a null `Primary` and SIGSEGVed.
- **A `class` with no user-written constructor
  default-constructs to zero, not `undef` (2026-08-06)**: one token, `Constant::getNullValue` instead of
  `UndefValue::get` at the class synthetic-ctor seed. The filed root cause (struct and class
  take different paths) was WRONG - same path, different seed. Shape 1 (do not register the
  ctor at all) was rejected on measurement: a generic container's own default ctor calls
  `_CNoCtor_CNoCtor__`.
- **The RETURN leg of the closure provenance gate (LANDED)**:
  `CheckClosureReturnProvenance` reuses `ArgumentIsProvablyDataPointer` so "pass" and "return"
  accept sets cannot drift; the THIN return arm had the identical hole and was not named in
  the issue file. Ratified tightening: a data-TYPED pointer provably holding a code address,
  returned as a closure, now hard-errors - matching the argument site, `(function<...>)value`
  escape hatch intact.
- **A struct FIELD's own `= { ... }` default brace list is
  applied, not discarded (2026-08-06)**: the issue file named `GenerateDefaultValue`, which is never
  reached; the five default-ctor emitters ask only `assignmentExpression()` / `Default()` and
  the grammar's third `initializer` alternative matched neither. Do NOT gate on
  `initializer->initializerList()` alone - the bare `Inner i { x = 1 }` spelling hangs its
  list on `initDeclarator`; `DeclTypeAndValue::BraceInitializer` + `FieldDefaultBraceList()`
  resolve both spellings. Step 3 (seed with the field type's OWN default ctor result) is what
  makes a PARTIAL list correct rather than merely non-zero.
- **The ASSIGNMENT leg of the closure provenance gate (LANDED)**:
  `CheckThinFnPtrAssignProvenance`, same shared predicate, SEVEN separate lowering paths -
  four of them found by review, not by the first round. The parameter-default gap can only be
  closed at the default-value site: the wrapper rebuilds the forwarding `NamedVariable` with
  the destination's TypeName, laundering provenance before the call-site gate runs.
  Guard-polarity bug caught by `./test.sh`: the new branches were missing the
  `!typeAndValue.Pointer` guard their pre-existing siblings carry, and false-rejected a
  POINTER to a thin slot.
- **The FAT twin of the default-value closure provenance gate (LANDED)**:
  `CheckFatClosureAssignProvenance` is check-only and does NOT widen. Widening was
  deliberately NOT implemented here: a LEGAL fat field default was measured already crashing
  on the PRE binary, so widening would have silently "fixed" a separate pre-existing bug
  without measuring its blast radius. Closed by the later record widening the field-default
  site to a legal fat closure source.
- **A brace list with values on a NON-AGGREGATE global REJECTED, matching
  local (LANDED)**: the guard was gated on `GetDataStructure(name).StructType != nullptr`, and
  an interface is not in the struct table - but the same hole swallowed primitives, `char*`,
  `function<>` and `simd` too; never an interface bug. The ORACLE (the local path) was
  verified independently on all eight spellings before being matched. No working program
  breaks: every newly-rejected cell already discarded its values. Deliberately not widened:
  empty `{}`, containers, and a container whose `StructType` is null (accept-on-doubt).
- **The FIELD-default site now widens a legal fat closure source (LANDED)**:
  `CheckFatClosureAssignProvenance` runs FIRST (throws on a provable data pointer) and
  `WidenBareOrThinToClosureFat` follows - two calls rather than one, so the existing reject
  wording and its legs stay byte-identical. Measured side effect recorded per the equivalence
  rule: the `(function<...>)` escape hatch's IR is NOT identical - PRE silently dropped the
  asserted address (`ret %D zeroinitializer`), POST emits the real `insertvalue` pair. Filed
  in passing: `S[2] a = default;` skips every field initializer while `new S[2]` runs them.
- **A bodyless PROTOTYPE no longer drops a fixed-array
  return size (2026-08-06)**: a bodyless prototype is not a `functionDefinition` at all (the grammar always
  requires a body), so it registers through `ParseDeclaration` and the definition-path reject
  structurally cannot see it. The guard is deliberately NOT keyed on `external` -
  namespace-scope, statement-scope and plain non-`extern` prototypes all reach the same arm. C
  interop is structurally unreachable (verified from source twice over, not from a passing
  probe): `RegisterCSignatures` calls `CreateFunctionDeclaration` directly, and
  `MapCTypeToTypeAndValueImpl` decays `[` and never writes `ArraySize`. The gate was NOT put
  inside `CreateFunctionDeclaration` - that layer cannot tell a user prototype from an
  internal wrapper registration.
- **An EMPTY brace pair is not an interpolation; a `string` reaching a
  `char*` parameter is diagnosed (LANDED)**: `HasInterpolation` and `ParseFormatString`
  disagreed about what a brace pair means; they are now one function (`ClassifyBrace`). Do NOT
  also move JSON-ish content (matched braces starting with `"` or `\`) to the plain literal
  path - the first cut did and broke `Test/test_reflect.cb::toJson_nested`; JSON-ish keeps
  `BraceKind::Verbatim`. Face 2 was NOT in the variadic guard as the issue file claimed - an
  interpolated argument 0 binds printf's declared `char* fmt` and a variadic candidate is
  taken without per-argument scoring; the guard is keyed on the REPRESENTATION (the named
  `string` struct type), never on `TypeName == "string"`.
- **An unresolved generic name no longer gets an opaque shell
  (LANDED)**: `AnyGenericTypeTemplateNamed`, accept-on-doubt, gating TWO copies -
  `ScanGenericTypeUses::tryPreDeclare` and `ForwardRefScanner::ParseDeclarationSpecifiers`;
  gating only the first leaves the headline repro compiling. The last-dotted-segment clause is
  load-bearing (without it three ratified `err_namespaced_generic_iface_*.cb` messages move)
  and is why the silent-accept face is NOT fully closed
  ([[last-segment-collision-still-shells-unknown-generic]]).
  `gts.scannedGenericStructNamesUncertain` is required and deliberately OUTSIDE the key space
  (an invented key is a false rejection); the shape that needs it is a function SIGNATURE. The
  filed claim about [[incomplete-layout-message-blames-c-interop]] causes was measured FALSE -
  it was a fourth, unlisted funnel.
- **A SELECTED shape-mismatched funcptr argument now rejects instead of
  lowering**: one shared `RejectFuncPtrShapeMismatch` running AFTER candidate selection, so
  multi-arm ranking is untouched. The parameter predicate mirrors the SCORER's
  (`IsFunctionPointer || IsEncodedClosureType`). Do NOT widen the shape-0-parameter face to
  `!= 0` - a shape-1 argument is already caught by `ArgumentIsProvablyDataPointer` with its
  own frozen wording. Do NOT re-derive an argument's shape from its symbol-table entry by
  `CallerName` - tried, and it false-rejected `arr[i]` (`CallerName` names the base array for
  both spellings); the fix is propagating `ConstArraySize` alongside `IsArrayView` in the two
  METHOD call-argument loops.
- **`??=` routed through the shared store tail (LANDED)**: `??=` now
  emits only the null test and branch, rewrites `operatorText` to `"="`, and falls through the
  shared tail (29 return sites via a `finishStore` lambda), so its RHS is a real
  `NamedVariable`. The desugaring `if (x == null) x = rhs;` is the ORACLE, but an UNSOUND one
  for facts that RETIRE a restriction: `ClearVariableBond` and `SetVariableBorrowsOwnedElement`
  take the JOIN under `??=`, deliberately diverging from `=`. `CoalesceRebound` is RETAINED
  and load-bearing. Do NOT derive the RHS owner from `DescribeAssignedSourceOwner(rightNV)`
  alone - it bails unless the RHS binding's storage is an alloca, and a CAST erases that; the
  first cut did and ran memory-unsafe (double free, rc 133).
- **A bare interface local with no initializer, genuinely uninitialised
  (LANDED)**: the discriminator is a whole-function existential fact - this (Base, empty Path)
  location has ZERO stores anywhere in F - reported with its own diagnostic
  (`ReportNullIfaceUninitAccess`), not the existing "last set to null" one, which would be
  false. Two conservatism axes: any-path-store disqualifier, and control-dependence
  containment (`cfg.Cd[accessBlock]` empty) - the latter added after review found the first
  cut REJECTED a guarded access that PRE accepted. Recorded fragility: the check infers "no
  initializer" from the absence of stores, and an interface PARAMETER's slot is structurally
  identical - it survives only because parameter lowering emits an entry store.
- **The borrow-forward policy, narrowed to explicit contracts
  (RATIFIED)**: the filed direction (`IsBorrowed && !BorrowedOrigin.empty()` as a third proof
  in the destination-agnostic move guard) was DISPROVED and must not be retried - it fires on
  `core/hpc/btree.cb::_rebalanceFrom`, which has no available remedy. The ratified policy is
  that the DESTINATION decides: a plain `T*` local does NOT adopt (keeps compiling, stops
  double-freeing), `unique` destinations and `move` RETURNS reject, and a `move` PARAMETER of
  a callee stays LEGAL. The borrow proof retires only via `BorrowProofRetiredByRebind` =
  `ReboundToOwnedValue && ReboundBlock == current block`. Two rejected retirement
  discriminators: bare `PointerRebound` (means "was assigned to", never "now holds an owner" -
  seven shapes became silent double frees) and `srcIsOwnedPtrRhs` carried whole (its syntactic
  `TopLevelMoveExpression` leg fires on the `move` token alone - four more silent double
  frees). Settled rule: **an ownership claim used for a RETIREMENT must be value-identity
  grounded, never syntactic.**
- **An ALL-DEFAULTED constructor is the type's no-arg constructor
  (2026-08-08)**: the filed root cause ("the declaration-site resolution between the user ctor
  and the synthetic no-arg ctor") was a hypothesis; measured, the crash needs no construction
  site at all - the DECLARATION alone kills the compiler, and every construction spelling was
  a red herring. `hasExplicitNoArgCtor` was spelled `!f->parameterTypeList()`, so `C(int x=3)`
  got a synthetic `C()` AND a cutoff-0 default-param wrapper claiming the same mangled symbol.
  `CreateFunctionDefinition`'s duplicate early return pushes NO function scope, and
  `GenerateDefaultParamOverloads` emitted anyway - so its `CreateBlockBreak(nullptr, true)`
  popped the CALLER's `stackNamedVariable` frame. That is the whole nondeterminism: SIGABRT /
  SIGSEGV / "declared with no enclosing scope" are three faces of one scope-stack underflow,
  and WHICH face appears depends only on what the freed frame held. Three parts landed:
  `AllParametersDefaulted` (grammar-level, `Ellipsis` excluded) widens both
  `hasExplicitNoArgCtor` sites; `ParseConstructorDefinition` takes the field-seeding branch
  instead of self-delegating when it IS the no-arg ctor (delegating would now be infinite
  recursion through its own wrapper); and `OverloadSlotIsDefined` decides BEFORE
  `CreateFunctionDefinition` rather than after. The pre-check is the load-bearing shape: an
  after-the-fact guard cannot work because `DiagnoseDuplicateFunctionBody` THROWS from inside
  the call whenever the two origins carry different lines - which is why the same program was
  a hard error written on two lines and a compiler crash written on one. `originLine == 0`
  (compiler-synthesized) yields silently; a real line is a genuine clash and gets its own
  message. Do NOT reuse the "redefinition ... type spellings" wording here: it is factually
  false when a default argument produced the overlap.
- **Widening WHICH types take an alternative lowering path means the alternative must be
  audited arm-by-arm against the one it displaces (2026-08-08, same commit)**: the
  all-defaulted-ctor fix routed a new population of types onto
  `ParseConstructorDefinition`'s in-line field-seeding branch. That branch honoured only
  brace-list and `= expr` field defaults; the synthesized default constructors it now stands in
  for ALSO default-construct a struct-typed field with no initializer and run
  `GenerateDefaultValue` for `= default`. The gap was a SILENT WRONG VALUE (`nested.v == 0`
  where the synthetic path gives 7), pre-existing for a bare `C() { }` and merely widened by the
  fix - reviews found it, the suite could not, because no in-repo type crossed the cell. Rule:
  when a routing predicate widens, diff the destination path's arms against the source path's
  arms as an enumeration, not by reading the one arm the bug report named. The oracle here is
  `ParseStructDefinition` :271-380; it was verified independently (a no-ctor probe prints
  `nested.v=7 nested.d.w=42` on master) before being copied, per "On the reference you are
  matching". **And the enumeration was STILL short by one arm** - the round-3 review found the
  synthetic path's type-MISMATCH arm (:342-369, narrow a scalar with `CreateCast`,
  default-construct a struct-typed destination) had no counterpart in the in-line branch, which
  silently drops the store instead: `u8 r = 200;` reads 200 with no ctor and 0 with one, and a
  generic `T val = 0;` instantiated at a struct reads 7 versus 0
  ([[inline-noarg-ctor-drops-mismatched-field-default]]). It stayed invisible through a whole
  round because the values people reach for first (`u8 r = 7`, `i16 s = 300`, `float f = 1.5`)
  all survive `Upconvert` unchanged - only a value needing a TRUNCATION crosses the cell. When
  the two paths are "the same arms", enumerate the destination path's arms from the SOURCE, and
  pick probe values that force each conversion the arm exists to perform.
- **`StructFields` is NOT index-parallel with the LLVM struct type for a UNION.** Every union
  member aliases one slot, so `%U = type { [1 x i64] }` has ONE element while `StructFields`
  has one entry per member. A field loop that computes `getTypeAtIndex(fieldIdx)` up front
  therefore indexes out of range on the second member - silent UB in a Release build. The
  pre-existing code was accidentally safe only because it reached `getTypeAtIndex` inside an
  `if (initializer)` that unions rarely satisfy. Bound any such loop by
  `structLLVMType->getNumElements()`.
- **The in-line seeding branch's type-MISMATCH arm, and what the six-site audit found
  (2026-08-09)**: `ParseConstructorDefinition`'s in-line branch now runs the same two arms as
  `ParseStructDefinition:342-369` - struct destination -> forceRoot exact-key `GetFunction` then
  `CreateOverloadedFunctionCall(TypeName, {}, true)` else `getNullValue`; scalar destination ->
  the existing narrowing `LogWarning` plus `CreateCast`. `LogWarning` (not `LogError`) is the
  right call here: it prints and RETURNS, and it already existed on the arm being mirrored.
  The oracle's casts were measured before copying, and one of them is counter-intuitive:
  int -> `bool` is a TRUNC, not `!= 0`, so `bool b = 5;` is `1` and `bool b = 6;` is `0`. The
  accept set was empty by measurement, not by argument: `core/` contains ZERO types with a
  user-written no-arg or all-defaulted constructor (an exhaustive body-scoped scan), and so does
  `example/`; the 454-file `Test/` + `example/` compile-and-run A/B found 39 raw diffs, all 39
  explained (31 = the compiler's own install path quoted inside "imported file not found",
  8 = wall-clock / concurrency counters / pid). The six-site audit's live findings: the CLASS
  synthetic emitter (`:2789`) and `ParseProgramDefinition` (`:2259`) both gate the mismatch on
  `&& destType->isStructTy()` and so have NO scalar arm - a mismatched scalar reaches
  `CreateInsertValue` unconverted and the ctor returns a struct constant whose element type does
  not match the struct type. `int i = 3.7;` reads `3` in a `struct` and `-1717986918` in a
  `class`. Filed as [[class-synthetic-ctor-drops-scalar-narrowing-arm]] and appended to
  [[program-field-no-initializer-skips-default-ctor]] rather than absorbed: their population is
  every type with NO constructor, a strictly larger accept set needing its own sweep.
  One cell is NOT a pure silent-wrong-to-right conversion, and review measured it: a SCALAR
  default on a FIXED-ARRAY field (`u8 a[4] = 200;`) inside a type with a user no-arg /
  all-defaulted ctor used to compile (store dropped, `a[0]` read 0) and now reaches the scalar
  arm's `CreateCast`, whose aggregate guard is a `LogError` - so it is a COMPILE ERROR, exit 1
  ("cannot store a single scalar value into fixed-array storage ..."). That is the convergence
  the fix is for, not a regression: the ctor-less twin already emitted the identical error, so
  post-fix all three spellings behave alike. Nothing in the 454-file sweep declares one. A
  brace-list array default (`u8 a[3] = {1,2,300};`) is a separate pre-existing hole and is
  genuinely unchanged - all zeros in every spelling, both binaries.
- **A lambda's by-value capture is owned by the ENV; the body's unpacked local is a borrow at
  runtime too (2026-08-09)**: the filed direction ("make the capture a real owning COPY at
  capture time") was already DONE and is not the bug - `--no-opt` IR shows
  `_copy_string_string_` at the capture store and a `__closure_cleanup_N` free arm, so the env
  genuinely owns its copy. The defect is that the INVOKER's unpacked local shallow-copied that
  value with its runtime OWNED bit still set, while the compile-time side already declared the
  local a borrow (`IsAliasBorrow`). Two halves, both load-bearing and mutation-proven separately:
  `ClearStringOwnedBit` / `ClearStructOwnedBits` on the unpacked value (fixes the REBIND face -
  `s = "abc"` inside the body freed the env's buffer, a double free with no return anywhere in
  sight), and a `copy` at the return when `NamedVariable::IsClosureValueCapture` is set (fixes
  the RETURN face, and is what makes the result INDEPENDENT rather than merely non-owning).
  Clearing the bit alone was measured and is NOT enough: it turns the abort into a SILENT WRONG
  VALUE wherever the env dies first (a closure local inside the returning function, a nested
  inner closure) - a crash traded for an empty string, the worse severity category. The
  discriminator that hid the whole thing is `llvm::isa<AllocaInst>(returnNV.Storage)` in
  `clearReturnedStringBorrowBit`'s `returnIsWholeLocal`: a capture's unpacked local IS an alloca,
  so it read as a movable whole-local. The same misread was already patched once for the borrow
  string PARAMETER (`IsBorrowStringParamStorage`) - a third instance should become a predicate,
  not a fourth disjunct. Sibling scope, measured not assumed: `list<T>` / `dictionary<K,V>`
  captured and returned are REJECTED by `SourceIsDanglingAliasBorrow` and never reach this path;
  a capturing lambda can never be thin (`function<T>` hard-errors), so there is exactly ONE
  capture-unpack site and one `EmitReturnExpression`. The `__closure_fat_ptr` carve-out twin
  (capture a closure, return it - rc 138/139) fell out of the same return arm via
  `IsOwningValueType`. Accepted trade, filed as
  [[rebound-lambda-capture-leaks-its-new-value]]: rebinding the capture inside the body now
  LEAKS the new value where it used to double-free it. Review caught the arm the fix did not
  measure: the flag rides through a FIELD read of the capture (`() => box.s`), where the copy
  fires but `clearReturnedStringBorrowBit` was already true (a field read is not a whole-local),
  so the freshly-copied buffer was re-tagged as a borrow and leaked - 64 bytes per call, 6.4 MB
  over a 100k loop, against 0 on the pre binary. An inserted copy must ALWAYS retire the borrow
  classification computed before it; the two arms are computed 300 lines apart and applied in the
  opposite order. The field arm is worth keeping: pre-fix it returned the EMPTY STRING once the
  env died first, so the copy converts a silent wrong value into a correct owned one.
  **The suite cannot see a regression of that retirement.** Verification mutation-tested it:
  with the two retirement lines deleted, `Test/test_function_ptr.cb` still passes 78/78 - the
  field-arm legs assert the VALUE and the buffer DISTINCTNESS, both of which the copy alone
  already provides, so they read as coverage they do not give. The only discriminator is
  `leaks --atExit` (100000 leaks / 6.4 MB on `scratch/rev_p2_sf_loop.cb`, 2 leaks / 32 bytes on
  the test file itself). This is the 2026-08-02 unique-field lesson recurring exactly: rigorous
  value legs beside an ownership change that only a resource count can falsify.

- **The 2026-08-09 indirect owning-source session** (`fix/owncopy`): `dest = src` and
  `T dest = src;` now defer to T for an INDIRECT owning source - `*ap`, `w.b`, `ot.inner.b`,
  `arr[i]` (fixed array AND view), `wp->b`, `wa.arr[i]`, `wa[i].b`, and a file-scope GLOBAL -
  exactly as they already did for a named local: copyable owner COPIES, non-copyable owner MOVES
  by zeroing the source lvalue. 30 measured corpus cells went rc 133 -> rc 0 with correct dtor
  counts. Ratified semantics: TRANSFER, not a `.copy()` rejection - `move w.b` already nulled a
  field lvalue, and the deref-DESTINATION arm already consumed a field SOURCE, so rejecting would
  have contradicted two shipped behaviours and the plan's "`=` is total over T". Only a NAMED
  slot is `MarkVariableMoved`; an indirect lvalue is consumed silently (there is no spelling to
  report a later use of). The global cell was a separate miss inside the same arm:
  `GetGlobalVariableNV` sets no `CallerName`, so the old `!CallerName.empty()` slot test never
  matched a file-scope global - a static local (a module global WITH a name) always worked.
  **Do NOT route `string` through the widened arm.** The first cut did, preempting the dedicated
  `srcBorrowsOwnedString` deep-copy-on-borrow branch in decl-init; every suite stayed green and
  `Test/test_move.cb` still passed 831/831, while `leaks --atExit` on the UNCHANGED master test
  file went 16 leaks/320 bytes -> 17/336. `string` ownership is a RUNTIME owned bit with its own
  machinery; the family here is owning STRUCTS. Two destination-side twins were measured and
  deliberately left out, with issue files: a FIXED-ARRAY element destination is broken for every
  source shape including a named local (its slot is LIVE, so it needs drop-old - the opposite of
  Part 6's container slot, which must not), and `o = *op` with `op == &o` self-consumes to null.
  The container single-index-GEP source/dest gate was NOT widened, per the plan's LOAD-BEARING
  INVARIANT (list `sort`/`_partition` bit-shuffles and dictionary rehash depend on it); decl-init
  from a single-index GEP is excluded for exactly that reason, which is why
  `T tmp = _data[i];` still borrows.

- **The 2026-08-09 fixed-array-element DESTINATION session** (`fix/arrslot`), the destination-side
  twin of the bullet above. `dst[i] = src` on a fixed array of owning structs was a plain bit
  store for every source shape (rc 133 for an lvalue source, a silent leak of the old element for
  a temp/call-result source). The classification is the whole fix: a FIXED-array subscript is a
  **TWO-index GEP over `[N x T]`**, so it is neither `destIsStructField` (2-index over a STRUCT)
  nor `destIsLocalOwningVar` (alloca/global) nor Part 6's SINGLE-index container slot - it needs
  its own accept set (`destIsFixedArrayElem`), and Part 6's gate stayed untouched per the plan's
  LOAD-BEARING INVARIANT. A fixed array's slots are LIVE default-constructed values, so this
  destination DOES drop-old; a container slot must not. That difference is the reason the two
  gates can never be merged, however similar the spelling looks.
- **Zero the SOURCE before destructing the DESTINATION - the ordering IS the self-assign fix.**
  `dst[i] = dst[i]` cannot be ruled out at compile time for a runtime index, and pointer-identity
  guards (`destination != rightNV.Storage`) see two different GEPs / a loaded pointer. Producing
  the value, zeroing the source, and only THEN running the destination dtor makes every aliasing
  spelling degenerate safely: the dtor finds a zeroed slot, frees nothing, and the store puts the
  value back. Measured on `dst[i] = dst[j]` with `i == j` at runtime, `dst[0] = *p` with
  `p == &dst[0]`, `base[0] = v[0]` through a `T[]` view, and `m[1][1] = m[1][1]` - all keep the
  value with zero frees. This is exactly the ordering
  [[self-assign-through-a-pointer-to-the-destination-drops-the-value]] needs: the LOCAL arm's
  dtor -> store -> zero order is what loses the value there, and the element arm shows the cheap
  fix is to reorder rather than to build a same-object proof.
- **An arm that RETURNS EARLY inherits responsibility for every diagnostic downstream of it.**
  Review of this fix found the new element arm gated on `IsOwningValueType(source)` with no
  type-equality check, so `Nest[2] arr; arr[0] = aBox;` (an `ArrElemBox` value into an
  `ArrElemNest` slot) went from a clean master reject to compiling into a mismatched store - the
  arm returned before the cast diagnostic could fire. The drop-old arm did NOT regress, because it
  falls through. Fixed in review by requiring
  `ResolveTypeAlias(src) == ResolveTypeAlias(dest)` (alias-resolved, per the `using` lesson) and
  pinned by an `expect_error("cannot cast an aggregate value")` leg in `err_move.cb`. **When an
  arm ends in `return`, the accept-set corpus must include the ILL-TYPED neighbours, not just the
  well-typed ones** - a positive corpus of 28 same-type cells cannot see a lost rejection. Note
  the whole-LOCAL arm has the same hole (`Nest m; m = n.inner;` compiles on master too); it was
  left alone as pre-existing rather than absorbed.

- **The 2026-08-09 fixed-array BRACE-INIT session** (`fix/bracown`), the decl-init twin of the two
  bullets above. `T[N] dst = { a, b };` bit-copied every owning lvalue element into the slot (rc
  133). The whole fix is one new helper, `ConsumeOwningBraceElementSource`, and one call at the end
  of `EmitPositionalFixedArrayIntoSlot` - which is why BOTH of the emitter's callers (the local
  declarator, for `= {...}` and the bare `{...}` spelling, and `EmitFieldDefaultFixedArrayBrace`)
  were measured independently broken and independently fixed by it. RATIFIED: the brace element is
  CONSTRUCTED, so it takes the CONTAINER-slot decision, **no drop-old** - the emitter zero-fills the
  whole array first, and the freed-once-each dtor counts are the only thing that discriminates a
  transfer from an alias. Otherwise it is the same decision as the two siblings: copyable owner
  COPIES (distinct buffers, sources live), non-copyable MOVES and zeroes the source lvalue, and only
  a NAMED slot is `MarkVariableMoved`. The repeated-source list `{ a, a }` therefore resolves as
  `use of moved variable 'a'` on the second element - that is the answer, not a special case. The
  INDIRECT repeated list `{ w.b, w.b }` is the documented silent half of the same rule: the first
  element consumes, the second stores a null item, rc 0 and leak-clean, with no diagnostic, because
  an indirect lvalue has no spelling to report.
- **A `return`-ing arm needs its ill-typed neighbours in the corpus - and the review has to probe
  them in the ARM'S OWN SPELLING.** The arrslot bullet above learned this for `dst[i] = src`; the
  brace arm shipped with `ResolveTypeAlias(src) == ResolveTypeAlias(dest)` already in place because
  of it, and review confirmed by probe that `Nest[2] arr = { aBox };` still reaches "cannot cast an
  aggregate value" identically on both binaries. The `using` alias and generic-instantiation
  spellings (`BAlias[2] dst = { a };` in both alias directions, `GBox<int>[2] dst = { g };`, and the
  ill-typed `GBox<float>[2] dst = { g };`) were probed as well and are all correct - alias-resolved
  comparison is what buys this, and it is now the third fix in a row where it was load-bearing.
- **A field DEFAULT that names a global owner is a one-shot.** `struct W { Box[2] arr = { gSeed };
  }` consumes `gSeed` at the FIRST default construction; a second `W w2 = default;` gets a null
  element (rc 0, leak-clean; rc 134 before this fix). Memory safety gained, value silently lost -
  recorded on [[implicit-consume-of-a-global-owner-loses-the-value-on-the-second-run]] as the third
  and worst-reading spelling of that defect, because a field default is written once and runs per
  instance, so nothing in the source hints that it is one-shot. It also means a test leg that reads
  such a field default goes VACUOUS the moment a second construction of the type is added to the
  file - `Test/test_move.cb`'s `abri_fielddefault_*` legs depend on being the only one.
- **The by-value owning PARAMETER was the shape the accept-set matrix missed.**
  `void f(UBox p) { UBox[2] d = { p }; }` double-frees (rc 134) while `d[0] = p;` is clean, on BOTH
  binaries - not a regression, but the one source shape a 30-cell corpus of locals, fields, derefs,
  elements and call results never reached. The two halves disagree: the arm consumes the parameter,
  the pre-pass that decides a parameter is a CONSUMING parameter does not know the brace-list site,
  so the caller is never told and destructs a resource the callee already freed. Filed as
  [[brace-init-element-consumes-a-by-value-parameter-the-caller-still-owns]]. The general lesson:
  when an ownership arm is added to a new lowering, the corpus must include a source whose OWNER IS
  ANOTHER FRAME - consuming it is only half a transfer.
- **A brace element and an assignment can be the same store and still not be the same path.** Both
  string-element spellings were measured broken and, being one defect, the two issue files were
  merged into [[fixed-array-string-element-store-double-frees]] at the higher severity (the p2
  assign-only file from `fix/arrslot` was deleted). `string` stays excluded from all three arms:
  routing it through `ClassifyOwningAssignSource` is what `fix/owncopy` measured as silently
  leak-adding while every suite stayed green.
- **A call that yields NO llvm::Value must be refused at the CALL, not at each consumer**
  ([[void-closure-call-result-consumed-reads-garbage]], fix/voidcall). `CreateIndirectCall`
  already returned `nullptr` for a void invoker and the result `NamedVariable` already carried
  `TypeName == "void"` - the defect was entirely downstream, and it wore five different faces on
  the SAME construct: silent garbage (declarator init `r=-16`, `?:` arm, variadic arg, thin
  `function<>` `r=-77135616`), a silently skipped call (`int gr = gg();` at global scope printed
  `gr=0` with the closure never invoked), a dropped argument reported as the false "no overload
  of 'take' matches ... Call arguments (0)", a locationless `Module verification failed: Operand
  is null` (condition position), and a COMPILER SIGSEGV with no output at all (assignment, field
  store, element store, binary operand, call through a closure parameter). Enumerating consumers
  would have needed the nine-site destination checklist plus the four argument doors and still
  left the unenumerated ones silent; gating the producer is ONE site
  (`MainListener_PostfixExpression.cpp`, the sole `CreateIndirectCall` caller in the listener)
  and no consumption position can escape it, because the value never comes into existence.
- **The exemption set for a value-less result is a closed language rule, so name the POSITION
  rather than the site.** `ResultUse { Value, Discard, ReturnOperand }` replaced the old
  `bool discardResult` and rides the same pure single-child passthrough chain
  (`ParseAssignmentExpressionNamed` -> `ParseCastExpression` -> `ParseUnaryExpression` ->
  `ParsePostfixExpression`), which resets to `Value` in every operator context - so
  `return g();` defers to `EmitReturnExpression` while `return g() + 1;` does not. Both
  exemptions are mutation-proven: flipping `ReturnOperand` back to `Value` falsely rejects
  `void f() { return g(); }` (the `rvx_closure_void_crossing` accept leg) AND breaks
  `err_return_void_from_value.cb`'s `rvbClosure` leg by changing its message; flipping either
  `Discard` site to `Value` falsely rejects a for-increment call and a void `=> expr` body.
  The [[return-value-void-mismatch-fails-module-verification]] closure detection in
  `EmitReturnExpression` (`right == nullptr && TypeName == "void"`) is NOT made redundant by
  this - deleting it still breaks the `rvbClosure` leg, because the call site now hands that
  position through untouched.
- **The DIRECT spelling is a different defect and was left alone deliberately.** `int r = f();`
  on a void `f` yields a real void-typed `llvm::Value`, builds its result `NamedVariable` at a
  dozen `lastCallReturnType` sites rather than one, and still fails as `Module verification
  failed: Invalid bitcast` (declarator), `Both operands to a binary operator are not of the same
  type!` (arithmetic) or rc 133 (`auto r = f();`). Measured pre and post, byte-identical. Do not
  read those dumps as the oracle the closure path was converged onto - they are the same
  defect shape in the direct path, and converging them needs its own gate. Filed in review as
  [[direct-void-call-result-consumed-fails-verifier]] (P1: six of eleven positions are
  locationless verifier dumps, `auto r = f();` is rc 133 with no output, and a void INTERFACE
  method through the vtable lands there too).
- **A `ResultUse`/discard thread that rides only the single-child chain stops at a
  parenthesis.** Review of the same fix found `(g());`, `((g()));`, `cond ? g() : h();` and
  `() => (g())` newly rejected - all four compiled and ran on the base. The pre-existing
  return-block gate has the identical hole (`(RbA(1));` is rejected on master), which is what
  makes it one issue rather than a regression class:
  [[discard-position-not-threaded-through-parens-and-ternary]]. When a gate keys on a threaded
  position, probe the WRAPPERS (parens, `?:`, cast) as well as the positions - the wrapper is
  where the thread is dropped, and the accept-set corpus will not show it if every leg is
  spelled without one.
- **A gate keyed on a literal TypeName misses the `using` alias, again.** The same review found
  `using V = void; Lambda<V()> g = ...; int r = g();` still returning garbage (`r=586762112`)
  with the gate in place, because it compared `TypeName == "void"`. Fixed in review by comparing
  `ResolveTypeAlias(TypeName) == "void"`, with `vccAlias` / `vccAliasThin` legs added to
  `err_void_closure_call_consumed.cb`. This is the 2026-08-02 `using Cb = ...` lesson recurring
  verbatim: whenever an acceptance or rejection rule matches a type SPELLING, the alias spelling
  is a required leg of the corpus, not an exotic one.
- **Round 2 of the same fix: the paren half of that thread was closed, the `?:` half was not,
  and the stopping point was the API boundary.** `ParsePrimaryExpression` now carries the
  `ResultUse` and forwards it through `'(' expression ')'` only, with
  `ParsePostfixExpression` handing its own `use` down when the primary IS the whole postfix
  (`childLimit == 1`). That restored `(g());`, `((g()));` and `() => (g())` to the base's rc 0.
  The `?:` arms live behind a different API (`ParseConditionalExpression` /
  `ParseTernaryBranches` / `ParseExpression`, all `TypedValue`, plus the eager constant-context
  fallback and the join ledger), so threading a position into them is four more signatures and a
  semantic decision about what a discarded arm means to the join - the re-enumeration shape, and
  it was stopped rather than forced. **The paren threading also closed the pre-existing
  return-block paren hole** (`(RbA(1));`, rc 1 on the base, rc 0 now). That was shipped only
  after checking SEMANTICS against the plain spelling as oracle, not the exit code: a trace
  counter over both polarities shows `(RbA(a));` behaves identically to `RbA(a);`, i.e. the
  inlined `return` still exits the caller.
- **A mirror predicate needs the alias fix at the same time as its twin.** Review fixed the
  call-site gate to compare `ResolveTypeAlias(TypeName)`; the mirror in `EmitReturnExpression`
  (cd6533c's `right == nullptr && TypeName == "void"`) still compared the literal, so
  `int f(Lambda<V()> g) { return g(); }` under `using V = void;` was a locationless
  `Module verification failed` on the base AND after the review fix. Found by probing the ALIAS
  axis across POSITIONS rather than only at the site that had just been patched. Both are now
  resolved; leg `rvbAliasClosure` in `err_return_void_from_value.cb`, mutation-proven. Note the
  accept side (`void f() { return g(); }` through the alias) passes either way - it works
  because `right` is already null - so only the REJECT leg discriminates that line.
- **The 2026-08-09 pointer-depth mirror**: `TypeAndValue::PointerDepth` (an int, `0` = NOT
  RECORDED, model caps at 2) is the POSITIVE half of the proof the boolean `ElemPointer` could never
  give, and it is what lets the mirror gate refuse a `T*` argument at a `T**` parameter.
  **Do NOT retry the mirror on `!ElemPointer`** - a `T*[N]` slot, an inline `&a` and a generic
  substitution all carry byte-identical `arg{Circle p=1 ep=0}` to the broken call, measured. It is
  written at exactly five producers - both `ParseDeclarationSpecifiers` declarator branches, `&`
  (+1 over an ALREADY-RECORDED depth, never inventing one), `*` (-1), and the pointer-buffer
  subscript (-1) - and rides both `--init` round-trips as `"pd"`. **Every DEPTH-REDUCING producer
  must be found before the gate ships**: the subscript one was missed on the first cut and
  false-rejected `byPtr(buf[0])` over a `T** buf`, a program master runs correctly; the suite was
  green (630/0) with that false rejection in it, and only a hand-written probe caught it. Recording
  depth on `&` also changed OVERLOAD SELECTION, not just post-selection validation: `pdPick(&a)`
  over `{f(T*), f(T**)}` moved from the `T*` body (garbage) to the `T**` one, which closed section
  1 of the residue issue. `IsProvenSinglePointer` (the landed gate's PARAMETER side) was
  deliberately NOT switched to read the new field: params synthesized by C interop and WinRT never
  set it, so requiring it there would silently retire existing rejections.
  **A CLAMPED depth is a FALSE claim, so over the cap record `0`, not the cap**: the first cut
  wrote `min(stars, 2)`, which made a `T*** ppp` declarator claim 2; the `*` producer then stepped
  it down to a positive 1 and HARD-REJECTED `byPP(*ppp)`, a program master runs correctly. The
  whole suite AND the fix's own 30-file corpus were green with that false rejection in them - the
  same shape as the missed subscript producer, caught only by a reviewer probe. Any approximation
  that feeds a POSITIVE proof must degrade to "not recorded", never to a nearby number (frozen as
  the value leg `pd_deref_of_triple_ptr_into_ptrptr_param`).
- **The 2026-08-09 owning-sink SITE lesson (`fix/parmbrace`)**: a callee-side consume arm and the
  caller-side sink inference are TWO halves that must be extended together. `fix/bracown` taught
  the fixed-array brace element to consume its source; the caller half lives in
  `CollectConsumedStoreNames` (`cflat/MainListener.h`), a purely SYNTACTIC scan that fed
  `ApplyOwningSinkInference`, and it only knew three source spellings - an `=` RHS, a decl
  initializer's `assignmentExpression`, and `move <name>`. A brace list is an `initializer` with
  NO `assignmentExpression`, so `void f(UBox p) { UBox[2] d = { p }; }` consumed the parameter in
  the callee and never made it a sink: caller kept `a` live, both freed, rc 134, while the
  assignment spelling `d[0] = p;` was clean. Fix is one small helper - collect the POSITIONAL
  `fieldInit` texts of a brace list, from BOTH `initDeclarator` alternatives (`= { ... }` and the bare
  `d { ... }`, which hangs its list off the declarator). **Whenever a new consuming lowering lands,
  grep `CollectConsumedStoreNames` and ask whether the new source spelling is one of the three it
  recognizes.**
  Two properties made the one-line-per-site fix safe and are worth reusing: (a) the scan is
  deliberately OVER-approximate - marking a sink that the body does not actually consume is sound,
  because 8a's total scope-exit drop frees the callee's copy anyway (proven by the conditional cell:
  `if (c) { UBox[2] d = { p }; }` with `c == 0` now frees in the callee, exactly as the assignment
  oracle already did); and (b) the STRUCTURAL flag `IsConsumeInferredSink` is filtered later by
  `OwningSinkConsumesConcrete`, so a copyable owner stays a borrow with no extra guard here.
  `osk`/`cis` already ride the `--init` round-trip, so no serializer change was needed - cold and
  warm cache measured identical on the repro.
  Named struct brace-init (`Pair s = { b = p };`) is NOT in this family: it already REJECTS with the
  "copying owning value ... into a struct field" diagnostic, and positional struct brace-init does
  not exist. Only the positional form is collected, for that reason.
  Two neighbours were measured broken in BOTH spellings and filed rather than fixed: a field of a
  by-VALUE struct parameter (`{ w.b }`, rc 134 - the explicit `move w.b` already rejects it, the
  implicit stores do not) and lambda parameters, which never reach `ApplyOwningSinkInference` at
  all. **When the oracle spelling fails the same way, the cell is a different bug** - mirroring it
  would have propagated the abort, not fixed it.
  The review found a THIRD such neighbour and filed it: a PARENTHESIZED source `(p)` records the
  text `"(p)"`, misses the parameter-name intersection, and aborts in all FOUR spellings on both
  binaries (`p1/parenthesized-consume-source-defeats-owning-sink-inference.md`). That is the
  over-approximation running the UNSOUND way - over-collecting a name is safe, MISSING one is a
  double free - so any future edit to these collectors must be checked in that direction too.
- **The 2026-08-09 bare-`string` fixed-array element (fix/strelem)**: a `string` element of a
  fixed array is neither a struct field, nor an alloca/global local, nor Part 6's single-index
  container slot, so EVERY dedicated string arm skipped it and the plain aggregate store aliased
  the `{ptr,len}` pair - source and element both carried the owned bit, both freed, rc 133 - while
  an overwrite orphaned the old buffer (16 bytes under `leaks`). Both spellings were broken, and
  both were fixed with the same shape: `ParseAssignmentExpression` grew a `string` twin of the
  element-transfer arm (deep-copy an lvalue source, drop the old element, store, early return), and
  `ConsumeOwningBraceElementSource` replaced its `elemTypeName == "string"` early return with a
  deep-copy-only leg (the slot is CONSTRUCTED, so no drop-old) plus `UnregisterOwnedStringTemp`.
- **Gate a `string` arm on the REPRESENTATION, not the spelling.** The first cut of that arm
  compared `rightNV.TypeAndValue.TypeName == "string"` and silently missed the overwrite-leak
  cell, because an `operator+` temp's `NamedVariable` carries NO `TypeName` at all. The landed gate
  is `right->getType() == StructType::getTypeByName(context, "string")` on the source plus
  `NamedVarIsString(namedVar)` on the DESTINATION - and both halves are load-bearing. The
  destination half is what keeps a user struct that happens to share `%string`'s `{ptr,i32}` shape
  out of the arm; the LLVM named-type identity is what keeps `using S = string;` IN it, since
  `NamedVarIsString` already falls back to `BaseType`'s struct name. Reviewer-measured: a
  same-shaped user struct in its own fixed array is untouched, and both alias spellings
  (`S[2] dst; dst[0] = t;` and `S[2] dst = { t };`) went rc 133 -> rc 0 with distinct buffers.
- **Copy BEFORE dtor for an element store; dtor-before-copy is only safe where a compile-time
  self-assign guard exists.** The whole-local and struct-field oracles destruct the old value
  first because `destination != rightNV.Storage` proves the two are distinct. A fixed-array
  element has a RUNTIME index, so no such proof exists: `dst[i] = dst[i]` would deep-copy a buffer
  the destructor just freed. The landed order is deep-copy, then dtor, then store. Note this is the
  MIRROR of the non-string element arm two blocks above, which moves/zeroes the source first and
  destructs after - same self-assign hazard, opposite resolution, because a move must not be
  undone by the drop-old. Do not "harmonize" the two orders.
- **The container mis-taint under an element access is SIDE-STEPPED, not fixed.** Both the head
  `MarkVariableOwningString` (MainListener_Expressions.cpp:1361) and the tail
  `SetVariableBorrowsOwnedString` refresh (~2656) key on `namedVar.CallerName` with an empty
  `FieldName`, which for `dst[0] = ...` is the ARRAY `dst`, not the element. It is unreachable
  today only because the new arm returns early; measured benign where it does fire (the array
  teardown emits one dtor per element either way, and elem0's GEP folds to the array alloca).
  Deliberately NOT filed as an issue - there is no spelling that observes it - but any future arm
  that FALLS THROUGH to the tail re-arms it.
- **Making an element genuinely own its buffer exposed the next domino: the element READ.**
  `string q = dst[0];` shallow-copies the element's owned `{ptr,len}` into the new local, so both
  free - rc 133 on master for a local-variable or concat-temp source, and rc 0 on master ONLY when
  the element was an alias of something else. Closing the store aliasing turned that accidental
  rc 0 into rc 133 for the field-source spelling. That is the fix being right, not a regression:
  filed in review as [[fixed-array-string-element-read-aliases-the-element]]. When a fix converts
  "the slot never really owned anything" into "the slot owns", re-probe every READ of that slot.

- **`fix/parenmv` - the parenthesized consume source, and where a text peel stops working.**
  Closing the round above: `BareSourceText()` in `MainListener.h` walks down through single-child
  nodes and through the `primaryExpression : '(' expression ')'` alternative, and all five
  name-recording sites in `CollectConsumedStoreNames` / `CollectUnconditionalMovedNames` /
  `CollectPositionalBraceElementNames` now record its result. Descending a single-child chain never
  changes `getText()`, so the peel is text-preserving for everything except real parentheses - which
  is why `(v.f)`, `(v + 1)`, `(f(1))` and the tuple `(a, b)` still fail the intersection, as they
  must. All four consuming spellings, at paren depth 1-3, now match their bare control exactly,
  caller-side `use of moved variable` rejection included.
  The instructive part is what the peel could NOT fix. Three measured cells stay wrong and were
  filed as `p1/parenthesized-operand-loses-named-variable-provenance.md`: `return (p)` of a borrowed
  by-value owning parameter (rc 134 vs rc 0 bare - the caller allocates a second owner and destructs
  it), a CONDITIONAL `move (p)` of a COPYABLE owning parameter (rc 134 vs rc 0), and `UBox o = (x);`
  on an owning LOCAL (rc 139 vs a `use of moved variable` rejection). None runs through these
  collectors; they all lose the operand's `NamedVariable` provenance (`CallerName` and its borrow
  origin) through the parenthesized primary. **A text peel fixes the arms that compare SPELLINGS; it
  can do nothing for the arms that need the resolved variable.** An `EmitReturnExpression` peel was
  written, measured to change nothing observable (`return (localOwner)` was already rc 0 both ways,
  and the borrowed-parameter case is gated off by `IsBorrowedStructParameter` before the name is
  used), and REVERTED rather than shipped unverified.
  Review then found the axis the round had not enumerated: parentheses are not the only TEXT
  WRAPPER the semantic consume arms see through. A redundant same-type cast `(UBox)p` and the
  `as` form `p as UBox` spell `"(UBox)p"` / `"pasUBox"`, match no parameter, and reproduce the
  original rc 134 exactly - identical on both binaries, filed as
  `p1/cast-wrapped-consume-source-defeats-owning-sink-inference.md`. **When a fix normalizes a
  SPELLING before comparing it to a name, enumerate every wrapper that changes the spelling
  without changing the value, not just the one in the issue title.**
- **The 2026-08-09 lambda owning-sink SITE lesson (`fix/lamsink`)**: `ApplyOwningSinkInference` ran
  only on a `FunctionDefinitionContext`, so a LAMBDA literal's parameter list never got it while
  the callee-side consume arms (brace element, bare-brace declarator, slot store, decl init, and
  even an unconditional `move p`) were already shared with functions - callee freed, caller freed,
  rc 133 in all six spellings. This is the same two-halves shape as the `fix/parmbrace` entry
  above, one level out: the callee half was complete and the CALLER half had no door at all.
  The landed shape: inference runs over the lambda's own params against `ctx->lambdaBody()`; the
  result rides the funcptr TYPE as `FuncPtrParam::IsOwningSink` / `IsConsumeInferredSink` (both on
  the `--init` round-trip inside `fpp`, and on the C-header `TvToJson` pair); the indirect call
  site delegates to `ApplyMoveParamTransfer` through a synthesized param list that leaves `IsMove`
  false, so a program with no inferred sink stays bit-identical on the old path. A funcptr bound
  to a NAMED function carries that function's inferred sinks too (`FuncPtrSigOfSymbol` /
  `MakeFuncPtrTypeAndValue`), which is what fixed `function<void(UBox)> f = sinkfn; f(a);`.
  **A declared type cannot SPELL an inferred fact, so it has to be ADOPTED, and adoption has
  doors.** Only ONE was closed - the declarator initializer, next to the pre-existing per-param
  `IsMove` agreement check. The `IsMove` check's own polarity is the wrong model to copy here:
  REJECTING on disagreement would refuse the filed repro, because the LHS spelling can never state
  the flag. Adoption is a UNION that never clears, because over-approximating a sink leaks at worst
  while missing one double-frees. The remaining doors (closure-typed parameter, `return` through a
  declared closure return type, closure-typed struct field, plain `=` rebind) are filed as
  `p1/inferred-owning-sink-is-lost-when-a-closure-crosses-a-declared-boundary.md`; the parameter
  and return doors probably cannot be closed this way at all, since the fact does not travel in the
  closure fat struct.
- **A by-NAME re-lookup of a function symbol returns the FIRST non-method overload, so adopting
  per-parameter facts from it is declaration-order dependent - `GetFunctionForFuncPtr` is the
  shape-matched twin and the only safe source.** The first cut of the above read the initializer's
  sinks with `MakeFuncPtrTypeAndValue(assignmentExpression->getText())`, which walks straight to
  `functionTable.find(name)->second.front()`. With `ov(UBox)` (borrowing) and `ov(VBox)`
  (consuming) declared same-arity, that produced BOTH failure directions from one bug: with the
  consuming overload first, `function<void(UBox)> f = ov; f(a);` became a hard "use of moved
  variable" on a program the base runs correctly, and with the borrowing one first the consuming
  bind silently kept its rc 133 double free. The suite was green and the fix's own 38-file corpus
  was green with both in it - no cell declared two same-arity overloads, so nothing could see it.
  The fix is to adopt from the overload the surrounding code ALREADY resolved and is about to
  call (`FuncPtrSigOfBoundFunction(name, boundFn)` keyed on the returned `llvm::Function*`), which
  makes it structurally impossible for the adopted facts and the called body to disagree. Frozen as
  legs 17-19 of `testLambdaParamOwningSink`, with the two overload pairs declared in OPPOSITE
  orders so neither accept leg can pass by being the first-registered one.

- **`fix/bvfield` - one ruling for six consume arms, and an ORACLE with two holes in it.**
  Consuming a field of a BORROWED by-value struct parameter (`UBox o = w.b;` inside
  `int f(Wrap w)`) zeroed only the callee's bit copy while the caller's `Wrap` still owned and
  freed the same `Res` - rc 133 in every implicit store spelling, while the explicit `move w.b`
  had rejected it since it was written. The fix routes all six `ClassifyOwningAssignSource` consume
  arms - local/global destination, fixed-array element, deref destination, container element slot,
  the brace/array slot emitter, and the decl-initializer - through one
  `RejectConsumeOfBorrowedByValueParamField` placed immediately after the classify and gated on
  `kind == Move`. That gate IS the polarity: a COPYABLE owner classifies Copy and never reaches the
  guard, which is why `OaiCopyWrap`, `OaiPodWrap` and `OaiSWrap` field consumes stayed green with
  no exclusion written for them.
  **Following the issue file's "use the same test the explicit spelling uses" instruction verbatim
  would have shipped that test's own two holes.** Running the oracle against itself first - the
  `internal/skill/fix-issue` oracle caution, applied - found `move w.a.b` (NESTED path) and
  `move (w.b)` (parenthesized) both compiling and double-freeing on the base commit. The nested one
  was a missing INPUT, not a missing check: `TypeAndValue.ParentVariableName` names only the
  IMMEDIATE parent, which on `w.a.b` is the field `a`, so `IsBorrowedStructParameter` was being
  asked about a field name. A new `NamedVariable::FieldPathRoot`, set once at the field-access site
  from the parent's own root, fixed the implicit AND the explicit spelling together. The
  parenthesized one is provenance loss upstream and stays open as a cell of
  `p1/parenthesized-operand-loses-named-variable-provenance.md`.
  **Two more spellings looked like this bug and were proved NOT to be, by a control with a LOCAL
  source.** `return w.b` (rc 133) and `v[0] = w.b` into a `T[]` VIEW (rc 133) both reproduce with
  no parameter anywhere - `Wrap w2; return w2.b;` and `v[0] = w2.b;` abort identically - so neither
  is a borrowed-parameter fault: the return path has no consume arm at all, and the view-element
  destination has none for an INDIRECT source. Filed as
  `p1/return-of-an-owning-struct-field-copies-instead-of-consuming.md` and as a re-measurement that
  promoted `array-view-element-store-orphans-the-old-element` from a p2 LEAK to a p1 double free.
  **The one-line control is what separates "my area" from "the neighbouring bug", and it is cheaper
  than either fixing or excusing the cell.**
  The POINTER-parameter twin (`p2/implicit-consume-of-a-borrowed-parameters-field-has-no-diagnostic`)
  was deliberately left open: `bps_ptrfieldsrc_*` pins it GREEN, so extending the guard there would
  hard-error a program master runs correctly. **"Both spellings want the same single ruling" in an
  issue file is a design preference; when one of them is pinned green, applying it is a maintainer
  decision, not a fix.**

  **Round 2 (review) found the axis the round had not enumerated: SHADOWING, and the defect was in
  the predicate the issue file told the fix to reuse.** `IsBorrowedStructParameter` asked
  `IsFunctionParameter(name)` and then resolved the binding with `GetScopedLocalOrArgument(name)` -
  two lookups that DISAGREE when an inner block declares a local of the parameter's name. The name
  says parameter; the binding is the local, which carries none of the parameter's borrow contract.
  `int f(Wrap w) { { Wrap w; w.b = umk(4); UBox o = w.b; } }` is rc 0 with two allocations and two
  frees on the base commit and became a hard error - a false rejection of a correct program, in the
  most ordinary shape there is. The same defect was ALREADY LIVE in the explicit `move` path it was
  copied from (`scratch/rev_24`), which false-rejects on the base commit too. **Reusing a predicate
  inherits its bugs as well as its answer - the oracle caution applies to the predicate, not only to
  the behaviour.** The fix is the standing rule from "On the code": resolve the name ONCE where the
  scope that gives it meaning is current, and RECORD the answer -
  `NamedVariable::RootIsBorrowedByValueParam`, settled at the field-access site against the resolved
  parent binding, plus a STORAGE-identity check inside `IsBorrowedStructParameter` itself so its
  remaining name-based callers stop being name-only. That second half repaired the pre-existing
  `move` false rejection in the same change.
  Two smaller review findings worth keeping. The reject message advised "or 'alias w' to borrow
  explicitly", and `alias Wrap w` is rc 133 on the base commit - the same double free - so the
  REMEDY WAS A LIE while the rejection it decorated was correct; the clause was dropped from all
  three messages rather than the guard being loosened. And a cosmetic request to name the ELEMENT on
  `w.arr[0]` was attempted, measured (`IsElementAccess` is not set on that source), and REVERTED
  rather than plumbed - the leg was re-pinned to the wording the compiler actually emits. **A
  cosmetic finding that turns out to need new plumbing stops being cheap, and the honest move is to
  pin the real behaviour, not to grow the diff.**
- **The 2026-08-09 direct-void-call lesson (`fix/dvoid`)**: consuming a DIRECT void call's result
  (`int r = f();`, `r = f();`, `s.n = f();`, `printf("%d", f());`, method, interface vtable slot,
  generic instantiation, namespace-qualified, `using V = void` alias) reached the LLVM verifier as
  `void <badref>` with NO source location, and `auto r = f();` aborted the compiler at rc 133 with
  no output at all. The issue file said the result is built at "roughly a dozen `lastCallReturnType`
  sites"; it is, but **all of them are inside ONE function** - `MainListener::ParsePostfixExpression`
  - which has six function-level exits. The landed shape is therefore a rename to
  `ParsePostfixExpressionInner` plus a five-line wrapper that funnels every exit through
  `DiagnoseVoidResultConsumed(ctx, nv, use, subject)`. **Before enumerating N construction sites,
  check whether they already share an enclosing function; a wrapper is one gate, and it cannot be
  half-applied the way N edits can.** The unary operator overload (`void operator!`) is the one
  sibling that exits elsewhere and gets the same helper called explicitly; the binary one has no
  `ResultUse` reaching it at all and is filed as
  `p3/void-binary-operator-overload-result-consumed-fails-verifier.md`.
- **A type NAME is not proof of value-lessness; the LLVM value is.** The first cut of that gate
  keyed on `ResolveTypeAlias(TypeName) == "void" && !Pointer && use == Value`, mirroring the closure
  gate, and broke `core/hpc/btree.cb`: inside `alias V value()` of a generic instantiated at a
  `unique` INTERFACE, the call `valid()` on a **`bool`** method carries a recorded return type of
  `void` while its `Primary` is a genuine `i1`. Two tests went red on a pure false rejection
  (`test_collection_leaks`, `err_moved_out_param_unique_iface`). The gate now also demands
  `Storage == nullptr && (Primary == nullptr || Primary->getType()->isVoidTy())`. The stale
  `lastCallReturnType` underneath is pre-existing and unfixed - the lesson is that a gate reading
  cached type STATE must corroborate it against the value it is about to reject, because that state
  has been observed wrong on a path nobody was looking at.
- **A cast to `void` is a DISCARD position and has to be threaded like one.** `return (void)f();`
  in `Test/test_function_ptr.cb` (an accept leg landed by `fix/retvoid`) went red because
  `ParseCastExpression` parsed its operand at the default `ResultUse::Value`. Fixed by reading the
  destination off the cast's spelling (alias-resolved) and handing the operand `Discard` when it is
  `void`. **The existing accept legs of the PREVIOUS fix in the same area are the cheapest
  false-rejection detector available - run that file first, not last.**
- **When one gate moves upstream of another, the downstream diagnostic's test leg changes wording,
  and that is not weakening it.** `c ? sideEffectOnly() : sideEffectOnly();` used to be caught by
  the ternary join ("ternary branches must produce a value"); the arm is a value position, so the
  call gate now sees it first. `Test/errors/err_ternary_incompatible_types.cb` was updated to the
  new wording with a comment naming why, and the join's own diagnostic was PROVEN still live
  (`c ? (void)f() : (void)f()` still hits it) rather than left to rot as dead code.

- **`fix/strread` - the READ side of the fixed-array `string` element, and where the same shape
  stops being reachable.** With the store side landed (`fix/strelem`), the element genuinely owned
  its buffer, so every READ of one handed a second owner the same `{ptr,len,owned}` pair. Three
  positions were broken and are fixed by one predicate,
  `MainListener::IsFixedArrayStringElementRead` - Storage is a TWO-index GEP over an array type,
  `IsElementAccess` set, and the loaded value is the `%string` NAMED TYPE by identity: the
  declaration initializer (`string q = dst[0];`, a new `else if` beside the field-borrow
  deep-copy), a plain assignment into an existing whole string local/global (`q = dst[0];`,
  deep-copy placed BEFORE the existing drop-old dtor), and `return dst[0];` (deep-copy plus
  `clearReturnedStringBorrowBit = false`, so the caller owns the copy instead of leaking it).
  **The return position is the one that proves a value leg is worth writing**: it was rc 133 AND
  `r=0`, because the frame destroys the array before the caller reads the handed-back pointer.
  A double-free-only symptom would have been invisible to a value assertion.
  **Use `GEPOperator`, not `GetElementPtrInst`, on the READ side.** A constant index off a GLOBAL
  array folds into a ConstantExpr GEP, so the instruction cast misses it - and the global spelling
  is the one that never aborts (a global is never torn down), so it aliased silently with rc 0 and
  only a `.data() !=` leg can see it. The store-side twin uses the instruction cast and is not
  known to be wrong there, but a global destination is worth re-probing if that arm is touched.
  The representation gate earned its keep again: `using S = string; S[2] dst; S q = dst[0];`
  reaches the new arm ONLY because the preceding owning-value arm bails on
  `srcInferredTypeName == typeAndValue.TypeName` (the alias spells a different name) and the new
  arm asks the LLVM type instead. A `TypeName == "string"` gate would have dropped the cell.
  A struct-FIELD array element (`w.arr[0]`) was measured ALREADY correct pre-fix - it carries a
  FieldName, so `srcBorrowsOwnedString` was true and the field deep-copy arm already fired. Its
  legs are coverage, not discriminators, and the test comment says so.
  **Two neighbours reproduce the identical symptom and were filed rather than fixed, each for a
  reason that is about MECHANISM, not effort.** An array VIEW element read (`string[] v;
  string q = v[0];`, rc 133) is a SINGLE-index GEP, indistinguishable in shape from the
  container-internal slot access that Part 6's gate exists to protect - widening the arm there
  would change `list`/`dictionary` element reads. And `for (string s in arr)` (rc 133) never
  builds a `NamedVariable` at all: its fixed-array leg emits GEP/load/store by hand, AND its loop
  variable's `string.dtor` is emitted ONCE in `forRangeResume`, so a per-iteration deep copy would
  trade the double free for an N-1 leak. **When the fix's own predicate cannot reach a cell, say
  which mechanism blocks it - that sentence is the whole fix direction for the follow-up.**
  A raw `new string[n]` element read stays a borrow deliberately: that allocation does not take
  ownership of assigned strings (its own `delete` diagnostic says so), so copying there would
  orphan the slot instead of fixing anything - measured rc 0 with a shared buffer, both binaries.
- **A compiler-emitted zero splat can be hidden from a proof with an IR METADATA witness.** The
  fat-interface sibling of the uninitialized-`unique`-local defect (`unique IThing p;` then
  `p = new Res();` - drop-old released through a garbage vtable, rc 139 at `--no-opt`, silently
  dropped statements at default opt) was fixed by zeroing the `{ vtable, data }` slot at the
  declaration, the same remedy the pointer spelling got. The blocker recorded in the issue file -
  that the store would read as an initialization to `ReportNullIfaceUninitAccess`, whose
  discriminator is "this (Base, empty Path) location has ZERO stores in F" - was resolved WITHOUT
  moving that discriminator: the splat carries `LLVMBackend::kIfaceDeclSplatMD` and
  `StoreWritesInterfaceLoc` answers false for a tagged store, so every null-interface proof sees
  exactly the IR it saw before the splat existed and all 21 legs of
  `Test/errors/err_iface_field_missing.cb` keep their EXACT wording. Metadata beat a per-function
  side set: nothing to clear in `ResetForReanalysis`, nothing to add to the `--init` round-trip.
  The rejected alternative - letting the splat be VISIBLE and checking never-init before the
  null proof - would have converted two crashing shapes (use-before-assign, guarded first assign)
  into diagnostics, but it manufactures a null witness for every such declaration and so can only
  ADD rejections; that is guard-polarity work with its own accept-set, not a ride-along.
- **`fix/retfield` - the RETURN position joins the consume arms, and returning an owning field of
  something that OUTLIVES the frame CONSUMES it, by design.** `return w.b` of an owning field had
  no consume arm at all (rc 133 for a local, a `move` parameter, a nested path, an array element,
  an alias binding, a copyable owner - `copy()` was never called on this path - and under a `move`
  return type, whose two existing guards are keyed on the returned expression being a PARAMETER).
  The arm now takes the same `ClassifyOwningAssignSource` decision the six store arms take, behind
  the same `RejectConsumeOfBorrowedByValueParamField`, which makes `UBox mk(Wrap w){return w.b;}`
  - the last consume spelling of `w.b` that still compiled after `fix/bvfield` - a hard error.
  **RATIFIED, do not "fix" back: a GLOBAL / `static` / through-pointer source is CONSUMED (the
  source lvalue is nulled), so `Wrap gW; UBox f(){return gW.b;}` returns the resource on the first
  call and NULL on the second** (`scratch/rev_08_global_twice.cb`: `first=6 second=-1`;
  `rev_07_static_twice` is the `static` twin). That is silent data loss and it is the correct
  answer here: it mirrors the ratified store-arm transfer semantics of the 2026-08-09
  indirect-owning-source session, where `x = gW.b` already consumed a global. Refusing to consume
  restores the double free; rejecting would contradict `=` being total over T. Pinned by
  `rfld_global_source_nulled` / `rfld_ptr_source_nulled` / `rfldm_global_source_nulled`.
  The `string` sibling is the SILENT face of the same hole (`B b; return b.s;` handed back the
  frame's free()d buffer at rc 0) and takes a DEEP COPY instead, gated on the field path rooting
  at an alloca of this frame - which is what keeps a global, a pointee and an ordinary accessor
  borrowing. **A step-budgeted use-def walk must answer its EXHAUSTION case on the safe side:**
  that walk first returned false ("keep borrowing") on exhaustion with a 16-step budget, which
  silently reinstated the empty-string bug at nesting depth 15 and deeper (review bisected it:
  depth 14 answered `y=1`, depth 15 `y=0` - a path of depth N needs N+1 walk steps); review
  flipped the answer to true ("copy") at a 256-step budget, since a spurious copy costs an
  allocation and a spurious borrow returns freed bytes. Mutation-proven by
  `rfldstr_deep_path_value`, which returns garbage with the old budget and answer.
  **An IMPLICIT self-field read carries no FieldName**: `GetMemberVariable` deliberately omits
  FieldName and OwningStructName, so an admission test asking for a FieldName saw `return this.b;`
  and missed `return b;` in the same method - one consumed, one double-freed. The arm admits by
  GEP SHAPE instead (a two-index struct or array access; a container / view slot is single-index
  and still borrows - **superseded for the VIEW half by `fix/spanown` below, which admits a
  single-index GEP when `nv.IsViewElement` is true; a raw-`T*` CONTAINER slot still borrows**),
  which is how the store arms already admitted it. `this` is always a POINTER
  (`RegisterThisPointer`), so no implicit self-field read can root at a borrowed by-value
  parameter and the reject guard is structurally unreachable from that spelling.
  Side effect worth knowing: shape-based admission also fixed `return (w.b);`, which the
  FieldName test could not see - but the paren equally drops `RootIsBorrowedByValueParam`, so the
  borrowed-by-value-parameter spelling `return (w.b)` inside `f(Wrap w)` stays an UNDIAGNOSED
  double free (rc 133 before and after, `scratch/rf_26_paren_bvparam.cb`). The `string` arm still
  keys on FieldName, so `return (b.s);` is still the empty string. Both stay cells of
  `p1/parenthesized-operand-loses-named-variable-provenance.md`.
- **RATIFIED (`fix/retfield`, round 4): a copyable-IN-NAME container whose `copy()` rejects its
  own instantiation is rejected at the RETURN position exactly as at the STORE position, and
  `move` is the remedy at both. Do not "fix" the return-position error back to a borrow.**
  `list<T>` / `dictionary<K,V>` have a `copy()`, so the return arm classifies Copy and calls it;
  when T owns a `unique` pointer and has no `copy()`, the per-instantiation `compile_error` fires
  and a member accessor `list<UBox> take() { return items; }` stops compiling. That reads like new
  policy and is not: the STORE spelling `list<UBox> x = g.items;` ALREADY hard-errors on the merge
  base with the byte-identical message ("cannot copy this list: its element type owns a 'unique'
  pointer and has no 'copy()'..."), measured as `scratch/r4_03_store_parity.cb` - rc 1 on the merge
  base AND on the branch, while the two return spellings were rc 0 on the merge base. That store
  parity is the whole justification; check it before ruling on any future "the return position got
  stricter" report. The remedy the message names works at BOTH positions and on BOTH binaries
  (`return move items;` and `x = move g.items;` -> `n=1 src=0`, one free), so the accessor is
  rewritten, not lost - and nothing exercised-correct is lost either, because CALLING the old
  accessor was rc 133 on the merge base (the reviewer's `rev3_20_listmember.cb`); only an
  UNCALLED definition used to compile. Pinned by `Test/errors/err_return_noncopyable_list_member*`
  (implicit and `this.` spellings) plus the `dictionary` twin, and by the `rfldc_move_*` value
  legs. The diagnostic is DEFERRED to the `copy()` instantiation and escapes a scoped
  `expect_error` block, so each reject leg needs the BARE file-scope form in its own file.
  The same widening silently repaired the copyable instantiations: a `list<string>` and a
  `list<int>` member accessor were rc 133 on the merge base (both owners freeing one buffer) and
  now return an independent copy with the source live - `rfldc_strlist_*` / `rfldc_intlist_*`.
  Those legs' VALUES were already correct on the merge base; only the process surviving teardown
  discriminates, so the comment says so rather than letting them read as stronger than they are.

- **`fix/spanown` - the `span<T>` get/set noalias fast path is now gated on an element type that
  OWNS NOTHING, and the RETURN position admits a `T[]` VIEW element.** The fast path in
  `MainListener_PostfixExpression.cpp` lowers `s.get(i)` / `s.set(i, v)` to a raw load/store
  through the `_ptr` element GEP, which reaches NONE of the ownership arms: `span<string>.get`
  handed back a second owner (rc 133) and `span<string>.set` of an OWNED TEMP dropped the write
  entirely. The gate is `ArrayViewElementOwnsNothing` on the `_ptr` field - false for
  `IsInterface`, for `Pointer && IsUnique`, and for `IsOwningValueOrClosureType(TypeName)` - so an
  owning element falls through to the real `span<T>` method body. `IsOwningValueType` is
  "`GetOrCreateFullDestructor` != nullptr", i.e. exactly what dtor emission keys on, which is the
  right conservative test here; the cost is that a POD-with-a-plain-dtor element type ALSO loses
  the fast path (measured: 0 `get` calls before, a real call after, same values, same dtor count).
  Only the noalias metadata is lost there, and only for that shape - the HPC path is `double` /
  `i64` / POD and stayed byte-identical (`scratch/rev_h2_getset.cb` at `-O2`: 20 `alias.scope`,
  12 `!noalias`, 8 vector loads on BOTH binaries, the whole `.ll` differing only in the cache-path
  ModuleID). The sibling `s[i]` fast path is deliberately NOT gated: it rewrites the subscript to
  an lvalue index of `_ptr` and lets the normal view-element arms run, so it was already correct
  (`rev_e_bracket.cb`, identical on both binaries).
  **RATIFIED: `return v[0]` out of a `T[]` view CONSUMES the slot, and that is the CONSISTENT
  completion, not new policy.** `ReturnSourceIsIndirectOwningLvalue` now admits a single-index GEP
  when `nv.IsViewElement` is true (never on the GEP shape alone - the whole `T[]` field is also a
  single-index GEP). The justification is decl-init parity, measured on the pre-fix binary:
  `UBox q = v[0];` ALREADY consumed (`srcnull=1`, rc 0) since `fix/viewelem`, while
  `UBox f(UBox[] v) { return v[0]; }` was rc 133 with the slot still live. After the widening the
  two agree (`rev_a_ret_viewelem` / `rev_a2_declinit`). A copyable owner COPIES with the source
  live (`rev_c_copyable`: `distinct=1 srclive=1`, rc 133 -> rc 0), exactly as at the store position.
  **The container is untouched, and the discriminator is the PROVENANCE flag, not the shape.**
  `list.get`'s `return _data[i]` reads a raw `T*`, so `baseWasArrayView` is false, `IsViewElement`
  is false, and the borrow survives: `list<string>.get` still hands back a SHARED buffer, and
  `list<int>`, `dictionary` reads and `list.sort` are byte-identical pre/post (`rev_b_list.cb`,
  and the hand-written raw-`T*` container `rev_b2_rawptr.cb`).
  **Consequence to know before "fixing" it back: `span<T>.get` of a NON-COPYABLE owning element
  GUTS the viewed array slot.** Two `s.get(0)` calls on the same index return the value once and
  a null-item struct the second time (`rev_d_double.cb`: `a=11 srcnull=1`, then `b=-1`), with no
  crash and 0 leaks. That is the only non-double-free answer available - there is no copy for a
  non-copyable owner - and it mirrors both the ratified "getters gut the object" field-return
  semantics and the decl-init behaviour of `v[0]`. `string` does NOT behave this way: it has its
  own deep-copy arm, so `span<string>.get` is repeatable and leaves the source intact
  (`rev_d2_str.cb`: `a=1 b=1 base0=1`). Note the span header comment's "a span never frees `_ptr`"
  is about the BUFFER, not about the elements - reading an owning element still moves it out.
  Known gap left in place, unchanged by this round: a view bound off a BY-VALUE struct parameter
  (`UBox f(Holder h) { UBox[] v = h.arr; return v[0]; }`) does not reach
  `RejectConsumeOfBorrowedByValueParamField` and is rc 133 on BOTH binaries - and the decl-init
  spelling in the same shape is rc 133 on both too, so the two positions still agree. The direct
  spelling `return h.arr[0]` is correctly REJECTED on both. The `IsInterface` and
  `Pointer && IsUnique` arms of the new predicate are defensive: neither `span<IThing>` nor
  `span<unique T*>` compiles today (identical pre-existing errors on both binaries).
- **`fix/wrapprov` - a WRAPPER is not an operator, and the provenance has to travel with the
  value, not with the spelling.** (Closes and deletes BOTH
  `p1/parenthesized-operand-loses-named-variable-provenance.md` and
  `p1/cast-wrapped-consume-source-defeats-owning-sink-inference.md`, referenced by the
  `fix/parenmv`, `fix/bvfield` and `fix/retfield` entries above.) A parenthesized primary returned a raw `llvm::Value*` and a
  redundant same-type cast severed `Storage`, so every ownership arm keyed on the operand's
  `NamedVariable` went blind under `(x)` / `(T)x` / `x as T`: consume arms copied instead of
  moving (rc 134), `RejectConsumeOfBorrowedByValueParamField` stayed silent on programs whose
  bare twins are hard errors, the moved-from marking was skipped (rc 139 instead of "use of moved
  variable"), the owning-sink inference never fired, and `delete (r)` freed twice. ELEVEN measured
  cells, one root cause. The landed shape is three parts, and the split is the lesson: the
  SEMANTIC arms got `AdoptWrapperProvenance` (a curated field copy published through a new
  `lastParenExprNamed` side channel, and restored at the tail of `ParseCastExpression` for a cast
  proven redundant by `IsRedundantCastOfSource`); the SYNTACTIC collectors got a type-aware peel -
  `BareSourceText` now optionally records each peeled cast/`as` TYPE SPELLING, and
  `ApplyOwningSinkInferenceToBody` / `ClassifyValueStructReturns` admit the peeled name only when
  every spelling names the parameter's (or return type's) own type. **A purely syntactic
  cast peel is wrong and a purely semantic thread is insufficient - the scanner cannot resolve the
  operand's type, and the caller-side half of the double free lives entirely in the scanner.**
  **Copying HALF a fact set inverts a diagnostic.** The first cut of `AdoptWrapperProvenance`
  carried `CallerName` and the borrow flags but not `IsOwning`, so `delete (n)` inside
  `void f(move Node* n)` was rejected as "cannot delete borrowed parameter 'n'" - a message that
  is factually false at a site whose parameter is spelled `move`. The guard reads
  `!IsOwning && CallerName is a parameter`; supplying one operand of a conjunction and not the
  other is how a fix manufactures a lie. Ownership state and borrow state are one set - copy them
  together or copy neither. (The pre-fix behaviour there was rc 134, so nothing correct was lost -
  but a wrong diagnostic over a real bug is still the wrong landing.)
  Two smaller findings worth keeping. `return (p)` of a borrowed by-value owning parameter was NOT
  a semantic-arm failure at all: `ClassifyValueStructReturns` compares `expr->getText()` with the
  parameter names to infer an `alias` return, so the paren defeated the INFERENCE and the caller
  allocated a second owner - the callee's IR was byte-identical in both spellings. **When only the
  caller's IR differs, look for a function-level fact derived from the body's TEXT.** And
  `UBox o = (x);` on a local already nulled the source lvalue before the fix (identical IR); only
  the compile-time moved-from MARKING was missing, so its value leg is coverage and its
  discriminator is the `expect_error` leg. Recorded in the leg's own comment rather than left to
  read as a discriminator.
  A THIRD finding, outside the two issues and found in review: the parenthesized-lvalue BaseType
  restore also fixed a silent DATA-LOSS bug that nothing had reported. `(*p) = 9`, `(*p) += 1` and
  `((*p)) = 20` all landed in a temp copy and were no-ops - the write was simply lost, with no
  diagnostic - while `*p = 9` worked. A paren's Storage was already restored; its element type was
  not, and the store arm needs both. Pinned by `plv_*` in `Test/test_basic.cb`, of which THREE
  discriminate on the merge base (`got 1` for all three) and the rest are the accept set, labelled
  as such in the file. **When a wrapper restores an lvalue's address, check that the arms reading
  that address do not also need its TYPE** - a half-restored lvalue silently degrades to a temp
  instead of failing.
  The same restore did NOT reach `(*p)++` / `((*p))++` at the time (incremented value written to a
  temp and dropped); the comment at the `namedVar.Storage = lastParenExprStorage;` site CLAIMED that
  case worked and was corrected rather than the guard loosened. Fixed since by c999e4f3 (pinned by
  `plv_paren_deref_increment`, Test/test_basic.cb); the p2 file is gone.
  Out of scope with reasons. FILED as `p1/alias-spelled-redundant-cast-defeats-owning-sink-inference.md`:
  an ALIAS-SPELLED redundant cast
  (`using UB = UBox; UBox o = (UB)p;`) still double-frees, because the syntactic peel compares
  spellings and the scanner cannot resolve `UB` - the conservative direction (a missed sink), and
  the semantic half already consumes correctly, so only the caller-side rejection is absent.
  `(string)s` and `(string)b.s` take the `operator string` overload branch and were ALREADY a hard
  error on both binaries ("no overload of 'operator string' matches"), so the redundant-cast
  restore at the tail of `ParseCastExpression` is unreachable from them; the `as` spelling is the
  reachable one and is fixed. `(UBox[])v` on an owning view returns through the `IsArrayView`
  early exit, and indexing it is a hard error on both binaries.
- **The 2026-08-10 `??` fallback-arm round** (`fix/coalarm`): a block that does not dominate the
  join is a LEAK SITE, and this repo has four of them. `nullcoal_null` now gets the same
  `FlushOwnedTempsSince` a `?:` arm gets, and the `Arms[0]`-only exclusion in
  `JoinCarriesOwningTempUniqueField` was deleted in the same commit - the two halves are one
  change, because the exclusion existed only because the temp was never destructed. The
  round-1 addendum shape `sink(p ?? makeBox().t)` resolved ITSELF once the exclusion went: the
  measured `?:` twin `sink(c ? makeBox().t : p)` is already rejected by
  `RejectOwningTempUniqueFieldIntoSinkParam` on master, so widening the walk made the `??`
  spelling reject identically - no double-free suppression logic was needed, and the accepted
  `dtors=1` reading was the callee's free with the caller's missing one, not a working transfer.
  `&&` / `||` short-circuit RHS blocks (`falseOR` / `trueAND`) had the SAME root cause and were
  fixed with the same two lines; their result is a bool that borrows nothing, so the arm flush is
  unconditionally correct there. The `?.` guarded chain is the fourth site and was measured
  (`dtors=0` vs `1`) and FILED rather than fixed - it threads through the postfix walker and needs
  one mark/flush per exit edge.
  **The oracle was NOT correct, and checking it was the whole value of Phase A.** `?:` measures
  `dtors=1` but frees INSIDE the arm, which is earlier than the end of the full expression: from
  `--no-opt` IR, `readV(c ? makeBox().t : n)` calls `Box.dtorfull` in `ternary_true` and `readV`
  in `ternary_resume`, i.e. a compiling use-after-free on master. Mirroring the mechanism gave
  `??` the same hole for the consumers the escape guards deliberately accept (a plain-`T*`
  parameter read, a value laundered through a borrowing callee) - filed as
  `p1/join-arm-flush-frees-before-the-join-result-is-used.md` with both spellings' measurements
  and the two candidate fixes. Do not "fix" it by widening the guard on a probe alone: a CAST is
  not a join and does not move the free earlier, so `!IsLedgeredOwningTempUniqueField` is the
  WRONG predicate for "reached through a join".
  The `temp_uniq_accept_coalesce_fallback_arm_not_freed` tripwire did its job exactly as designed
  - it was the only thing that failed the suite - and the leg could not merely be renumbered:
  the shape it pinned is now REJECTED, so it moved to
  `Test/errors/err_coalesce_fallback_arm_escape.cb` and the value legs were rewritten around the
  shapes that stay legal. A new tripwire pinning `dtors == 0` was planted for the `?.` site.
  `Test/test_move.cb` under `leaks --atExit` went 19 leaks / 368 bytes -> 16 / 320.
- **A re-bound alias-borrow LOCAL: suppress the drop-old, retire the classification only where the
  store PROVABLY runs (RATIFIED, 2026-08-10, `fix/aliasres`)**: `Box k = w.get(); k = makeBox(2);`
  destroyed the wrapper's object under `k` (the owning-local reassignment path drop-olds
  unconditionally). Two halves, both load-bearing: `DestinationIsAliasBorrowLocal` skips the drop-old
  at all THREE local-destination arms (the movable-temp-field arm, the owning-value MOVE arm, and the
  generic drop-old - a one-arm fix leaves `k = makeHolder(2).b` and `k = s` still aborting), and
  `RetireAliasBorrowOnRebind` clears `IsAliasBorrow` so the local's scope-exit destructor comes back
  for the value it now owns. **Retiring UNCONDITIONALLY was measured wrong and must not be retried**:
  under `if (c) { k = makeBox(2); }` the not-taken path is CORRECT on master, and an unconditional
  retire destroys the wrapper's value on it - trading one double free for another. The retirement is
  therefore gated on the store being emitted in the binding's DECLARATION block (recorded as
  `AliasBorrowDeclBlock`, the same same-block latch `ExplicitlyMovedNull` uses), where every path to
  scope exit provably ran it. Everywhere else the borrow stands and the new value LEAKS - the same
  accepted trade as `rebound-lambda-capture-leaks-its-new-value`, and worth +1 leak / +16 bytes on
  `Test/test_move.cb` under `leaks --atExit` (16/320 -> 17/336), all of it the one deliberate
  `alias_rebind_cond_taken` leg. Re-binding twice is NOT a special case: the first rebind retires, so
  the second is an ordinary owning reassignment whose drop-old must come back (`alias_rebind_twice_*`).
  Re-binding a borrow to ANOTHER borrow never reaches the retirement at all - `RejectAliasBorrowAdoption`
  already rejects `k = w2.get()` - so clearing the flag cannot wrongly make a local own a second borrow.
  **Both DECLARATION sites that mark a local `IsAliasBorrow` are in scope, not just the `alias` return**:
  the MIXED `?:` join (`Box k = c ? makeBox(1) : w.get();`) is the second, and it went from abort to
  correct on the borrow arm (`alias_join_rebind_*` in `Test/test_move.cb`). On its OWNING arm the trade
  flips which value leaks - master freed the old value at the store and leaked the new one, the fix
  leaks the old and frees the new - so the file's leak count is unchanged either way. The same-block
  latch is a conservative proxy and behaves as such under every control-flow shape measured. The
  discriminator is whether the store shares the DECLARATION's block, not whether a loop is present:
  a bare nested block, an `if const`, and a loop whose DECLARATION is also in the body
  (`for (...) { Box k = w.get(); k = makeBox(i); }`) all retire; a loop/`while`/`switch` body whose
  declaration sits OUTSIDE it, a ternary RHS, and anything after an `if` do not, and leak. Every one
  of those keeps the owner intact and never double-frees - measured. Verified the
  measurement methodology too - do NOT set `MallocStackLogging=0` when running `leaks --atExit`, it
  perturbs the count by one allocation (reads 18/352 where the real figure is 17/336).
- **`move` of a FIELD of a borrow local, and the ONE carve-out that makes it safe (RATIFIED,
  2026-08-10)**: `psink(move k.item)` nulled only the borrow's shallow copy, leaving the owner's field
  live. Rejected by mirroring the borrowed-by-value-parameter twin exactly - a `RootIsAliasBorrowLocal`
  fact RECORDED at the field-access site against the RESOLVED root binding (so a nested `move k.b.item`
  reaches it and a shadowing local cannot defeat it), never a downstream lookup by name. The carve-out
  is the own-slot clause `BorrowAdoptionIsUnsound` already uses: a by-reference lambda capture is
  `IsAliasBorrow` too, but its `Storage` IS the outer owner's address, so `move cap.field` really does
  null the one owner's field. **Mutation-proven**: with the alloca/global clause removed,
  `Test/test_function_ptr.cb`'s `refcap_field_move_*` legs become a hard FALSE REJECTION. The two fixes
  compose in the right direction - after a rebind the local owns, so `move k.item` is legal again
  (`alias_rebind_then_move_field_*`), which is what keeps the new diagnostic's wording true at its site.
  The reject reaches the MIXED `?:` join local as well (`aliasJoinFieldMove` in `Test/errors/err_move.cb`),
  where the borrow arm was a measured abort and the owning arm is the price of not knowing which arm ran -
  the whole-value `move k` and `other = k` spellings already rejected a mixed-join local with the same
  "'alias' value" wording on master, so the field spelling is completing a shipped rejection, not opening
  a new one. **Only the `move` KEYWORD spelling is closed.** The implicit consume of the same field -
  `other = kw.b`, or `sinkBox(kw.b)` into a `move` parameter - still double-frees on both binaries; it is
  filed as `p2/implicit-consume-of-a-field-of-a-borrow-local-double-frees`, and the reason it escapes is
  that the two implicit-consume sites ask `RootIsBorrowedByValueParam` only.
- **A join ARM must not destruct its owning temp: zero at the branch, destruct at the statement
  boundary (RATIFIED, 2026-08-10, `fix/joinlife`)**: a `?:` arm (pre-existing) and a `??` fallback
  arm (since `fix/coalarm`) ran `FlushOwnedTempsSince` INSIDE the arm, which is earlier than the
  end of the full expression - `readV(c > 0 ? makeBox().t : n)` called `Box.dtorfull` in
  `ternary_true` and `readV` in `ternary_resume`, a compiling use-after-free that measured
  garbage with `dtors=1`. **The arm flush was never the problem; the arm being the DESTRUCTION
  SITE was.** The fix is the redesign the p1 file called for and it is smaller than it sounds,
  because every `RegisterOwnedStructTemp` site already spills to an `AllocaAtEntry` alloca that
  dominates the resume block - only the ledger's dominance KEY (`PendingOwnedStructTemp::Block`,
  the registration block) said otherwise. `FlushOwnedTempsSince` gained an optional `hoistTo`
  block: an alloca-based struct temp registered since the mark is zeroed there, re-keyed there,
  pulled out of the free loop and out of `TrimOwnedTempsSince`, then pushed back on the ledger so
  the end-of-statement `FlushOwnedTemps` destructs it after the join is consumed. **Zeroing the
  record is NOT enough to make that later destructor safe on the path the arm did not take** -
  the first review round of this very fix caught a SIGSEGV on
  `readV(c < 0 ? makeUBox().t : live)` where `~UBox()` is a USER destructor that dereferences its
  owning field with no null check, a shape the pre-fix binary ran cleanly because the arm's own
  flush never reached it. `PendingOwnedStructTemp::LiveFlag` is the fix: an i1 entry alloca
  cleared at `hoistTo` and set inside the arm (once, on the FIRST hoist - re-hoisting to an
  enclosing branch must not re-arm it, since a `??` fallback nested in a taken `?:` arm can be
  skipped while the outer arm runs), and `EmitOwnedStructTempFree` branches on it. **A guarded
  free OPENS BLOCKS, and the obvious way to cope with that - batching the flagged temps and
  emitting them last - silently reverses two temps' destruction order inside one statement**
  (`makeOrdA().t->id` unflagged next to a flagged join temp went A-then-B on master and dd7b5b5,
  B-then-A after the batching; caught by a two-user-destructor order probe, pinned by nothing in
  the suite). Both flush sites therefore stay in ONE ledger-order pass, re-reading the insert
  block per temp and dropping the cached `DominatorTree` after each guarded free - the stale tree,
  not the ordering, is the thing that actually had to be handled.
  `hoistTo` is
  `trueBlock->getSinglePredecessor()` for `?:` and `nullBlock->getSinglePredecessor()` for `??`,
  i.e. the block holding the branch, never the function entry block.
  **Zeroing at the BRANCH and not at function entry is load-bearing and was probed, not assumed**:
  a loop runs the statement twice off one entry-block alloca, so entry-only zeroing would
  re-destruct iteration 1's record on an untaken iteration 2 (`join_loop_alternating_*`, 51 with
  `dtors == 1`). The string / closure / ptr ledgers hold SSA values the resume block cannot name
  and keep the early free unchanged - verified by leaving `&&` / `||` alone (their result is a
  bool, and a join NESTED in a short-circuit RHS is picked up correctly by that block's own
  unhoisted flush).
  **The escape-guard accept/reject matrix from `fix/coalarm` is untouched** - all seven reject
  shapes (store a `?:` or `??` join into a local, into a `unique` or `move` sink parameter, a
  chained join, a join in return position) still fire with the same diagnostics, because the
  temp still dies at the statement boundary and a local still outlives it. What the fix changes
  is only the shapes those guards ACCEPT: a plain-`T*` parameter read and a value laundered
  through a borrowing callee, both now reading live memory. **A launder into a LOCAL is a
  different, pre-existing hole**: `Resource* b = passthruResource(makeMoveBox().t);` with no join
  at all is garbage on both binaries, so `Resource* b = c ? passthruResource(makeMoveBox().t) : n;`
  staying garbage post-fix is the join agreeing with its direct spelling, not a residue of this bug.
  Cost: a join inside the still-unfixed `?.` guarded arm now LEAKS instead of use-after-freeing
  (its hoist target sits inside the guarded region), +1 leak / +16 bytes on `Test/test_move.cb`
  (17/336 -> 18/352), recorded in `p2/owning-temp-in-null-conditional-arm-never-destructed.md`
  and pinned by `null_conditional_join_arm_not_freed`.
- **`fix/aliascast` - the peel compared a SPELLING with a CANONICAL NAME, and "alias" was only one
  of four ways to spell a type non-canonically.** (Closes and deletes
  `p1/alias-spelled-redundant-cast-defeats-owning-sink-inference.md`, the one cell `fix/wrapprov`
  left open.) The filed bug was `using UB = UBox; void f(UBox p) { UBox o = (UB)p; }` - a double
  free that ABORTS. **Record the exit code with the MODE that produced it**: every isolated repro
  here is rc 133 as a native exe (macOS malloc's double-free guard) and rc 134 under `--run`, and
  the review round opened a finding on exactly that mismatch because this entry's first draft
  inherited a bare "rc 134" from older entries without saying which. The measured root cause was
  broader than the file: `AllWrapperTypesName` compared the cast's raw `typeName()->getText()` with
  the parameter's already-canonicalized `TypeName` by exact string equality, so EVERY non-canonical
  spelling of the parameter's own type missed. Phase A found three families, not one: an ALIAS
  (`(UB)p`), a NAMESPACE-RELATIVE name inside its own namespace (`(NBox)p` where the parameter is
  `nsw.NBox` - no `using` anywhere), and a GENERIC INSTANTIATION (`(Box<int>)p` against the mangled
  `Box__int` - also no `using`). Thirteen shapes aborted pre-fix, rc 0 post. **A bug filed as an
  alias bug was two-thirds not about aliases**; the axis to enumerate was "ways to spell a type",
  not "does the file mention `using`".
  The landed fix is one helper - `CanonicalWrapperTypeName` (namespace resolve, alias fold, generic
  mangle through the existing `MangleTypeArg` funnel) - applied to BOTH sides of the comparison so
  it is idempotent on an already-canonical name. Both copies of the predicate needed it:
  `ApplyOwningSinkInferenceToBody` (the caller-side sink) and `ClassifyValueStructReturns` (the
  `alias`-return inference, which double-freed identically under `return (UB)p`). The `compiler`
  argument was made REQUIRED rather than defaulted, so the compiler itself enforced that all seven
  call sites were updated - scanner, definition, generic ctor, generic decl, lambda body.
  **The FOURTH family was found by the reviewer, and it is a depth axis, not a spelling axis.**
  `MangleTypeArg` does not recurse, so the first cut canonicalized a NESTED instantiation
  `(GBox<Inner<int>>)p` to `GBox__Inner<int>` and still missed the declared `GBox__Inner__i32` - the
  double free survived that one spelling on the fix's own first commit (measured: base 133,
  first-commit 133, recursed 0), while the flat `(GBox<int>)p` beside it was already rc 0. An
  enumeration that walks "alias / namespace / generic" and stops has still only walked ONE LEVEL;
  when the fix mirrors a recursive lowering, the probe corpus has to nest too. `GBox<Inner<int>>`,
  `GBox<Inner<Inner2<int>>>`, `GBox<NsG.NInner<int>>` and `GPair<Inner<int>,int>` are all rc 0 now;
  a DECORATED nested arg (`GBox<Inner<int>*>`) still fails closed, identically to base, because the
  recursion guard requires the arg to END in '>'. Two neighbours are hard errors on ALL binaries and
  never reach the predicate at all: a cast between two different instantiations (`(GBox<long>)p` on
  a `GBox<int>`) and an alias used as a type ARGUMENT (`using II = Inner<int>; (GBox<II>)p`) both
  hit "cannot cast an aggregate value" - the strongest accept-set answer available, since the
  type-changing generic cast cannot become a false sink even in principle.
  **A predicate can be right and the fix still not land: check what the value CARRIES afterwards.**
  Making `IsRedundantCastOfSource` canonical fixed the predicate for `(NBox)p`, and the program still
  double-freed, because `ParseCastExpression` then assigns `namedVar.TypeAndValue = destTypeName` -
  handing the result the CAST'S OWN spelling ("NBox"), which a later whole-value-consume arm compares
  against the declared local's canonical type. The redundant-cast restore now also restores the
  operand's `TypeName`. Diagnosing this took an IR read: the caller's IR was already correct and
  identical to the working twin, and only the CALLEE's parameter copy was left un-nulled - the same
  "when only one side's IR differs, look for the fact derived from the other side" move as
  `fix/wrapprov`'s `getText()` finding, one level down.
  Accept-set held and re-measured: `wcp_typechanging_*` and `okTypeChanging` still refuse the sink;
  a POD and a copyable owner under an alias cast are unchanged; the un-aliased `(UBox)p`,
  `(nsq.NBox)p` and bare `Box<int> o = p` twins are byte-identical. A 457-file differential `--check`
  sweep over `Test/` + `example/` shows exactly ONE semantic difference, the error test this commit
  edits; the other 29 differing files differ only in the runtime-core PATH printed by an
  "imported file not found" message (two exes in two directories) - **filter your sweep on the
  message text, not on `diff -q`, or a path echo reads as 30 regressions.**
  Left open, both fail-CLOSED (no sink inferred, exactly as before): a `using` declared BELOW the
  function and a FUNCTION-LOCAL `using`, filed as
  `p2/forward-or-local-alias-in-cast-defeats-owning-sink-inference.md`. Both need the alias to be
  invisible to the ForwardRefScanner, and the caller-side flag only ever comes from the scanner -
  the main pass re-runs the inference but the symbol is already declared, so its answer reaches
  nobody. Separately filed: `using NB = NBox;` inside a namespace naming a SIBLING type is never
  registered at all (`unknown type 'NB'`, both binaries) -
  `p3/namespace-local-using-alias-of-a-sibling-type-is-not-registered.md`.
  `Test/test_move.cb` under `leaks --atExit`: this change's own legs add ZERO. Measured with one
  compiler across three sources - base `06eb203` 16 leaks / 320 bytes, `master` `b220d54` 18 / 352,
  and the rebased file (master's legs plus this change's) also 18 / 352, so the whole +2 / +32 is
  `fix/aliasres`'s deliberate `?.`-join leak, not this one. **Measuring a leak DELTA means holding
  the compiler fixed and varying only the source, or vice versa - never both.** The baseline also
  had to be pinned to the commit the worktree is based on: `git show master:<path>` in a worktree
  whose `master` had moved on returned a NEWER test file and manufactured a "+1 leak regression"
  that cost a full bisect to disprove. **Pin a baseline by hash, not by branch name.**
- **The dual walk: "does the callee RETURN this parameter" re-ledgers the call RESULT (RATIFIED,
  2026-08-10, `fix/retwalk`)**: `Resource* b = passthruResource(makeMoveBox().t);` compiled and
  read freed memory, because every temp-unique-field escape guard keys on LEDGER IDENTITY and a
  borrowing callee hands back a fresh `CallInst` that was never ledgered. The fix is one predicate
  - `ParameterMayReachReturn`, the dual of `ParameterProvablyRetainsArgument` - asked in
  `RecordTempUniqueFieldArgs`, and one line of consequence: `RegisterOwningTempUniqueField(call)`.
  **Re-ledgering, not a new guard, is what made this holistic.** All eight escape sites
  (declaration, interface declaration, assignment, struct field, brace element, fixed-array
  element, array-view element, return) already consult `JoinCarriesOwningTempUniqueField`, so they
  fired with no edit at all, and the `?:` / `??` spellings came free because that walk already
  recurses through join arms. Only ONE site had to be added: the by-value constructor result being
  stored into the block `new T(...)` allocates, which no other guard observes.
  **The walk is MAY, and the two rules that make it reach real code are both about slots.** A
  store of the parameter into an alloca is followed by ANY load off that alloca - not the
  `onlyTracked` rule the STORE walk uses, because one path handing the pointer back is enough to
  dangle (`if (c) { return n; } return g;` must propagate). And the store destination is resolved
  with `getUnderlyingObject`, so a store into a FIELD of a local aggregate tracks the aggregate:
  without that the by-value constructor - the whole reason sub-case 1 was filed - is invisible,
  since cflat lowers `Slot(Node* z) { this.q = z; }` to a GEP store into a `%Slot__` alloca that
  is then whole-loaded and returned (the `insertvalue` shape the issue file quoted is what -O
  makes of it, not what the walk sees). It does NOT follow a load off a GEP, which is what keeps
  the frozen accept `storeIntoLocalThenRead` (`s.p = r; return s.p->id;`) accepting.
  **Unknown = accept was mutation-proven, not asserted**: forcing `ParameterMayReachReturn` to
  `return true` false-rejects `readResourceId` inside `Test/test_move.cb` itself at the first
  laundered call, so the accept set has teeth. The three NO-answering callees are pinned as value
  legs (`temp_uniq_accept_ret_other_param` / `_ret_global` / `_ret_fresh_allocation`), along with a
  passthru of an ordinary heap pointer and of a `unique` local (nothing ledgered, so nothing
  judged) and the remedy the new message names.
  **A rejection reached by a NEW mechanism needs a NEW message.** The existing empty-access branch
  says "reached through a cast or a '?:' / '??' join", which is false at a laundered site, so a
  `launderedTempUniqueFields_` side ledger carries {result, callee, access} - joined through
  phi/`??` arms exactly as the value ledger is - and the diagnostic names the callee.
  Left open and re-measured identical pre/post, all fail-ACCEPT: indirect and interface dispatch
  (no callee to ask), and a laundering callee defined BELOW its call site - the STORE half defers
  that to end of module, but the RETURN half's missing fact is where the RESULT got bound, which
  only the escape SITE knows. Retitled into
  `p1/temp-unique-field-escapes-through-an-indirect-callee-or-an-unfollowable-return.md`
  (that name is the later `fix/selglob` retitle; this round left it `...-or-a-joined-store.md`).
  `Test/test_move.cb` under `leaks --atExit`: 18 / 352, unchanged - this change adds no leg that
  allocates past its statement.
- **A JOINED store destination is proof only on ALL arms (RATIFIED, 2026-08-10, `fix/selglob`)**:
  `void keepsel(Node* n, int c) { Node** p = c > 0 ? &g : &g2; *p = n; }` compiled and dangled
  (`v=7 same=1` against a reallocated witness) while the single-global `Node** p = &g;` one line
  over was diagnosed, because `MemoryOutlivesCall` resolves the destination with
  `llvm::getUnderlyingObject`, which stops at a `select` / `phi`. The fix is one helper,
  `JoinAddressOutlivesCall`, asked from both places a join can surface: the `obj` of
  `MemoryOutlivesCall` and the stored VALUE in `SlotHoldsOutlivingPointer` (which is where the
  ternary actually lands - cflat parks the address in an alloca, so `getUnderlyingObject` never
  sees the select at all; the direct spelling `*(c > 0 ? &g : &g2) = n;` does not even parse,
  "Unable to dereference an object without a Storage").
  **ALL-arms, not the ANY-arm rule the sibling value joins use** (strictly ALL-of-ANY: an arm that
  is a slot load is proven by `SlotHoldsOutlivingPointer`'s ANY-store rule, so a select over a
  mixed slot still rejects - safe direction, recorded in the issue file). The accept-set constraint decides
  it: `c > 0 ? &loc : &g` has a path on which nothing escapes and must keep compiling, and ANY-arm
  false-rejects it. Frozen as value legs (`temp_uniq_accept_join_dest_local_arm`, `_both_local_arms`,
  `_fresh_arm`), each measured accepting on the pre-fix binary too.
  **A join of arms with DIFFERENT outliving kinds needs its own message.** Naming "a global" at a
  site whose other arm is caller memory is a false diagnostic, so the arm kinds are compared and a
  mixed join reports "memory that outlives the call on every arm of a join".
  Cycle guard: a loop-carried phi reaches itself, and re-entry answers "no counter-example" (true),
  so the other arms still decide - the polarity that keeps a genuine escape rejected. A join whose
  arms ALL come back through the guard names no destination and is therefore no proof, rather than
  a diagnostic that cannot say where the pointer went.
  Two spellings were ALREADY rejected pre-fix and are not this fix's doing - the `if/else`
  assignment to `p` and the loop form - because `SlotHoldsOutlivingPointer` proves on ANY store
  into the address slot. That same ANY rule REJECTS `Node** p = &loc; if (c) { p = &g; } *p = n;`
  whose select twin is accepted; the disagreement is recorded in the issue file, unfiled.
  `Test/test_move.cb` under `leaks --atExit`: 18 / 352, unchanged.

- **`fix/rawheap` - a raw `new string[n]` array is a BORROW container in BOTH directions, and the
  discriminator is the base pointer's STORAGE, not the GEP shape.** The filed defect was one half
  of a disagreement: Part 6's owning-slot arm deep-copied a named `string` source into ANY
  single-index GEP slot (so a raw heap slot became an owner nothing ever frees), while the READ
  stayed a shallow bit copy that carried the slot's runtime OWNED bit into the new local - two
  owners, rc 133. RATIFIED: the slot BORROWS. A store from an lvalue source (alloca- or
  global-backed: a local, a by-value param, a file-scope global; **not** gated on `CallerName`,
  which `GetGlobalVariableNV` never sets) writes `ClearStringOwnedBit(value)`, and a read into a
  whole `%string` local - decl-init and assignment alike - clears the bit too. This is the
  completion of the shipped `delete` diagnostic ("a raw 'new string[n]' does not take ownership of
  assigned strings ... its slots may hold borrowed text ... or an alias of another buffer"), whose
  gate is exactly the same: an alloca-backed local `string*`. Both halves now agree with it.
  **The gate is `dyn_cast<LoadInst>(gep->getPointerOperand())` rooting at an `AllocaInst`.** A
  container's `_data[i]` / `_keys[slot]` loads its base from a STRUCT FIELD, so `list`,
  `dictionary` and `span` never reach either arm - verified as byte-identical `--no-opt` IR for
  `list<string>.add`, `list<string>.sort`, a 120-entry `dictionary<string,string>` rehash, the
  `T[]` view legs and `Test/test_core.cb`. The plan's LOAD-BEARING INVARIANT is untouched.
  **The read-side clear MUST carry the same whole-local DESTINATION gate the deep-copy arm has.**
  The first cut applied it to every `=` whose SOURCE was a raw-heap element and broke
  `dictionary._rehash`'s `_keys[slot] = oldKeys[i]` (`oldKeys` is an alloca-backed local `K*`),
  masking the relocated key's owned bit and leaking every key - `test_collection_leaks` caught it,
  the rest of the suite stayed green.
  **Review round 3 found the shape gate was not enough, and the repair is PROVENANCE.** An
  alloca-backed local `string*` also matches a DECAYED FIXED ARRAY (`string[4] arr; string* p = arr;`),
  whose slots ARE live owners - the borrow store there was a new silent use-after-free
  (`arr[0]` read back `v=1` on master, `v=0` on the first cut). That is the
  "fixed-array slots are LIVE, the two gates can never be merged" lesson recurring through a
  DIFFERENT SPELLING of the same destination, which is why a shape test could not see it.
  `NamedVariable::DecayedFromFixedArray` is set when a raw `T*` local is bound by decay from a fixed
  array (and propagates across `string* q = p;`), and BOTH arms skip such a base. NamedVariable
  flags do not engage the `--init` serializer rule - verified, not assumed: the cache round-trip in
  `LLVMBackend.cpp` serialises `globalNamedVariable` through `SerializeTav`, i.e. `TypeAndValue`
  only, never a NamedVariable flag (same precedent as `RootIsBorrowedByValueParam`).
  The residual is a `string*` PARAMETER, which cannot see its argument's provenance and so has two
  incompatible correct meanings - filed as
  `p2/string-pointer-param-slot-semantics-depend-on-argument-provenance.md` with both spellings
  measured, plus its read-side twin (a decayed-pointer read of a fixed-array element misses the
  deep copy on master too).
  **Round 4 INVERTED that provenance, and the polarity argument is the transferable lesson.**
  Round 3's flag was NEGATIVE (`DecayedFromFixedArray`: borrow unless the base is known to be a
  decayed fixed array), which is only as good as the enumeration of ways a pointer can be bound -
  and two were missed at once, a `?:` join base (`string* p = c ? arr : heap;`) and a post-decl
  re-assignment (`p = arr;`), each a silent use-after-free where master was correct. The flag is
  now POSITIVE (`AllocatedByRawNewArray`, set on a direct `new T[n]` initializer or assignment and
  propagated across a plain pointer copy, CLEARED by anything else), and both arms REQUIRE it.
  **Choose the polarity by what a STALE answer costs:** stale-positive here is a deep copy, i.e. a
  leak at worst; stale-negative is a dangling borrow. A gate whose default lands on the
  copy/leak side can be under-enumerated and still be safe; one whose default lands on the borrow
  side cannot. `fix/viewelem`'s `IsViewElement` is the same shape and the same reason.
  Consequence accepted by ruling: a `string*` PARAMETER is never tagged (the decay happens in the
  caller's frame), so its STORE keeps master's deep copy - and the filed double free through a
  param is still fixed anyway, because the CALLER's READ of its tagged local borrows
  (`scratch/rh_22_param`: rc 133 -> rc 0). Both parameter misbehaviours are folded into
  `p2/string-pointer-param-slot-semantics-depend-on-argument-provenance.md`.
  **Two more cells were measured and deliberately left out, each with an issue file.** An owned TEMP
  store (`h[k] = "a" + "b"`) cannot be rejected: its signature at that site is identical to
  `newData[i] = move _data[i]` in `list<string>._grow` (single-index GEP off an alloca-backed local
  `string*`; source with no Storage, not a Constant, `IsMove` false - dumped from a temporary
  predicate print on both), so any rejection breaks list growth. Element 0 is still freed by the
  local's scope-exit `string.dtor` (which destructs the FIRST element only - itself asymmetric with
  the rejected explicit `delete[n]`); element k > 0 leaks 16 bytes, unchanged pre/post. And the
  STRUCT twin (`Box* h = new Box[2]; h[0] = b; Box q = h[0];`) stays rc 133: a struct has no
  runtime owned bit to mask, and the second destruction there is the READ's statement-end temp
  (`printf("%d", h[0].p->v)` alone already runs one dtor), which is a different fix.

- `[[pointer-depth-residue]]` sections 4 + 6, `fix/ptrdepth3`: **when a type model CANNOT represent
  a spelling, reject the spelling instead of clamping it - and reject it where the stars are
  WRITTEN, not where the clamped value is later used.** `Pointer` + `ElemPointer` hold two pointer
  levels; the plain declarator branch silently clamped `C*** x` to `C**`, while the alias branch
  (`using CP3 = C**; CP3* x;`) already hard-errored on the same depth. That asymmetry was not a
  cosmetic inconsistency: the clamped value made `byPP(ppp)` score as a correct call, and made BOTH
  remedies the overload dump prints wrong advice for a triple pointer. Ruling: 3+ written stars are
  a hard error at every star-counting spelling, sharing one message family
  (`PointerDepthCapMessage`, `cflat/MainListener.h`). The load-bearing placement detail is that ONE
  guard at the HEAD of `MainListener::ParseDeclarationSpecifiers` - before any branch consumes
  `declSpec->pointer()` - covers local, parameter, field, global, return type, cast, simd and
  generic at once (the same pre-loop position the `T[][]` guard already used); the branches
  themselves would have needed five separate guards, and each of them clamped. Two spellings do not
  reach that loop and needed their own: `function<>`/`Lambda<>` signature components, whose stars
  ride the signature, and the `using` alias RHS, so an alias naming an unspellable type dies at its
  declaration rather than only at a use that may never be written.
  The ForwardRefScanner copy deliberately stays silent-clamping, matching the precedent the alias
  cap already set - the pre-pass is opportunistic and must not pre-empt codegen's diagnostic
  order. This is a documented exception to the both-copies rule, not an oversight.
  **The accept set cost three existing legs, and finding them was the sweep, not the fix**: a plain
  `grep -rn '\*\*\*' Test/ example/ core/` before writing any guard found a VALUE leg
  (`pd_deref_of_triple_ptr_into_ptrptr_param` in `Test/test_basic.cb`, which the ruling deletes),
  an `expect_error` leg pinning the old scorer wording, and a file-scope helper
  `int spByTriple(SpCircle*** c)` in `err_single_pointer_arg_double_pointer_param.cb` that a
  rejection turns into an unconditional compile error - a whole err file going red for a reason
  unrelated to its subject. Grep the corpus for the literal SPELLING you are about to outlaw.
  Left open with a reason: the type-ARGUMENT spelling `Box<C***>` still compiles, because
  `typeParameterEntry` collapses stars to one bool for `C**` too - rejecting only three stars there
  would fix nothing and add a guard to every walker of that rule (that collapse is section 5).
  Also confirmed: a nested function definition does NOT parse inside a statement-scope
  `expect_error` block; a leg that declares a function or a `using` alias must use the FILE-scope
  block form.
- **The 2026-08-10 `fix/forinown` round** (`for (T x in coll)` over an owning-POINTER struct):
  **RULING - a by-value range-`for` loop variable whose element type transitively owns a
  `unique` raw pointer is now a hard compile error, on every leg.** The loop variable's alloca
  is hoisted once and its destructor emitted once, at `forRangeResume`; the borrow mechanism the
  rest of the family relies on is an OWNED BIT, and a `unique T*` field has none
  (`ClearStructOwnedBits` skips pointer fields), so the copy always frees a pointee the
  collection still owns. Candidates 1 (per-iteration destruct scope) and 2 (a never-destruct
  flag) were not attempted - candidate 3 was chosen because the rejected program ALWAYS double
  frees. Measured pre-fix on `421e3ce`, all rc 134 (SIGABRT, not the filed rc 133): fixed array,
  `list<T>` container `alias T get`, interface `count`/`get`, generic-body `for (T e in src)` at
  a `Box` instantiation, `using B = Box` alias, `NS.Box` qualified, transitive through a nested
  by-value field AND through a fixed-array-of-struct field, mixed `string`+`unique` element,
  loop variable UNUSED, and an EMPTY container (zero iterations still runs the once-only dtor
  on the uninitialized loop slot). A user-written `copy()` method does NOT save it - the loop
  never calls `copy()`. Two things that look like escape hatches and are not: `for (alias Box b
  in arr)` PARSES today and still aborted, so it is rejected too and deliberately NOT named as
  a remedy; and the guard must exclude INTERFACE element types (`IsInterfaceType`) - an
  interface field can carry a `unique` contract, but the loop variable there is a fat pointer
  that owns nothing. **The remedy in the message is index-and-read-in-place (`coll[i]`),
  verified as value legs for both a fixed array and a `list<T>` (dtor=2, rc 0, 0 leaks); the
  earlier draft named `coll[i].<fieldpath>`, which is FALSE when the path crosses a fixed-array
  field (`coll[i].cells.p` should be `cells[0].p`), so the field path stays in the diagnosis
  clause only.** Sweep first: no `.cb` in `Test/`, `example/` or `core/` iterates such a type
  (`Holder`/`Person`/`ProcInfo`/`ForInWide`/`ForInPod` are int/string only), so the rejection
  broke nothing. One shared guard, placed where `ParseDeclarationSpecifiers` for the element is
  now hoisted ABOVE the WinRT branch, so all four legs share it and the type is parsed once.
  WinRT is covered by construction but unmeasurable on macOS.
- **A plain `=` RECORDS the borrow it stores; retirement is same-block only (RATIFIED, 2026-08-10,
  `fix/assigntaint`)**: `Ci* d = nullptr; d = p; delete d;` (p a borrowed parameter) double-freed
  because `MarkPointerRebound` retires the declaration-time facts and re-arms only the OWNER-side
  proofs - nothing re-established `IsBorrowed`. The `=` path now mirrors the declaration path's
  `srcIsBorrowed` clause verbatim, INCLUDING its Trap-B `unique`-field leg, so `d = p`, `d = (Ci*)p`,
  `d = move p`, `d ??= p`, `d = b.p`, and the chained `e = d` all reject exactly as their `T* d = ...`
  twins do (all eight shapes were rc 134 before). Recording is deliberately the OVER-approximating
  direction: the walk is not control-flow aware, so `if (c) { d = p; } delete d;` is REJECTED even on
  the path where the store never ran - a false rejection with an available remedy is preferable to
  laundering a double free, and that polarity is the ruling, not an accident.
  Retirement is the dangerous half and is gated to ONE case: a provably owned rebind
  (`reboundToOwnedValue`, i.e. `srcIsOwnedPtrRhs` minus its syntactic `move` leg) emitted in the
  SAME basic block as the store that recorded the borrow (`NamedVariable::AssignBorrowBlock`, the
  same latch `AliasBorrowDeclBlock` uses). That block equality is the whole proof: any path that ran
  the borrow store also ran the owned store. Retiring across blocks was NOT implemented and must not
  be - `d = p; if (c) { d = new Ci(); } delete d;` has a path where the borrow is live. A
  DECLARATION-time borrow is never retired by this path (`AssignBorrowBlock` is null there), so
  `T* d = p; d = new Ci(); delete d;` stays rejected exactly as on master - that frozen behaviour was
  measured, not assumed. It is only frozen while nothing re-records it: one intervening borrow-to-borrow
  store makes the binding an ASSIGN borrow, and `T* d = p; d = q; d = new Ci(); delete d;` then retires
  and is ACCEPTED where master rejected it (measured; the accept is correct - one free at the delete).
  The recorded-block latch also costs correct code that master compiled, in exactly the cases the
  DECLARATION spelling already rejected: `d = p;` before a loop or `if` whose body does the owned
  rebind AND the delete (`d = p; for (...) { d = new Ci(); delete d; }`) is now rejected, because the
  owned store is not in the block that recorded the borrow. Master accepted the `=` spelling and
  already rejected the `T* d = p;` twin, so the fix aligns the two on the safe side; the remedy is to
  declare the local in the loop or to drop the pre-loop borrow store.
  Two diagnostics changed origin and the change is the TRUER one: after `t = b; t = c;` the named
  origin is now `c` (the current source), which cost two expectation updates in
  `err_move_borrowed_ptr_into_unique_field.cb`. `??=` is the exception - it keeps the OLD referent on
  the untaken arm, so `RecordAssignBorrow`'s `keepExistingOrigin` refuses to overwrite an origin that
  is already there and only supplies one where there was none.
  Left open with a reason: a GLOBAL pointer destination (`g = p; delete g;`) still launders,
  unchanged pre and post. The whole rebind block is gated on `isa<AllocaInst>` storage, and a global
  binding is program-wide - recording a borrow on it would poison every later `delete` of that global
  in any function. Filed as `p2/global-pointer-destination-does-not-propagate-borrow-taint.md`.
  Field destinations (`h.f = p`) are out of scope too: `delete h.f` is already rejected by the
  delete-a-field-from-outside guard.

- **`move` of a join-bound local: REJECT at the move, not decline at the destination
  (RATIFIED)**: `ParseMoveExpression` now asks `JoinArmsStillKeepOwner` as a THIRD proof beside
  `OwningLocalCopyStillAliases` and `BorrowsOwnedElement`, in the same pointer/alloca block, so
  the raw `delete` and the `move` spelling of a join-bound local agree exactly. The sibling
  shape - `fix/move-borrowed-plain-dest`'s decline-to-adopt at a plain destination - was
  considered and REJECTED here for a measured reason: two of the nine broken spellings have NO
  destination declaration to decline at (`consume(move j)` into a `move` parameter, and
  `return move j` from a `move`-returning function), and both were rc 133 pre-fix. A
  destination-side remedy structurally cannot reach them. The BOTH-ARMS rule and its arm-slot
  retirement are reused UNCHANGED, which is what keeps this out of the false-rejection
  direction: a MIXED join (any arm a fresh `new`, or an arm not provably null whose value cannot
  be resolved) records nothing and still adopts. Measured pre-fix rc 133 on all nine: both arms
  borrowed params, the `??` spelling, a join OF a join, the sink-argument and return positions,
  the ASSIGNMENT path (`j = c ? p : q` records the fact exactly as the declaration does - there
  is no assign-path gap), two OWNING LOCAL arms, a provably-null local arm beside an owning arm,
  and a `unique` destination. Accept set frozen first and measured identical before/after:
  retired arm, two `new` arms, MIXED owner-plus-`new`, null-arm-plus-`new`, and the
  conditionally-null arm that BLOCKS. One spelling changed from silently-accepted to rejected -
  `T* j = p; j = c ? p : q; T* d = move j;` - which previously survived only because the
  declaration's `IsBorrowed` made the plain destination decline; its `delete` twin was already
  rejected, so the rejection is the consistent answer. Per-site audit: the five
  `JoinArmsStillKeepOwner` consumers are `BindingKeepsOwnershipOfBoxedObject`,
  `DescribeBoxedSourceOwner`, the unique-field store, the raw `delete`, and now the `move`; no
  other copy of the predicate exists.
- **The 2026-08-10 p1 walkthrough (invalidated issue)**: `nullcond-guard-skips-move-argument-cleanup`
  was ruled INVALID and deleted rather than fixed. Two durable facts came out of it. (1) A
  conditionally executed `move` is handled by a NULL SENTINEL, not a compile-time-only mark and
  not a boolean flag: `move` writes null into the source variable, and scope exit emits a runtime
  null-guarded `move.cleanup` block (`%a.0 = phi ptr [ null, %ifTrue ], [ %0, %entry ]` then
  `icmp eq ptr %a.0, null` branching to `move.cleanup` / `move.after`). That is why `if`,
  `if/else`, ternary, `&&` short-circuit AND `?.` all get a conditional move right with no special
  casing - all six spellings measure `frees=1` whether or not the move actually executed, on both
  the null and live receiver, on multi-link chains, and on an interface receiver. The filed
  premise "move marking is a compile-time fact and 'did the move run' is a runtime fact, they
  cannot be reconciled" is FALSE; the compiler already reconciles them. Do not build null-path
  cleanup for this family. (2) The bug was a MEASUREMENT ARTIFACT of a kind worth naming: the
  repro printed its allocation counter while the moved source was STILL IN SCOPE, so it measured
  WHEN the free happened, not WHETHER. The pre-fix binary freed eagerly inside the argument list
  (the bug being fixed) and the post-fix binary defers to scope exit, which is after the print -
  so a correct fix looked like a leak. Any ownership counter must be read AFTER the enclosing
  scope closes, and a differential `frees=1` vs `frees=0` between two binaries is not evidence of
  a leak until that is true of both.
- **The 2026-08-10 array-view noalias ruling**: `T[]` array-view parameters ARE contractually
  non-aliasing, and **`T*` is the sanctioned opt-out** for code that needs overlap. Ratified by the
  maintainer; `p1/array-view-params-unconditionally-noalias.md` was closed by DOCUMENTING it, with
  NO check added and the `noalias` attribute left in place. Do not re-file this as "UB handed to
  LLVM" - the language now states the contract. Do not build a caller-side aliasing check either:
  it can only reach `f(arr, arr)`, `f(v, v)`, a view directly bound from a named array, and
  constant-bound slices, while a view in a struct field, returned from a call, arriving as the
  caller's own parameter, built through a pointer, or pulled out of a container is all invisible -
  i.e. it would catch typos, not aliasing. The obligation and the `T*` escape hatch are documented
  in `doc/HPC.md` under the *noalias by spelling* rule, deliberately NOT in `doc/LANGUAGE.md`,
  which states only what the type means; the maintainer's standing preference is that public docs
  carry no implementation-level detail, which is also why the emitted-IR sample was dropped from
  the `LANGUAGE.md` array-view section in the same change.
- **The 2026-08-10 uniform-implicit-move ruling** (landed on `fix/uniq-implicit-move`; closed and
  deleted `p1/unique-field-to-field-array-element-receiver.md` and
  `p1/unique-field-to-field-interface-receiver-residues.md`). A plain `=` between two `unique`
  fields **always moves** - source nulled, old destination released - with no provability analysis,
  no index analysis and no rejection; `move` stays accepted and means the same thing. The
  governing principle behind it, stated by the maintainer and cited by several other issue files:
  **"CFlat is a simplified reading: if ownership can be computed, it should be implicit."** It does
  NOT extend to a fact the compiler cannot compute -
  `inferred-owning-sink-is-lost-when-a-closure-crosses-a-declared-boundary` is the deliberate
  exception, because the sink cannot travel with the value and must be spellable. Corollary
  preserved across the family: **unknown accepts**; a false rejection is a blocker, a missed
  diagnostic is today's behaviour. Do not re-propose an index/receiver provability proof for this
  family: `ProvablyDifferentSlots` / `ProvablyDifferentObjects` / `SoleStoreIntoSlot` existed only
  to resolve an ambiguity that does not matter once the operation MEANS the move, and it was
  precisely their unprovable fall-through to ACCEPT that leaked the silent double free. Neither C++
  `std::unique_ptr` nor Rust `Box<T>` performs such a proof (both reject unconditionally instead);
  cflat diverges from both by making the operation mean the move. Two implementation facts worth
  keeping: (1) SELF-ASSIGN SAFETY comes from ORDER, not from a proof or an address check - null the
  SOURCE first, then run the drop-old, so an `i==j` runtime pair reads an already-null destination
  and frees nothing; this is what the `move` spelling already did. (2) The `AddressRootIsStackOrGlobal`
  gating that the issue file flagged as an inherited hazard does NOT apply to `unique` fields: their
  drop-old (`EmitUniqueFieldDelete`) was never gated on it, so a pointer / array-view receiver is
  reached safely. That gating is still load-bearing for owning-VALUE field-to-field stores, which
  the ruling does not cover, so `ProvablyDifferentSlots` and friends were KEPT for those sites.
- **The 2026-08-10 alias-borrow provenance ruling** (landed on `fix/alias-provenance`; closed and
  deleted `p1/alias-borrow-remaining-launder-sites.md`, whose ternary-JOIN residue was re-filed as
  `p2/ternary-join-unique-field-store.md`). The maintainer's framing that unblocked it: **`alias`
  has ONE meaning** (this binding's scope-exit free is suppressed); what differs between the two
  "sanctioned meanings" people kept trying to separate is **whether anything ELSE owns the object**,
  and that is COMPUTABLE. So: compute the provenance, record it on the binding, gate adoption on it,
  and **unknown ACCEPTS**. The computed fact is per-CALLEE - *every* pointer `return` reads a live
  `unique` FIELD - recorded while the body is walked (`RecordUniqueFieldBorrowReturn`) and consumed
  at the call site, where the result becomes an ordinary Trap-B borrow. That last step is the whole
  economy of the fix: the DIRECT spelling `T* k = w.p;` was already rejected at all four adoption
  doors (owning local/global `=`, `unique` field store, `move` argument, interface box + `delete`),
  so making the CALL result carry the same `IsBorrowed`/`BorrowedUniqueField` provenance lit up
  every door at once. Do not re-derive a per-door guard for this family. Facts worth keeping:
  (1) The proof set is deliberately NARROWER than `BindingKeepsOwnershipOfBoxedObject`'s three legs.
  The **non-move pointer PARAMETER** leg must NOT be used here: a callee that hands its parameter
  straight back is exactly `ParameterIsExactlyReturned`, which the neighbouring
  `AdoptLaunderedOwningTempResult` uses to ADOPT - claiming "live owner" there would contradict a
  landed decision. The `IsOwning` leg is unreachable as a rejection (ownership TRANSFER runs first;
  measured). Only the `unique`-FIELD leg was reused, verified independently first: its rejection and
  the parameter leg's are both TRUE (each accepts into a measured double free), the `IsOwning` one
  never fires. (2) A `return nullptr;` is **NEUTRAL** - it owns nothing, so it neither proves nor
  blocks, the same rule `JoinArmIsProvablyNull` applies to a null join arm. Any other non-proving
  return retires the fact STICKILY, in either order. (3) `move this.p` **does not compile** inside a
  method (`this` is a borrowed by-value parameter), so "have the accessor return a `move` of the
  field" is a FALSE remedy - it was written, measured, and removed. The verified remedies are
  "drop `unique` from the destination" and "pass it to a plain (non-`move`) parameter". A borrow
  proven through a CALL also has no spellable source expression, so `BorrowedUniqueFieldViaCall`
  exists purely to swap the `move <origin>` advice out of the four inherited diagnostics.
  (4) Accepted residue, by the ruling: an indirect call (`function<>` / interface dispatch) and a
  callee walked BELOW its call site prove nothing and keep laundering - a record-then-resolve pass
  at end of module would shrink it if it ever matters. (5) **Classifying only where a BINDING is
  built leaves the unbound spelling wide open** - review found `o = w->get();`, `s.q = w->get();`,
  `delete w->get();` and `IS s = w->get(); delete s;` all still double-freeing after the first cut,
  because the declaration and `=` paths stamp provenance onto a `NamedVariable` and a temporary
  never becomes one. The repair is a value-keyed ask at the CONSUMER (`ApplyCallResultBorrowProvenance`
  on the consumer's own copy, plus a ledger clause in `ClassifyBoxedSourceKeepsOwner`), not nine
  stamps at the nine `lastCallReturnType` sites. Ask "which spellings never build a binding?" before
  declaring a provenance fix complete. (6) A `Function*`-keyed ledger needs BOTH drop sites:
  `ForgetFunctionEscapeMemo` (the `auto`-return retype erases a placeholder whose address LLVM
  recycles - a survivor resolves a stranger's calls against a proof that REJECTS) and
  `DropModuleEscapeMemo`, whose three callers include two module rebuilds OUTSIDE
  `ResetForReanalysis`. The retype also SPLICES the body into a new Function, so the entry must be
  MIGRATED, not just erased, or every `auto`-returning accessor silently loses its provenance.
  (5) Found in review, filed as `p2/call-result-borrow-not-bound-to-a-local.md`: both consumers read
  the tag off a `NamedVariable`, so the doors only see it when the call result is BOUND TO A LOCAL
  first. `o = w->getPlain();` used directly as the RHS still launders, while `o = w->p;` and the
  two-statement form both reject. When a value-identity fact is computed at a call site, wire it to
  the DOORS, not only to the binding builders - otherwise the fix covers one spelling of two.
  (6) Any per-`llvm::Function*` ledger must be dropped in `ForgetFunctionEscapeMemo`: the `auto`
  return retype erases the placeholder Function and LLVM recycles the address, so a surviving entry
  resolves a stranger's calls against this proof - and this proof REJECTS.
- **The 2026-08-11 va_arg C-boundary ruling**: borrowed pointers of every spelling remain legal in
  variadic slots, because a C vararg read is not retention. An owning temporary, move-returned
  value, explicit move, raw `new`, or owning struct rvalue in a variadic slot is a hard error that
  tells the user to bind it to an owner first. An owning struct bound to a local first remains the
  existing legal by-value case; plain non-owning structs remain legal; string values keep the
  existing representation-based string diagnostic. The guard must ask the unbound-rvalue question
  and include by-value owning returns; the pointer-only ledger is insufficient. No new serialized
  field is needed: the existing value-identity ownership ledger is sufficient.
- **The 2026-08-11 raw-union lifetime ruling**: unions follow C++ raw-union semantics. Their ABI
  contains no hidden active-member tag, and the compiler never synthesizes destruction or old-value
  release for a union arm. An explicitly written union destructor still runs. Managed alternatives
  belong in a wrapper struct with a separate tag and explicit cleanup; do not retry an in-layout
  discriminant or a compiler side table for raw unions.
- **The 2026-08-11 q11 global/static storage ruling** (landed; three issue files retired): owning
  types are LEGAL at global and `static` scope; an IMPLICIT consume out of such storage is an
  ERROR; explicit `move g` is the sanctioned spelling and RE-INITIALIZES the storage so re-entry is
  defined; nothing at global/static scope is destructed at exit; program-lifetime storage is the
  `thread_local` analog and re-initializes per entry. Chosen as Rust's model (statics are never
  dropped, moving out of a static is rejected, `Option::take` is the way out) over C++'s
  (`__cxa_atexit` teardown plus a silent `std::move` out of a global). Facts worth keeping:
  (1) **Measure before ruling.** The premise the question was first framed on - "globals are never
  destructed" - was FALSE: `unique T*` globals already implemented the Rust model in full while
  struct globals implemented the C++ one, and the ruling was really "which arm moves". A spike
  (`scratch/uniqglobal/`) settled in minutes what the issue files had left ambiguous for two rounds.
  (2) **The C++ static destruction order fiasco does NOT apply to CFlat** and must not be cited as
  a reason to change anything here: a global cannot forward-reference a later global (`Undefined
  variable`), and reverse-declaration destruction holds ACROSS IMPORTS, so dependencies always
  outlive dependents. Verified, not assumed. (3) `core/` was never at risk from the never-destruct
  point: `globalDtorOrder_` registration was already gated on `!currentSourceIsCore_` (plus externs
  and thread-locals), and static locals were already never destructed. Read the registration filter
  before estimating the blast radius of removing a teardown - the first estimate written into the
  bucket file was wrong and would have scared off the right decision.
  (4) **A ruling that contradicts ratified test legs is a maintainer call, not a fix-time one.**
  `test_move.cb`'s `rfld_global_*` and `oai_global_*` legs asserted the silent consume this ruling
  makes an error; they were converted to the `move` spelling with the maintainer's explicit
  re-ratification, and the old behaviour became `expect_error` legs. Surface the conflict and stop;
  do not weaken the legs to make a ruling land.
  (5) The re-entry crash was NOT global-specific. `move` of a `string` zeroed only `_ptr`, leaving
  `_len` stale, and the move-argument copy path then memcpy'd off a null buffer - reachable with no
  global at all (`string s = default; sink(move s);`). Two fixes: full-zero the source for
  program-lifetime storage, and treat a null `_ptr` as nothing-to-copy at the sink. When a bug is
  filed against one storage class, check whether the mechanism is storage-agnostic first.
  (6) A global carries NO `CallerName` (`GetGlobalVariableNV` sets none) and has no
  `stackNamedVariable` slot, so any per-binding ledger silently no-ops on globals. Both q11 guards
  had to key on the STORAGE pointer and recover the spelling from `GlobalVariable::getName()`.
  The borrow-taint ledger is deliberately per-FUNCTION (cleared at every function entry): a global
  binding is program-wide and this walk is not control-flow aware, so keeping the fact across
  functions turns a local false rejection into a program-wide one. Cross-function `delete` stays
  accepted - unknown accepts.

- **q12 - the last-segment shell fallback, removed (2026-08-12).**
  `AnyGenericTypeTemplateNamed` accepted any bare spelling matching the LAST DOTTED SEGMENT of a
  namespaced template key, so a `Box<int>` declared nowhere at the use site compiled clean while
  its non-colliding twin `Nope<int>` reported `unknown type`. The clause is gone.
  (1) **The accept set was the whole question, and measuring it settled the fix in one pass.**
  The issue file predicted the obvious narrowing could not be separated from the ratified tests by
  scoping alone. Measuring first showed why that was over-cautious: bare-from-inside-the-declaring
  namespace and bare-from-a-nested-namespace both resolve through the ENCLOSING-namespace walk
  (`ResolveGenericTemplateBase`), a different clause entirely, and both still run correctly with
  the fallback deleted. The fallback served only file-scope and SIBLING-namespace spellings, which
  are exactly the bug. Do not infer a clause's accept set from the tests that happen to exercise
  it - measure which clause each accepted spelling actually reaches.
  (2) **Silent accept was only ever visible in an UNUSED parameter position.** A bare namespaced
  generic in a local declaration, a return type or a type argument already rejected - with
  "type 'Box__i32' is incomplete here (its layout is not available at this point)", a message
  about layout for a type that does not exist. Removing the fallback replaced all of these with
  `unknown type 'Box__i32'` too, so one deletion fixed the silent accept AND a misleading
  diagnostic on three other positions.
  (3) **RE-RATIFIED, with maintainer authorization:** the three
  `err_namespaced_generic_iface_*` tests moved from `Unknown identifier 'Width'.` /
  `'Tag'.` to `unknown type 'IV__i32'` / `'IV2__i32'`. The old wording was itself a symptom - the
  shell made the compiler blame a phantom METHOD on a type nobody declared. Each file carries the
  re-ratification note next to its changed expectation.
  (4) The working spellings, all pinned as value legs in `test_generics.cb`
  (`testNsgNamespacedGenericSpellings`): bare inside the declaring namespace, bare inside a nested
  namespace, bare through a by-value parameter within the namespace, qualified `NS.Box<int>` from
  file scope, and a `using` alias. They pass identically on both binaries by design - they are the
  must-still-work set, not regression legs; the regression legs are the two new `expect_error`
  blocks, which produced NO diagnostic at all pre-fix.
- **q14 - simd outside declarations, and the three closure-suffix sites (2026-08-12).**
  (1) **One decode point beats four copies.** `simd<T,N>` was recognised only in
  `ParseDeclarationSpecifiers`, so the cast target, lambda parameter, tuple element and closure
  signature component each reported `unknown type 'simd<float,4>'`. All four are NAME-keyed
  lookups, so decoding the spelling inside `GetType` (`DecodeSimdSpelling`, splitting on the LAST
  top-level comma since the element type can itself carry brackets) fixed all four at once. Do not
  add a fifth copy of a special form's recognition; find the funnel every position shares.
  (2) **A borrowed diagnostic can be actively wrong.** The generic pointer-to-fixed-array message
  steers to `T*` - "a fixed array decays to a pointer to its first element" - but `simd<T,N>*` is
  not a supported type either, so the advice was impossible to follow. simd got its own wording.
  (3) **Check the PREDICATE against the grammar, not against the spelling.** The simd branch's new
  pointer-to-fixed-array guard tested `declType.Pointer` (from `declSpec->pointer()`) and never
  fired: a trailing `*` after `[N]` is an `arrayPtrSuffix`, not a `pointer`. The local spelling was
  misdiagnosed and the FIELD spelling was accepted outright. Measured against a non-simd control
  (`int[2]*`, correctly rejected in both positions) - which is what exposed it.
  (4) Two stale claims in the issue files, both found by measurement: cell (d) `simd<T,N>[]` was
  already rejected with a good message, and the `sizeof`/tuple item's stated blocker had already
  been fixed. Re-measure a filed issue's cells before implementing its fix direction.
  (5) The closure-suffix cells were "unreachable, so unfixed". Adding the guards at the funnels
  that skipped them (`ResolveTypeArgEntry` for the `[]` suffix, `ResolveSigComponentCodegen` for
  the fat pointer) costs nothing and makes all three sites agree; the thin `function<T>` spellings
  stay accepted in both cells, which is the half that has a working lowering.
- **q15 - nested lambda expected-type leak, and the null-callable ruling (2026-08-12).**
  Two members, one fix and one ruling.
  (1) `lambdaExpectedType` is ambient parse state, so a literal nested inside another literal's
  body read the ENCLOSING literal's return type. Two faces, both measured: a void-bodied inner
  literal invoked and DISCARDED inside an `int` outer was rejected with "Lambda '__lambda_1'
  missing return statement", and a value-returning inner literal in a `void` outer was rejected
  with "cannot return a value from a function whose return type is 'void'". The fix threads the
  destination type (`declExpectedType`, any type - not just a function pointer) from the
  declaration site, and the postfix path derives an immediately-invoked literal's return type
  from how ITS call result is used: `ResultUse::Discard` declares void, a value context declares
  the destination type, and anything else inherits as before.
  (2) **Do not install a restore guard unconditionally on ambient parse state.** The first
  attempt wrapped `lambdaExpectedType` in a `LambdaExpectedTypeRestoreGuard` for every postfix
  primary, which undid a legitimate side-channel write the primary makes for the SUFFIX walk and
  broke three ratified error tests. The guard has to be `std::optional` and constructed only on
  the branch that actually overrides.
  (3) **RULED: ownership rides the synthesized signature, and the two body spellings must
  agree.** The first attempt applied the destination type to a BLOCK body only, so
  `return ((int y) => { return y+1; })(x);` was legal while its `=> y+1` twin still reported
  "cannot infer the return type of lambda". The carve-out was papering over a scope bug: inside a
  lambda body `declExpectedType` still named the ENCLOSING declaration, so a nested
  `Lambda<int()> n = () => (() => expr)();` handed the inner literal `Lambda<int()>`. Fixing the
  scope properly - the body installs THIS lambda's return type, cleared when inferred - let the
  carve-out and its two flags go, and both spellings now agree. The synthesized context carries
  `FuncPtrReturnOwned`/`FuncPtrReturnAlias`/pointer depth, not just the type name; a `unique`
  destination is an owning LOCATION whose filling return spelling is `move`, so both map to Owned.
  Two ratified legs were re-ratified as a consequence: the bare `return <iife>` spellings in
  `err_return_value_from_void.cb` and `err_lambda_expr_temp_escape.cb` are now legal and were
  moved to an OPERAND position, and `err_void_closure_call_consumed.cb`'s `vccIife` now reports
  the contextual return type instead of the consumed void. Still rejected, different blame.
  (3a) **A destination type describes the WHOLE expression, never one operand of it.** Letting
  `declExpectedType` descend into binary operands typed the literal in
  `string s = "n=" + (() => 2)()` as `string` and produced a MODULE VERIFICATION FAILURE - a
  crash-class regression a passing suite did not catch, found only by probing the mismatched
  spelling by hand. Every binary/ternary level now withdraws the context unless it is a pure
  pass-through (`DeclExpectedTypeGate`). When adding an ambient typing context, enumerate the
  positions where the destination genuinely IS the sub-expression's type, and gate everywhere else.
  (4) **RULED: `nullptr` into a VALUE-typed `function<T>` is accepted UB, WORKING AS INTENDED.**
  Same class as C's `void (*fp)(void) = NULL; fp();`. No compiler change; do not re-file it or
  add a construction-site reject. The pointer (`function<T>*`) and view (`function<T>[]`)
  spellings stay accepted and inert, pinned by `test_function_ptr.cb`'s shape-gate accept legs.
  (5) Out of scope and still open: `auto g = (int y) => { return y; };` at ANY scope reports
  "cannot infer the return type of lambda" - an `auto`-bound literal gets no context. That is a
  separate documented limitation, not this leak, and inside a lambda body it surfaces as the
  downstream "unknown function 'g'".

- **q13 - per-element initialization, and the fold that ate a side effect (2026-08-12).**
  (1) **RULED: element initialization runs ONCE PER ELEMENT, for every spelling and every element
  type.** The seven-spelling family disagreed with itself and no spelling was obviously canonical:
  scalar `= default` ran a field initializer once, `S[2] a;` and `= {}` ran it ONCE and splatted,
  `S[2] a = default;` ran it ZERO times, and `new S[2]` and the dtor-bearing spellings ran it N.
  C++ settles it - `S a[N]` constructs N times - and the maintainer took that rule. The named
  OVERRIDE split (POD once per array, owning once per slot) went the same way: C++ has no spelling
  that replicates one initializer across an array, and its nearest form writes the initializer per
  element, so N is the C++-shaped answer there too.
  (2) **A value-replaying fold must screen the callee for effects.** `FoldConstructedValueToConstant`
  admitted any single-BB non-declaration call whose return value folded, so
  `struct S { int k = bump(); }` folded to the constant 7 and `bump()`'s store ran ZERO times.
  Screening `mayWriteToMemory` (recursively, treating an unresolvable callee as effectful) makes
  the fold decline and the caller emit real per-element construction. The screen is also what lets
  the constant path stay: a fold that survives it provably has nothing to run N times, so
  replicating it is observationally identical and the single store is kept.
  (3) **Admit on PROVENANCE, not on GEP shape.** A raw `new T[n]` element read is a ONE-index GEP -
  the same shape as a `T[]` view element and as `list`'s own `_data[i]` internals, which must stay
  copies. Reusing `RawHeapBaseIsNewArrayLocal` (the GEP's base is a LOAD of a local holding a
  `new T[n]`) admitted exactly the raw-heap case and fixed the double free (rc 134 -> rc 0,
  one destruction) with no container fallout.
  (4) Two claims in the filed issues were STALE and one was inverted: the read-temp-only repro no
  longer flushed a destructor, and the named-override issue's title said the POD arm was the
  correct one when the OWNING arm was already doing what the ruling chose. Re-measure before
  implementing a filed fix direction.

- **q06 - implicit consume through a borrowed POINTER parameter, and the `&param` launder (2026-08-12).**
  RULED: move required, move allowed. Three lessons.
  (1) **The remedy has to be measured, not assumed.** The first cut applied the ruling to POINTER
  fields too, and the sanctioned spelling dead-ended: `Resource* taken = move c->item; delete
  taken;` is still rejected downstream, which is q10's ruled-DEFER territory. A guard whose named
  remedy does not compile is worse than no guard. The ruling was narrowed to owning-VALUE fields
  (`FieldIsOwningValue`), where `move w.b` demonstrably works.
  (2) **A method's implicit receiver is a borrowed pointer parameter too.** The guard fired on
  `this.field` inside a method, which the issue file explicitly ratifies as ACCEPTED - the ruling
  covers WRITTEN parameters only. `BorrowOriginIsMethodReceiver` compares the borrow origin
  against the enclosing symbol's first parameter rather than trusting the flag alone.
  (3) **`&param` launders the field path past the ROOT WALK, so the fact must ride the binding.**
  `Wrap* p = &w; Box o = p.b;` roots at the LOCAL `p`, so `RootIsBorrowedByValueParam` was false
  and the double-free stood (measured rc 134, pre-existing). The fix records
  `PointsToBorrowedByValueParam` on the pointer local at the `&` site and reads it at the field
  access. Two measurement traps on the way: the storage lookup MISSES for a loaded pointer
  (`FindVariableByStorage` returned null while the base's own NamedVariable carried the flag - test
  BOTH), and the shared diagnostic then named `p` "a borrowed by-value parameter", which it is not.
  A laundered path needs its own wording: the parameter that owns the storage is not nameable at
  that site, so the message must not invent a `move p` remedy.

- **q18 - Windows UI font variants, GDI canvas input, and dark trackbars (2026-08-15).**
  (1) The OS input-routing layer stays manually verified; do not add a test file. Re-verify XAML
  with `SendInput`/`mouse_event` against a foreground window, and Win32 with real messages plus
  HUD readback. The GDI canvas host now also routes real OS input; this is a new settled ruling.
  (2) Touch-screen pinch remains deferred: there is no touch hardware, so ctrl-wheel is the only
  verified pinch path. (3) Canvas re-rasterizes every reconcile by design; a dirty/revision flag
  was deliberately rejected as a public API change. (4) WinUI DPI/rendered-pixel oracle remains
  blocked on WinRT delegate projection because `RenderTargetBitmap` is asynchronous; PrintWindow
  cannot capture WinUI DirectComposition content. (5) Win32 font variants need per-window GDI
  ownership and per-control caption ink; a single themeText predicate is insufficient after a
  re-sync or theme flip. Trackbar channel/ticks use dark NM_CUSTOMDRAW parts while the thumb
  stays default-themed.

- **delete-borrow-via-named-local, closed sub-cases (2026-07-19..21; issue narrowed 2026-08-21).**
  Recorded here so the issue file holds only the open bare-`list<T*>` provenance case. Do not
  re-investigate: (1) `delete l.get(0)` / `delete l.take(0)` on the call result directly is
  rejected (null Storage, decidable at the delete site). (2) `list<unique B*> l; B* g = l.get(0);
  delete g;` is rejected by carrying element ownership on the accessor's monomorphized return
  type (`TypeAndValue.IsBorrowOfUniqueElement`, `--init` key `"bue"`) into
  `NamedVariable.BorrowsOwnedElement`, consulted ONLY by the delete check; the discriminator is
  "does the container own the element", not "came from an accessor". Regression:
  `Test/errors/err_delete_borrowed_owned_element.cb`. (3) Reassignment (`g = new B();`) clears the
  borrow tag. (4) Opt-in `list<alias T*>`: `alias` is a legal generic type ARGUMENT again, a
  distinct type from `list<T*>` (mangles `alias_`); every accessor result, including `take()`'s
  plain-`T` return (gate is `substAliasArg`, not the return spelling), carries
  `IsBorrowOfAliasElement` (`--init` key `"bae"`) and rejects `delete`. Regressions:
  `err_delete_alias_borrow.cb`, `err_alias_type_arg_rejected.cb`, positive leg in
  `test_list_ownership.cb`. Known residuals: the diagnostic says "its container" (no variable
  name); borrow-ness is re-projected per accessor rather than riding the result's own type;
  `queue<T>.dequeue()` not aligned.

- **Add-site rule: an owning local needs `move` to enter a BORROWING container (2026-08-21,
  `fix/add-owning-local-needs-move`).** `list<T*>` / `dictionary<K,T*>` / `queue<T*>` /
  `stack<T*>` carry no ownership policy, so `l.add(p)` with `p` a live owning named local is now
  rejected at the ADD (not tainted for a later delete - that was reverted approach B, and a check
  that only catches the same-function shape is false coverage). Guard:
  `IsBorrowingContainerElementSink` (receiver is a generic instantiation whose base name is one of
  the four containers, method is one of `add`/`set`/`insert`/`enqueue`/`push`, element parameter is
  the LAST one and is a BARE pointer - `unique`/`alias`/interface/value all answer false) plus
  `RejectOwningLocalIntoBorrowingContainer`, which rejects only a PROVEN owning named local of this
  frame (alloca storage, no `FieldName`, not a parameter, not moved, not `unique`-declared).
  Everything unproven accepts. **Two things were load-bearing and must not be "fixed" back:**
  (1) `hashset` is OUT: its `add(alias T value)` declares a borrow and it has no pointer `move`
  overload, so the diagnostic would name a remedy that does not compile. (2) `move` into a
  bare-pointer element slot had to become LEGAL in the same change - master rejected it with
  "move transfers nothing", so the remedy the ruling names did not exist. Both the diagnostic
  suppression and the actual transfer (null the source + `MarkVariableMoved`, via a
  `movesIntoBorrowingElement` leg in `ApplyMoveParamTransfer`) are gated on the same predicate,
  and `ApplyMoveParamTransfer` gained a `calleeIsMethod` argument that only the direct-call path
  passes so no other call site can reach the new leg.
  **A `unique` LOCAL is deliberately excluded, and that exclusion is what keeps the
  borrow-collection idiom alive.** `unique Res* p = new Res(); l.add(p);` is the sanctioned
  spelling for "owned here, borrowed by the container"; the qualifier lives on the DECLARATION
  (a read hands out a plain pointer), so the guard recovers it with `FindVariableByStorage`.
  Three suite files asserted the borrow semantics with a BARE owning local and had to move to the
  `unique` spelling (`test_list_ownership`, `test_generics`, `test_collection_leaks`, 7 sites) -
  every assertion survived verbatim, since a `unique` local frees exactly once at scope exit
  instead of at an explicit `delete` (an explicit `delete` of a `unique` local is itself an error).
  Residual, filed: `Bag.put(p)` across a function boundary still dangles - inside `put` the
  argument is a borrowed parameter.
  **Origin gate (name matching alone was a bug).** The four base names are matched only when the
  TEMPLATE was declared in a core library file: `GenericTemplateState::coreGenericTemplates` is
  filled at template registration in `MainListener::ParseStructDefinition` /
  `ParseClassDefinition` when `currentSourceIsCore_`, and rides the `--init` round-trip as a
  per-template `"core"` flag (a warm cache never re-reads the core sources). Origin follows the
  DECLARATION, so a core `list<T>` monomorphized in a user file is still core, while a
  user-defined `stack<T>` or a namespaced `mylib.list<T>` (matched on the QUALIFIED key) is not.
  Accept legs in `test_list_ownership.cb`.
  **The marker is authoritative: a user re-registration must erase it, not just skip setting
  it.** `coreGenericTemplates.insert(name)` only ever ran when `currentSourceIsCore_`, so a user
  file re-declaring a GLOBAL template with a core base name (e.g. a bare `struct list<T> {...}`,
  reachable any time core is transitively imported) overwrote `genericStructTemplates[name]` but
  left the stale core flag standing, so the add-site rule kept treating the user type as the core
  container. Fixed by making both registration sites symmetric: `insert` when core, `erase`
  otherwise - confirmed safe against the `--init` warm-load ordering (`registerLazyTemplates`
  seeds the flag before any user file is walked, so a later user registration still erases it).

## A container's fresh `new T[n]` buffer is default-CONSTRUCTED, not empty (2026-08-22)

- **The measured root cause was NOT the filed one.** The issue guessed that `list<T>`'s destructor
  skipped the element destructor for a `unique`-owning element. It does not - `_releaseAt` runs the
  full element destructor for every live slot. `leaks --atExit` put all four leaked allocations in
  `_grow`'s `new T[newCap]`: the buffer's slots are DEFAULT-CONSTRUCTED, so an element type whose
  construction acquires (`unique Counter* p = new Counter();`) hands the container a buffer of LIVE
  values. Every container slot store assumes an EMPTY slot and drops no old value, so each store
  stranded the slot's constructed value and every never-filled tail slot was stranded at teardown.
- **The compiler's container-slot contract is deliberate and stays.** `MainListener_Expressions.cpp`
  Part 6 does NOT drop-old on a single-index GEP store, because `list.set` already does
  `_releaseAt` then `_placeAt`; adding a drop-old there double-destructs. The EMPTY half of that
  contract is the CORE library's obligation, and it was simply unmet. Fix: `_drainFresh` drains a
  freshly allocated buffer once (`_ = move buf[k]`), skipped under
  `if const (!is_primitive(T) && !is_pointer(T))` since those slots are plain zeroed scalars.
  Applied to list, queue, stack, dictionary (both arrays), hashset, channel, spsc_queue.
- **`array<T>` needed no change and must not get one.** Its destructor uses `delete[_len]`, which
  runs the element destructor for EVERY slot including the never-set ones, so its buffer was always
  accounted for. Measured 0 leaked pointees before and after.
- **A destructor-count leg can encode the leak it was written next to.**
  `test_list_ownership.cb`'s "list<Val> dtor count" asserted 2 for a `list<Val>` holding one
  element - correct only while the four constructed buffer slots were never destructed. The
  honest number is 6 (5 default constructions + 1 memberwise copy), and the leg now asserts the
  ctor total beside it so the accounting is visible. Do not "restore" it to 2.

## Bond and ownership do NOT extend through varargs (ruling 2026-08-23)

A value passed in the `...` tail of a variadic call carries neither its bond nor its ownership
into the callee: the compiler does not diagnose a bonded closure (or any bonded / owning value)
handed to an `extern f(int, ...)`, and it must not start to. Varargs are an opaque C boundary,
like a raw pointer; the caller is responsible. Reviewer-found "bonded closure through varargs
escapes" (after d730964) was filed as a p3 and withdrawn on this ruling - do not re-file it, and
do not add a fail-closed check for the variadic tail.

## Cocoa cell-based NSTableView: verify on a real display, not just the headless host (2026-08-24)

From the mempress macOS port. Three AppKit behaviors that the ui_test headless host does NOT
reproduce - a fix that passes the driver suite can still be visibly broken in the real GUI:

- **Big Sur's "automatic" table style resolves only when the view reaches a display.** In the
  headless host `intercellSpacing` read back as the 3pt we pinned; on screen the style re-tiled
  to the inset look with ~17pt spacing and pushed columns past the clip view. Pin
  `setStyle: NSTableViewStylePlain` (guarded by respondsToSelector:) AND compact spacing; then
  measure the tiled width and absorb any residual excess in the last column. Formula-based
  spacing math kept missing (tile overhead was neither gap*(n-1) nor gap*n) - measure, correct,
  re-measure.
- **`NSCell setImage:` on a text cell CONVERTS it to an image-type cell and the text vanishes.**
  This was latent in the row-icon path until the first cocoa app supplied real icons. Cell-based
  tables show icon + text only via an attributed-string NSTextAttachment in the column-0
  objectValue.
- **`reloadData` on every render kills scrolling.** The 1 Hz app refresh re-entered
  LISTOP_SET_ROWCOUNT -> unconditional reloadData, stuttering in-flight scroll gestures.
  Reload only on a count CHANGE; same-count refreshes use setNeedsDisplay:, which re-queries
  the dataSource for visible cells anyway.
- **`TIFFRepresentation` of a modern .icns NSImage serializes every page (~74 MB) and takes
  seconds.** Never do it on the UI thread per cache miss. Rasterize through a 32px
  CGBitmapContext (`CGImageForProposedRect:` picks the page; CG converts the half-float
  samples modern icon pages decode to).
- **NSTextAlignment uses the UNIFIED TextKit numbering on modern macOS: center=1, right=2.**
  The legacy AppKit values (right=1, center=2) render swapped. A right-aligned header with a
  sort chevron LOOKS centered - screenshot a chevron-free column before trusting the mapping.

## The ForwardRefScanner must NEVER compute a struct layout (ruling 2026-08-27)

Context: LLVM 23 tightened `FunctionType::get` - an opaque (body-less) struct is not a valid
by-value PARAMETER type and now asserts, where an assertions-off LLVM silently accepted it.
`ForwardRefScanner` registers signatures before any struct body exists, so core's
`move string toString(string_view self)` tripped it on EVERY compile, including a file
containing nothing but `extern int main() { return 0; }`.

- **Rejected approach - do not retry: having the scanner compute the layout itself.** Giving
  `ForwardRefScanner` its own field-walk so it can `setBody` early passes the full test suite
  while SILENTLY MISCOMPILING. `setBody` is one-shot (guarded by `isOpaque()`), and
  `StructType` is uniqued by identity, so the scanner's guess retroactively becomes the real
  type. A struct that the main pass lays out as `{ i32, i32, [24 x i8] }` (sizeof 32) came out
  as `{ i32, i32 }`, and `sizeof` disagreed with the emitted layout. The suite stayed green
  because no test compared the two. The reference branch for this attempt was
  `llvm-assert-scanner-reference` (ab046e9), deleted after this entry was written.
- **Why it cannot work:** the main pass's layout code depends on `ParseDeclarationList`,
  `activeTypeSubstitutions` / `activePackSubstitutions`, `ScanAndQueueGenericTypeUses`,
  `MemberLockFieldGroups` and the pending-instantiation drain - listener-walk state the
  scanner does not have. Any scanner-side layout is a guess by construction.
- **Sanctioned approach:** defer the FUNCTION TYPE, not the layout. Emit a provisional
  declaration (an `i8` stand-in for the offending parameter only), record it, and re-derive
  the real signature from the body the MAIN pass sets, replacing the provisional
  `llvm::Function` via the existing `.preabi` repair pattern.
- **An opaque struct is invalid only as a PARAMETER; it is legal as a RETURN type** and stays
  correct on its own, because `setBody` completes the very same `StructType` object.
  Substituting the return type too caused a real miscompile (`insertvalue` of `i8` into the
  aggregate's slot).
- **Verification rule this produced:** for any fix in this area, read the emitted IR type and
  compare `sizeof` against it. A green suite does not distinguish a correct layout from a
  guessed one.

## Benchmarking or IR-diffing the compiler: warm the core cache first (2026-08-28)

Both compile TIME and emitted IR depend on whether the core bitcode cache hits, and
`cmake_build.sh` redeploys `core/`, which rotates the cache-directory hash - so a build lands on a
populated dir (hit) or a fresh one (miss) more or less at random.

Measured with IDENTICAL source across two consecutive builds: `test_move` took 1.74s vs 1.30s, and
the emitted IR differed on 39/39 test files (global emission order - `@__FILE__` position - and SSA
value numbering; semantically equivalent). A cache miss re-parses core and builds the module; a hit
reconstructs it from bitcode.

So: run `cflat --init-local` after every build and before measuring, and confirm `-v` prints
`core bitcode cache: hit` on BOTH sides of an A/B. With that step the same comparison gave 0/39 IR
differences and timings stable to +/-0.02s.

A before/after IR diff without this warm-up is not evidence of anything - and neither is a
before/after timing. This cost most of a round: an agent reported a 1.64s -> 1.80s REGRESSION and a
clean IR diff; the truth was a 1.64s -> 1.29s improvement with identical IR. Both of its numbers
were cache-state artifacts, in opposite directions.

## Retiring the queue buckets: two triage lessons (2026-08-31)

`internal/issue/queue/` was deleted on 2026-08-31 - all 18 buckets (q01-q18) had landed and the
README itself said "No open buckets". The per-bucket rulings it carried were already folded into
this digest and into the surviving `p1`/`p2`/`p3` item files when each bucket was retired. Two
lessons from the 2026-08-11 triage session were recorded ONLY in that README and are kept here.

**A bucket summary that reads as an open question is a failure mode, not a neutral one.** Six
buckets were flagged as needing a maintainer decision before any fix work. Two of them (q06, q09)
turned out to need NO decision at all: the repo had already ratified the rule and the bucket file
had wrongly re-opened it, proposing an inversion that contradicted a ruling reached after three
abandoned attempts. Before presenting a design block, check whether a tracked record already
contains the answer - re-opening a settled ruling costs a full round and risks ratifying a
regression.

**A named blocker is a claim with a shelf life.** The q09 round deferred on a p3 blocker that had
already landed and been deleted. `python3 utilities/check_issue_refs.py` lists every reference
under `internal/issue/` to an issue file that no longer exists. Run it before deferring.

See also the governing rule for the guard family (unknown ACCEPTS; a false rejection is a blocker,
a missed dangle is today's behaviour), recorded above.

2026-09-03: Stage 1 changed type and function mangling from double-underscore separators to `$`.

## Landed 2026-09-03: the SLOT-MOVE rule (move-sink fed by a borrow)

Rule: binding an argument to a `move` SINK parameter is REJECTED when the argument is a borrowed
pointer/interface PARAMETER of the enclosing function, or a local that copied one directly. Covers
explicit `move x` and the implicit move of a bare argument. Guard lives in
`LLVMBackend_Overloads.cpp` in the parameter loop, right after the core-`unique<T>` blessed guard
(which is left ahead of it so its existing error tests keep their wording). Polarity is the guard
family's: unknown provenance ACCEPTS - the argument must have direct alloca storage, no FieldName,
no owning bit, and a proven parameter origin.

`BorrowedThroughField` is the load-bearing exclusion: `int* p = t->permutation;` is a copy of an
OWNING SLOT, not of the parameter, so it must not be reached (`core/sci/spatial.cb::kdtree_free`
is the witness - it was the only false rejection in the whole tree).

Moving out of an owning SLOT reached through a borrow stays legal and is the prescribed fix:
`sink(move parent->children[i])`, `sink(move _root)`, `_freeSubtree(n->children[i])`.

**A move out of a slot nulls the slot when the CALL RETURNS, not before.** This cost a bisect:
`_collapseEmptyRoot(node->isLeaf, move _root)` in `core/hpc/btree.cb` was silently zeroing `_root`
on top of the callee's own `_root = onlyChild`, so every `remove()` after the first root collapse
returned false (500-key ascending removal stalled at key 372). A callee handed a slot move can
never re-seat that slot itself - it must return the replacement and let the caller assign after
the call. btree was rewritten that way plus `move parent->children[idx]` /
`move parent->children[idx + 1]` at the two merge sites; the stale comments claiming `move` on the
PARAMETER is what makes `move node->keys[k]` legal were corrected (element-slot moves are legal
through any borrow; the `move` param only ever bought the `delete`).

Tried and rejected earlier by the issue file, do not retry: a destination-agnostic rejection at the
`move` expression (measured and disproved); splitting `move` into a separate gut-permission
modifier (there is no second meaning to split); a new opt-out spelling or forwarder modifier (both
offered to the maintainer 2026-09-03 and declined); exempting btree.

## Temp-unique-field escapes: the guard family is closed, and what it deliberately ACCEPTS (2026-09-03)

`p1/temp-unique-field-escapes-through-an-indirect-callee-or-an-unfollowable-return.md` is retired.
The last two closable residues landed today: a generic interface INSTANCE now has a closed world of
its own (every implementor registers under the mangled instance name, so the instance overrides the
template's uncertainty once instantiation is drained - the template itself never can), and an
interface call whose ARGUMENT is a candidate launder now carries that launder's conditions onto the
recorded entry exactly as the direct-call recorder does. Reject legs:
`Test/errors/err_temp_unique_field_iface_generic.cb`, `..._iface_launder_arg.cb`.

What remains is ratified ACCEPT, not unfixed bugs - the family's polarity is unknown-ACCEPTS:

- **`function<T>` dispatch has no closed world.** `f(makeBox().t)` through a function-pointer value
  dangles and compiles. Closing it needs a points-to analysis; do not re-open it.
- **The parameter returned back out of a local FIELD** (`Slot s; s.q = n; return s.q;`) stays
  accepted. Relaxing `ParameterMayReachReturn` to follow a load through a GEP was BUILT and MEASURED
  TWICE and false-rejects `int readResourceId(Resource* r) { return r->id; }` in `Test/test_move.cb`;
  the type-based refinement (pointer loads only) false-rejects `Node* getNext(Node* n)`. **Do not
  retry either.** Closing it needs field/offset awareness the walk does not have.
- **`kMaxRetainDepth` / `kMaxRetainUses` budget escapes** answer accept (12 nested passthru callees
  measured dangling). Deliberate.
- **Slot rule vs select-join polarity disagree by design.** `SlotHoldsOutlivingPointer` proves on
  ANY store into the address slot, while the join rule is ALL-of-arms, so the same program written
  as a slot and as a select gets different verdicts. Both directions are safe; reconciling them is
  unfiled work, not a regression.
- **Do not consolidate this into a "root provenance" rework.** These were separate mechanisms
  sharing one guard, and every one of them was fixed alone.

## Rulings 2026-09-03: HeapAudit stays AOT-only; ternary ownership mix is an error

- `--run` will NOT learn to resolve the C-backed HeapAudit module. Fixtures that self-audit run
  through `--heap-audit` on the AOT path; the issue `p3/run-heap-audit-jit-gap` was closed with
  no fix. Do not re-file.
- The uninitialized-array opt-out is spelled `init_capacity(n)` (HPC escape hatch), not
  `init_uninit`. Renamed in core/array.cb, doc/LANGUAGE.md, Test/test_core.cb the same day.
- A mixed owning/borrow `?:` join is a compile error, not a documented leak (see the issue file).

## Lesson 2026-09-03: provenance lives on NamedVariable at the producing site, never in IR sniffing

Member 8 (alloc-alignment holes, 458c6a9) went four review rounds because the first fix judged a
move's source by walking LLVM loads/stores and grepping the move expression's source text for a
dot. Review found a regression (a `move T*` parameter shape master already rejected) and three
residues, all because the IR shape differed from the sniffed pattern. The fix that landed was one
`bool AllocAlignKnown` on NamedVariable set in ParseMoveExpression from facts already in scope
there, consumed by the existing check; it closed every residue for free. Rule: a semantic check
that inspects `llvm::LoadInst` users or `ctx->getText()` to recover a fact the front end knew is a
review defect on sight - carry the fact on the NamedVariable / TypeAndValue from where it is
produced (and add it to the cache round-trip only if it lives on TypeAndValue).

Recurred the same day in the switch-label fix (q03 standalone): round 3 classified a bit-pattern
literal (`0xFFFFFFFF` folds to i32 -1) by `constExpr->getText()` and missed `case (0xFFFFFFFF):`.
The landed form records the fact in ParseNumberConstant (flag + bits + fold width on the listener)
and the label site compares its constant bit-for-bit against it. Two occurrences: the rule above is
now general, not a one-off - the text form of an expression is never the provenance of its value.

Same round also showed the store-side must be enforced before a slot's declared type can be
treated as proof: enforcing the drain side alone produced a false reject that master did not have.

## Record 2026-09-03: round-2 buckets q02 and q03 retired

Both landed every member the same day and their index files were deleted; this is the durable
part of what they recorded.

- q02 (generics / name resolution): shared root cause of members 1-3 was the scanner queueing a
  generic instantiation at scan time with the type spelling as written, before body-level aliases,
  `unique T*` rewrites, or an instantiation origin existed. Landed as per-body alias frames in
  BOTH pre-scans with the shared `FoldCompileTimeInt` deciding statement-level `if const`
  (4bfa4aa, 5 review rounds - the taken-arm binding was the hard part), origin-carrying
  `pendingInstantiations` (812d9bf), and the `ScopedLookupOptions` helper family (94ec41c).
  Measured and rejected, do not retry: a token pre-scan of template bodies for `T*`-with-view
  (false rejects on `T * n` products and dead `if const` arms); scoped-first resolution of
  function-pointer signature components at comparison time (false-rejects the
  "namespace-ambiguous pointee binds" leg and `ns_type_funcptr_pointee_visible`).
- q03 (standalone): narrow promotion (c56efdf), struct ternary ownership join as an error
  (8201425), switch labels with the bit-pattern flag recorded in ParseNumberConstant (9dc0e4a, 4
  rounds, see the provenance lesson above), enum members as case labels via
  `constFoldableGlobals_` (5b4947e), `init_capacity` poison fill gated on
  `__SANITIZE_OWNERSHIP__` with bool excluded (1fa4911). The un-gated IR must stay byte-identical
  to master for a sanitizer-only fill; that was the acceptance check.
- Spin-offs were re-bucketed as q04-q07 (all landed 2026-09-04; see the round-2 retirement record below); the pre-existing
  `--sanitize=ownership --run` teardown flake surfaced there, not from any q03 change.

## Record 2026-09-04: --run teardown flake was a DIBuilder use-after-free, not the sanitizer

`JitRun` moves module + context into the LLJIT, which destroys them at the end of the call;
`~LLVMBackend` deliberately `release()`s builder/module/context to leak them, but `diBuilder`
was never covered, so with `-g` its `TypedTrackingMDRef` maps untracked freed metadata (lldb on a
caught hang: MetadataTracking::untrack <- ~DIBuilder <- ~LLVMBackend). `--sanitize=ownership`
implies `-g`, which is the only reason it looked sanitizer-related. Landed af6814e: drop every
context-bound handle (DI state, `WeakVH` lists, the optimized-view cache module) before the JIT
takes ownership. Two lessons: (1) a flake that survives `MallocScribble` and libgmalloc can still
be a use-after-free - LLVM metadata lives in the context's bump allocator, so per-malloc guards
never see the read; catch a hang by backgrounding runs and attaching lldb to one that outlives
its budget. (2) `ResetForReanalysis` already stated the invariant ("nothing module-bound
survives"); a second site that moves the module out must maintain the same invariant - a shared
`DropDebugInfoState()` helper is the mechanical follow-up next time DI state is touched.

## Record 2026-09-04: round-2 queue retired (q04-q19), folder deleted

`internal/issue/queue/` is gone; what it recorded lives in the surviving issue files (each
carries its own ruling, deferral reason and scope additions) and here. Landed 2026-09-04, all
single-parent on master, each with a green host bar (791/0/8, examples 45/0 at the end):

- q04 e6f3521 (batch: float `!=` NaN, bool cast, lost-count text, symbol-dump sanitize flag);
  q07 af6814e (--run teardown flake, see the record above); q05 a078e02 (enum as a first-class
  type: `__int128` -> APInt, aliased backing, redefinition diagnostic); q06 139d415 (alias ->
  generic base, generic-function origin, `if const` folder leaves; verbatim candidate outranks
  the alias hop); q01 members 10-12 966e3d3 (alignment doors + pointer ternary join); 897c430
  (sanitizer-gated legs vacuous in the standard bar); 455c7e3 (delete of a proven borrow).
- q08 680d9e8a: NO implicit integer narrowing at a call argument; integer -> bool IS allowed
  (constants and non-constants) via `CoerceToBoolCondition`; one shared scoring point plus a
  fewest-bool-coercions tie-break in the implicit tier. Observed and accepted: enum -> bool via
  the backing type; `{f(double), f(bool)}` with an int picks bool (int -> double was never
  accepted); default `u8 v = 300` truncates like the declaration form.
- q09 e0afc3b3: `T*` with T an array view DECAYS to the element pointer (C-like, drops the
  non-alias trait; `&view` stays rejected); `return` converts under the ASSIGNMENT rules, so a
  scalar splats into `simd<T,N>` through the single `SplatScalarToVectorType`.
- q10 073f5948 + q12 d6b04e6f: view-of-pointer keys are `.v$.p$int` (view code first, element
  stars after); pointer aliases fold in every type-argument encoder; inference binds T from the
  declared argument name (`NamedVariable::InferSourceTypeName`); tuple import re-entry clears
  and restores the pack binding per drain.
- q11 d1952097: extern C prototypes follow the CFlat call rules at CFlat call sites (ruling:
  "CFlat source calling it should enforce the safety that C traditionally not"); a repeat
  declaration under a core name with a different llvm type is a conflicting-declaration error.
  Gaps filed: `p3/extern-redeclaration-conflict-gaps`.
- q13 d77dfdae, q15 5f693b7d, q18 6f5b380d, q19 30263a18: the array-view ELEMENT gate
  (`LLVMBackend::ArrayViewElementMismatch`, single definition, four doors). Depth axis always;
  lowered-type name axis for view destinations; plain `T*` destination keeps the byte-reinterpret
  decay; interface destination exempt only when SCALAR (no per-element rebox exists, multi-parent
  widening dispatched the wrong parent); a view `?:` join is stamped from its arms. Gaps filed:
  `p3/view-element-gate-diagnostic-gaps`, `p3/view-ternary-field-read-arm-unnamed`.
- q14 a09da972 + q17 9c92e66e: an instantiation abandoned under `expect_error` is sealed with
  `unreachable`, unregistered and renamed `<mangled>.abandoned` (internal, dropped at -O2), so
  the next request re-emits; core `printf` returns int and `MakeStdioSafeTLII` hides the ten core
  stdio names from SimplifyLibCalls (the printf -> puts/fwrite rewrite doubled program stdout-hook
  chunks). Gap filed: `p3/expect-error-does-not-cover-deferred-struct-method-instantiation`.
- q16 9ab7d502: scanner pre-registers SIMPLE pointer aliases in a mangling-only table
  (`manglingPointerAliases_`, peer of `manglingAliases_`, `--init` round-trip) so the forward
  shell name and the main-pass name agree. Gap filed:
  `p3/forward-template-alias-enum-or-namespaced-target-not-folded`.

Measured and rejected, do not retry: making every refused view-to-view overload pair a perfect
match so the element gate can speak (steals selection from `f(IS[])` and `f(void*)`; gate on a
LONE candidate instead); `eraseFromParent()` on a sealed abandoned body (still referenced by
outer sealed bodies and cached FunctionSymbols - rename + internal linkage); pre-registering a
pointer alias in the authoritative `typeAliases` table (made pointer aliases order-independent
for all resolution while pure renames stayed order-dependent); `return {}` on an inference
conflict (made the template invisible; keep the "no overload" text); recording alignment on a
reassignable `move T*` binding (unsound under conditional reassignment - reject instead).

Process lessons that changed an outcome: (1) an err leg placed in a file the host suite SKIPS is
vacuous - check the SKIP list before accepting a leg (q16); (2) accept legs must fail on the PRE
binary or they prove nothing (q16, five vacuous legs); (3) a "pre-existing false reject" claim in
a fix report can be the fix's own newly-unblocked door - re-run it on PRE (q19); (4) the
ff-merge chain never runs after `cd` into a worktree (three no-op traps); (5) batch mode ~25-35
min spawn-to-merge, full mode ~2 h with 2 fix rounds; (6) a reviewer's PRE must be the
worktree's base, not the main checkout's HEAD when master has moved (q18 caught itself).

Still unfiled language gap carried since round 1: no syntax for a deleted copy (blocks `Thread`
RAII and any future non-copyable type; recorded in `p3/thread-cannot-go-raii.md`).

## Ruling 2026-09-10 (revised same day): C spellings are ALIASES; primitive identity matches C++

CFlat ACCEPTS every multi-word C spelling (`long long`, `unsigned int`, `unsigned long`,
`signed char`, `long double`, ...) and adds `c8`/`c16`/`c32`/`wchar` with the C++ names
`char8_t`/`char16_t`/`char32_t`/`wchar_t` as aliases. LANDED 2026-09-10. User-facing alias table:
`doc/LANGUAGE.md` "Primitives". Identity table (one CFlat identity per C++ primitive):

| CFlat | C++ | MSVC | Itanium |
|---|---|---|---|
| `char` | `char` | `D` | `c` |
| `i8` | `signed char` | `C` | `a` |
| `u8` | `unsigned char` | `E` | `h` |
| `short` = `i16` | `short` | `F` | `s` |
| `u16` | `unsigned short` | `G` | `t` |
| `int` = `i32` | `int` | `H` | `i` |
| `uint` = `u32` | `unsigned int` | `I` | `j` |
| `long` | `long` | `J` | `l` |
| `ulong` | `unsigned long` | `K` | `m` |
| `i64` | `long long` | `_J` | `x` |
| `u64` | `unsigned long long` | `_K` | `y` |
| `longdouble` | `long double` (C++ template argument only) | `O` | `e` |
| `c8` | `char8_t` | `_Q` | `Du` |
| `c16` | `char16_t` | `_S` | `Ds` |
| `c32` | `char32_t` | `_U` | `Di` |
| `wchar` | `wchar_t` | `_W` | `w` |

`i128`/`u128` have no C alias; C's `__int128` binds to them inbound only. `wchar` is target-native
(16-bit unsigned on Windows, 32-bit signed on x86-64 Linux and macOS). The character types follow
the `u8`/`u16`/`u32` arithmetic rules (no C integer promotion) and differ only in identity.

Decisions taken while landing it:

- **C/C++ boundary is per header.** A C import stays width-mapped (`DWORD*` -> `u32*`,
  `wchar_t` -> `u16`); a C++ import maps by identity (`unsigned long` -> `ulong`,
  `char16_t` -> `c16`). `MapCTypeToTypeAndValue*` takes `cxxBoundary` with no default.
- **`(name)` where `name` is both a visible variable and a type is an ambiguity error**, not a
  cast and not a parenthesized expression. Rewriting the parsed cast into a binary operation broke
  precedence, pointer arithmetic, operator overloads and lambda captures - do not retry it.
- **`__int128` is not a CFlat spelling**; a grammar literal for it violated the soft-keyword rule.
- **`sizeof(name)` measures a visible variable over a same-named type**, as in C (an ordinary
  identifier in scope hides a type name) and as `typeof` does. `wchar` is the confirmed spelling.

This REVERSES the morning ruling ("one primitive, one word", multi-word spellings as errors). Do not
revive it. What survives from it:

- **An alias canonicalizes to one CFlat word and adds no identity.** `long long` IS `i64`;
  `f(long long)` + `f(i64)` is a redefinition. Only the character types add new identities.
- **Identity follows C++, not width.** `long` vs `i64` (LP64) and `int` vs `long` / `wchar` vs
  `c16` (Windows) are equal-width pairs that C++ mangles differently. Folding either pair loses a
  C++ type CFlat can then never name.
- **The real defect was position disagreement, not the spellings.** The alias table ran only in a
  template-argument position (`multiWordTypeSuffix` is reachable from `typeParameterEntry` alone),
  so `std.vector<long long>` canonicalized to `i64` while `unsigned int x;` reported
  `cannot find the type 'unsigned'`. Any alias mechanism must run in EVERY type position through
  one canonicalizer.

### The bug under `unsigned long`

`unsigned long` is the spelling a real header hits first, and no spelling reaches it today,
because the outbound primitive map at `LLVMBackend_CInterop.cpp:3195-3196` is wrong:

    { "long", "long long" }, { "ulong", "unsigned long long" }

CFlat `long` is `longBits_` wide (32 on Windows) but spells as an 8-byte C++ type. Measured:
`std.vector<long>` on Windows instantiates `?$vector@_J...` - `_J` is `long long`. So C++ `long`
(`J`) and `unsigned long` (`K`) have NO CFlat spelling at all, and `std::vector<DWORD>` on Windows
/ `std::vector<size_t>` on LP64 are exactly those types. The inbound map
(`LLVMBackend_CInterop.cpp:1174-1176`) compounds it from the other side: it lands C `unsigned long`
on `u32`/`u64`, never on `ulong`, so a member returning `unsigned long` reads back as `u32` and
re-spells outbound as `unsigned int` - a different specialization than it came from.

Correcting those two rows to `{ "long", "long" }, { "ulong", "unsigned long" }` makes `ulong`
(and its alias `unsigned long`) name C++ `unsigned long` at its real target width on both ABIs,
while `u64` keeps naming `unsigned long long`. Fixed 2026-09-10 as the first slice of the ruling
above.

### Any inbound type-mapping change must bump the C header disk-cache version

The header disk cache stores signatures ALREADY MAPPED (`SigToJson` / `TvToJson`) while records,
enums and aliases re-map on load, so a stale entry gives one import two answers. The build stamp
(ruling 2026-10-21) now invalidates it per build. Under `CFLAT_CACHE_BUILD_STAMP=0` the version is
still the only key, so any change to `MapCTypeToTypeAndValue*` output bumps it at BOTH the check
and the write (`version != N`, `j["version"] = N`) with a history line.

### Addendum: `int` follows the target by coincidence, not by construction (2026-09-10)

Checked while ruling on primitives. `long`/`ulong` follow the target correctly - `SetTargetLongWidth`
(`LLVMBackend_OwnershipTemps.cpp:57`) is driven from the resolved `--platform`, so cross-targeting
`linux`/`macos` from a Windows host measures `sizeof(long) == 8` while `win64` measures 4. Verified
by constant-folded `sizeof` in the IR on all three targets.

`int` has no such seam. There is no `intBits_`; 32 is hardcoded at ~40 sites (`LLVMBackend.h:986`,
`BitfieldStorageBits`, the scalar maps in `LLVMBackend_CInterop.cpp`). That yields the CORRECT
target-native answer today only because every supported target is LLP64, LP64 or ILP32, and C `int`
is 32-bit in all three. Adding an ILP64 or 16-bit target would need the seam built first - do not
assume `int` is parameterized the way `long` is.

Unrelated gap found in the same check: `--platform win32` cannot compile even a printf-only program
(`os.cb:475`, `VirtualAllocExNuma` overload assumes 64-bit arguments). The win32 target is not
exercised by any suite.

## Record 2026-09-16: generated C++ helper definitions must be weak

Persisting C++ type-request results (candidate probes and accepted-with-tolerated-error stage-2
entries, the fix that took the interop fixture from 45 s to 16 s warm) exposed a latent linkage
rule. Every `extern "C"` helper cflat synthesizes into a companion module (std::function ctor
helper, record member and destructor thunks, the three RequestGeneratedCxxWrapper shapes) used to
be a STRONG definition. Two companion blobs carrying the same helper only ever merged because
`AdoptCxxCompanionBitcode` dedups by blob hash and, live, the same source produces the same bytes.
Once entries can come from disk, the same spelling can be served by two byte-different blobs
(one per header group, or one live plus one persisted by another test in a parallel suite), and
the program link fails with `symbol multiply defined` - seen once as a parallel-suite flake in
`err_cpp_using_directive_ambiguous`. Rule: every generated helper is `__attribute__((weak))`, as
the function-template wrappers already were. `LinkCxxCompanionModules` demotes weak
companion-origin definitions to internal after the link, so inlining and DCE are unaffected.

Generic [cpp] structs must key every generated class, thunk and cache row on the monomorphized nameOverride; dependent template declarations must issue no C++ type request.
Reverse ABI thunk sanitization must preserve `$`, because generic instantiation identities use it.

Record 2026-09-26: On MS ABI, match an implicit derived dtor's emitted base call and prove `this` is unchanged before redirecting its symbol.
MSVC `unique_ptr<T, default_delete<T>>` maps to its one-argument identity; normalize once and preserve the original spelling for record lookup.
Harvest emitted member-template specializations from their selected declaration; classify only same-class `T&&` as move members.
An inherited virtual dtor slot can authorize `new Derived` so owning conversion reaches the base's virtual-dtor safety check.
- 2026-09-26: MSVC C++ interop needs reversible decorated-linkage wrappers and integer ranking by declared C++ spelling. Secondary-vfptr dispatch shifts both the vptr load and `this` by Clang's offset; for an unnameable virtual override, retry the declaring base and allow that matching fallback past derived-name hiding. Windows cleanup emission scopes a `funclet` default bundle to pad releases and restores it afterward.
- 2026-09-26: A virtual implicit MS ABI destructor may have no `??1` body even when its class's scalar deleting destructor is defined; binding `??_G(this, 0)` preserves the complete-object destructor shape. Constructor-overload selection has a separate compatibility path from ordinary `CxxReferenceArgumentMatches`, so trace the selector before changing call matching.
- 2026-09-26: A fixture that passes only on a warm header cache is a cold-cache crash in hiding: wipe `x64\Release\.cflat\cheaders\v<N>` before trusting a pass, and reproduce cold on an untouched HEAD build before calling it a regression. An error-free body can still name an INVALID record (a class template instantiated while a template argument was incomplete keeps its members' bodies), and a trivial destructor must never reach CodeGen; both assert in clang, so the error-reach walk refuses bodies touching invalid records and the member harvest skips trivial destructors.
- 2026-09-26: An opaque C++ reference guard must compare Clang-mapped foreign identities across typedef spellings and pass a confirmed same referent into the rvalue-reference lvalue check.
- 2026-09-26: Operator preflight must verify the registered `SourceName` and both operand bindings. A shared lookup bucket can contain a same-receiver assignment operator, which otherwise masks the built-in `operator bool` comparison for a vector-bool proxy.
- 2026-09-26: Objects go BEFORE archives on the lld-link line. lld extracts an archive member the moment an object leaves its symbol undefined, so a later object that defines the same symbol (a `.cpp` replacing `::operator new`, which msvcrt.lib carries as a plain object) is a duplicate-symbol error, not a replacement.
- 2026-09-26: In a live Interpreter the `isUsed` bit is group-wide: every specialization any earlier chunk instantiated hangs off the shared header templates with it set. A used-helper promotion that walks the shared roots and REQUESTS each hit puts every body the group ever emitted into every request's module, and a cache entry keyed on one request then links another program's `[cpp] struct` thunks. Walk only the request's own decls for forced emission; hand shared-root hits to CodeGen lazily (HandleTopLevelDecl, no address request) because CodeGen emits a free function only if it was handed the declaration. Symptom of the opposite mistake: `undefined symbol: std::_Bit_cast<...>` from an inline member body.
- 2026-09-26: A class that declares `operator&&` / `operator==` for its own receiver resolves through it, as in C++; the bool-conversion shortcut is only for a class WITHOUT one (vector<bool> proxy). The string overload of `CreateOperation` does not know `&&`/`||`; use the `Operation` enum.
- 2026-09-26: `Linker::Flags::LinkOnlyNeeded` cannot be iterated to a fixed point: appending globals (`llvm.global_ctors`) always link and drag their private initializer thunks in again on every pass, so the definition count never stops growing and static initializers duplicate. Merge first, then one LinkOnlyNeeded pass (see internal/issue/p3/cpp-interop-fixtures-gate-ci-wall-time.md).
- 2026-09-26: llvm::Linker links a linkonce definition only when the destination already NAMES it (`linkIfNeeded` returns early for an unreferenced linkonce). Linking companions into the program worked because cflat declares what it binds; merging them into an empty scratch module first silently drops every linkonce body a LATER blob calls, and the symptom is an lld `undefined symbol` for a plain inline ctor. Pre-declare the linkonce definitions in the destination before each blob.

## Lesson 2026-09-29: a fix that widens a shared route regresses the neighbours it did not name

Three landings in one timebox had the same round-1 defect. A fix routed MORE inputs through a path
built for the one shape the issue named, and reviewers found neighbours that had worked on master
and now broke:
- B17: the suffix identity (`1UL` -> `unsigned long`) was applied to every overload. Native
  same-width pairs such as `f(long)`/`f(u64)` then tied and were refused. Fix: gate it on
  `candidate.IsCxx`.
- B18: stripping parens sent every `(c ? a : b)` down the ternary route. Scalar arms into a
  converting ctor, and nested mixed arms, went from working to refused. Fix: parens take the route
  only when an arm is an assignment.
- B20: the const-twin lookup accepted a BASE class's twin (hiding broke), and the twin skip ran
  before the virtual-slot record (static dispatch, pure-virtual link failure).
Rule for briefs and reviews: when a fix changes WHICH path an input takes, name the old path's
other clients. The brief lists them as the accept set, and the review runs a master-vs-branch diff
over them (B17's 1056-cell native matrix, B18's 129 probes). A "0 diff vs master" line in the
report is what makes such a fix landable.

## Ruling 2026-10-01: std::move is kept beside the CFlat `move` keyword (landed with ST8)

Maintainer: KEEP `std::move`. The `move` keyword is CFlat's own (Rust-style, tracked by the ownership
analysis); `std.move(x)` is the C++ operation with C++ semantics. Both stay.

1. A C++ call whose result is an rvalue reference `T&&` to a C++ class (std::move, and by return type
   alone boost::move, eastl::move, MoveTemp, ...) is a move source in declaration init, assignment
   and `return`. Key on the return type, never on the name. The 3-argument algorithm
   `std::move(first, last, dest)` returns an iterator and is unaffected. As landed, clang selects the
   special member: a generated wrapper constructs / assigns from `static_cast<[const] T&&>(*src)`,
   cached per class and kind (RequestCxxXvalueTransfer / EmitCxxXvalueTransfer); never hand-roll
   the selection.
2. C++ semantics for the source: valid but unspecified, still readable (`unique_ptr` null). No
   CFlat "use of moved variable" diagnostic for `std.move` - that stays the `move` keyword's.
3. Specific diagnostics: `std.move` on a CFlat (non-C++) value is refused with a `move x` hint; a
   non-class `T&&` init refusal names the rvalue-reference result.

Companion ruling (2026-10-01 18:25, issue p2/cflat-move-of-cpp-class-mimics-std-move): CFlat
`D b = move a;` on a C++ class mimics `D b = std::move(a);` - same special member clang selects,
refused when deleted, const -> copy.

## Ruling 2026-10-02: lazy C++ bodies keep point-of-definition lookup by recovery parse (option b, landed with T3b)

LazyBodies (CxxIncrementalGroup) replays deferred inline bodies after the whole header, so a non-dependent call
could bind an overload declared AFTER the body's `{` (libc++ `__libcpp_wcschr` recursed into the later C++
`wcschr` overload). Rejected: (a) a per-body lookup view (too invasive), and rebinding calls in emitted IR (broke
template ADL and hidden friends). Ruled (b): detect the taint at replay, re-parse the group ONCE with every body in
place (exempt from the reparse budget - only that parse), persist the tainted keys in the import cache keyed by
header content so later compiles parse just those bodies in place on their first parse; warm = 0 parses.
Detector rules that matter: member bodies are measured from the outermost class `}`; builtins / implicit decls
and declarations inside the body itself never count; a callee's position is its earliest redeclaration
(primary template / member pattern); a later using-declaration counts.

## Ruling 2026-10-05: review findings are classified; escalate on recurrence, not round count

Replaces the fixed "after round 3, opus finishes" ladder. Fix box 2026-10-05 evidence: most NOT
CLEAN verdicts were adjacent gaps master shares (T50 P1/P2s, T49 P2, T45 third P2), not defects
in the fix; sending them back added rounds, and a tier switch cannot help with those.
Every finding is REGRESSION, INCOMPLETE (the change's claimed shape) or PRE-EXISTING. Only the
first two block; PRE-EXISTING is filed (unless a one-site twin of the fix). Same implementer
keeps going while each round clears its findings; from round 2 the main session adds a fix
sketch to the brief. A finding surviving one fix round -> sketch or opus (root cause unclear);
surviving two -> park or escalate. Reviewers state the class per finding.

## Ruling 2026-10-05: virtual-base conversions of unknown dynamic type convert (T26 refusal retired, landed with T50)

T26 refused converting a reference result, a dereferenced pointer or an alias parameter to its
virtual base ("needs the object's dynamic type"), because the static layout offset is wrong for
a more-derived object. T50 routes those conversions through a clang-generated wrapper
(__cflat_tobase_<hash>) that reads the vbase offset from the object, so they now convert like
C++. Ruled: delete Test/errors/err_cpp_virtual_base_conversion_unknown_dynamic_type.cb; its five
shapes are positive legs 50017/50018 in Test/test_cpp_interop.cb with clang's values. The
refusal text stays as the fallback where no wrapper can be generated (opaque member binding).

## Ruling 2026-10-09: C++ entities follow C++ qualified lookup under a CFlat-extended namespace (kept from T61)

`w` a C++ namespace, CFlat declares `namespace w.ext { ... }`: `w.ext.P` does NOT find C++ `w::P`
("cannot find the type 'w.ext.P'"), matching clang (`w::ext::P` is an error when ext lacks P). Under a
C++-rooted prefix only the exact member counts for C++ entities; CFlat entities under the same prefix
still walk outward. A CFlat-declared segment never re-enables the outward walk for C++ entities.
Spell it `w.P`. Never relax this to restore the pre-T61 walk.

## Ruling 2026-10-13: no implicit floating -> integer conversion; any -> bool stays implicit (landed with T151)
CFlat safety means less ambiguity. An implicit floating -> integer conversion is refused in EVERY position: declaration init, `=`,
compound `op=` (`i += 0.5`), array / brace / named-field elements, simd splats, field defaults, globals, bitfield stores, implicit
C++ converting constructors, std::function adapters, C++ conversion-operator results stored into an integer (return and call
arguments already refused). The explicit cast `(int)d` stays legal; a value test of C store semantics casts the whole expression
(`x = (u32)(x + d)`, never `x += (u32)d`). Implicit any -> bool stays legal everywhere, braces included ("most numbers have a zero").
Integer constants out of range in a native brace initializer are refused like clang (T119 folded in). Blast radius measured
before the ruling: 0 sites in core / examples / test_libs, 29 Test lines (T151 spike).

- **[cpp] struct field return through a borrow (RULED 2026-10-14, T173).** Inside a method, `return f;` / `return this->f;` /
  `return p->f;` of a non-copyable [cpp] struct field is REFUSED; the spelling is `return move f;`. cpp-struct-m10 ruling 4
  (transfer of a [cpp] type needs explicit `move`) governs [cpp] fields; q06's accepted implicit consume of `this.field` stays
  for native owning fields only. Same rule as T169 `return *this` / `return *p`.

- 2026-10-14 (T166, T182): classification by expression TEXT regressed twice in one box - T166 matched `&&` inside a string
  literal, T182 treated an implicit-this int field as the same-named global function (`functionTable.find(text)`). Decide from
  the parse-tree shape or the resolved symbol, in codegen lookup order (local/param, implicit-this field, global, function).
  Now a line in the common implementer brief; reviewers probe a same-named field / local for any name-based gate.

## Ruling 2026-10-15: owed rulings from fix box 2026-10-14b
Per-item detail lives in the named issue file; durable decisions here.
- Methods on raw unconstructed heap memory (T202: `NB* n = (NB*)malloc(..); n->set(f);` frees a garbage closure env) are
  UB, as in C++: the user constructs first (`construct_at`). No refusal, no skip path; closed.
- Unevaluated operands (`sizeof(helper(n))` etc.) run ALL diagnostics, ownership/flow included. The only exception is a dead
  `if const` branch, which behaves like `#ifdef`. p3 sizeof-operand-ownership-diagnostic-fires closed as intended.
- C++ ctor overload picks follow the no-implicit-narrowing-at-call-args rule: `CharSel(char,int)` /
  `CharSel(const int&, const char*)` with `int x; CharSel(x, 1)` is refused (clang narrows). Correct; spell `(char)x`.
- `alias` is for pointers; `string` counts as primitive, so `alias string` is an error everywhere
  (p3/alias-return-byvalue-param-leftovers-after-b21).
- Namespace lookup never silently picks wrong: C++ order, else refuse as ambiguous (qualify or import alias); a var and a
  function of one name in one scope are a redefinition (p2/namespace-global-var-shadowing-function-miscompiles).
- Last-use param `S y = s;` moves (compiler infers copy/move); no clang parity for that shape.
- `??` / join over unique fields: both arms maybe-moved, later reads refused until reassigned. Field re-init clears the
  moved mark on every consume path. Raw field -> unique slot by `=` refused like the declaration (assignment = declaration).
- Fewer-params lambda bind: env-free sources only (non-capturing value, named function); capturing needs `move L`.
- CFlat structs have no paren/copy-ctor init surface (`new S(mk1())` refused, use braces); parentheses never add a copy.
- On hold / open: btree `*out = namedAlias` (no btree work), union with non-trivial C++ member (maintainer researching),
  const-local array dimension (waits for enforced const-for-variables, the next feature).
- Heap array through `move T*` into a unique field (p2/unique-field-heap-array-through-move-param) stays ON HOLD; the
  2026-10-15 discussion (new[] not movable at a call site, `unique T[]`) is recorded in that file, not ruled.

## Ruling 2026-10-20: owed rulings from fix box 2026-10-16b
- Lowered struct (CFlat struct with a C++ class field): `move v` into a by-value parameter is a real C++ move-construct
  (lowering rule A; T130 and bridge legs stand), and a by-value L parameter is an owned copy, so forwarding it into a move
  sink is legal. p3 lowered-struct-move-sink-leftovers closed as intended; the T303 parked patch is not to be landed.
- A `Lambda<>` value never converts implicitly to thin `function<>` (assignment or `?:` join); spell `.toFunction()` and
  null-check. No provably-captureless exception.
- Sized class `operator delete(void*, N)` is recognized only when N is the target's size_t, as in clang.- A header defining a virtual dtor whose class-scope operator delete is deleted/private/ambiguous is refused at import,
  even if unused, as in clang (T333). Import-time refusals are tested by new `Test/errors/err_*.cb` files, not legs
  behind a shared import.

## Ruling 2026-10-21: cache entries are build-stamped by default (landed with T397)

The compiler build stamp (`cstamp`: cflat binary mtime + size) keys every persistent cache by default - C/C++ request and header
JSON rows, demand companions, `--init` core metadata. `CFLAT_CACHE_BUILD_STAMP=0` opts out; unset or any other value is on. This
supersedes the 2026-09-28 gate (flip only once cold cflat <= 1.1x clang cold). Trigger: a rebased fix worktree reused C++ entries
written by its pre-rebase exe and the T393 landing bar crashed test_cpp_interop twice (fresh cache: clean). It closed the lessons on replayed
failed-request entries and foreign-build `cheaders` false regressions (retired from this file 2026-11-06); both still apply
under `=0`. Cost: the first compile after any rebuild is cold; core bitcode stays cold until `--init` is re-run.

## Ruling 2026-10-21: issue bucket meanings and the ship gate

| Bucket | Means | Ship gate |
|---|---|---|
| `p1/` | compiler crash / assert / LLVM verifier failure from plain source, or silent wrong code in common, idiomatic programs | must be zero |
| `p2/` | silent wrong code (wrong value, double free, use-after-free, leak) that needs an unusual shape - aliasing through pointers, helpers, rebinds, rare C++ interop forms | fix, or turn into a located compile error |
| `p3/` | safe but imperfect: false-positive refusal, extra copy/move vs clang, missing feature with a clear error, poor diagnostic, perf gap | does not block |
| `p4/` | tracked, WON'T FIX: nothing in it matters to a developer writing ordinary code; the file gives the reason (maintainer 2026-12-24, was: small unratified feature) | does not block |
| `hold/` | a bug parked by the maintainer or waiting on a ruling (NEEDS RULING / ON HOLD); leaves `hold/` for its severity bucket once ruled | does not count against p1/p2 |

- A refusal with a correct located diagnostic moves an item from p2 to p3 (refuse first, refine later).
- Pre-existing finds from a review are filed by this table, not by default at p2: p2 only for silent wrong code.
- Compile-time parity is a perf target tracked outside the gate, in `internal/plan/cpp-import-compile-parity.md` section 7 (the p1 issue was retired 2026-10-21).
- Severity is measured on a verified master binary (see "On the baseline binary a severity claim is measured against").

## Rulings 2026-10-21/22: open-question sweep

- Verifier failure on a common shape is fixed, not refused: `p1/ctor-lambda-field-access-breaks` stays p1. A Debug-only LLVM/clang assert counts as p1 once reproduced on a fresh Debug exe.
- T396's refusal of `if (owned) sink(move p->f)` on a maybe-borrowed value is kept.
- `p2/interface-implementors-disagree-on-param-consume` (left hold/): the interface signature fixes ownership; an implementation consuming a non-`move` param is refused. Buildable.
- `p2/unique-field-heap-array-through-move-param` (left hold/): static rule - `new T[n]` cannot bind an owning `move T*` sink; keep `move T[]` sinks; exempt trivially destructible T; spike site count first.
- `p2/generic-alias-return-skips-signature-check` (left hold/): `alias` is T&; an alias closure param is a true reference (no by-value ABI copy), so `alias T pass<T>(alias T src)` is legal; Lambda<> in list<T> must keep working. Plan-sized (ABI). Repro uses inferred captures `(int x) => { return x + k; }`.
- `p2/alias-return-user-operator-arrow-local-field` (left hold/): refuse - member operator->/method on a frame-local receiver is frame-rooted for alias returns (extends the 2026-09-24 &ref() gate).
- `p2/statement-temp-escapes-via-out-param-or-global`: refuse void*/unrelated pointer joins in every context (call, decl, assign, return); explicit cast required, matches clang.
- `p3/union-cxx-field-brace-init-constructs-nothing`: refuse non-trivial C++ class members in CFlat unions for now (NYI refusal).
- `p3/method-on-global-receiver-consumes-field`: implicit consume of a this-field is refused in EVERY method; `move p` required. Count in-tree sites first.
- `p3/alias-of-call-result-field-leaks-owner`: refuse a raw pointer local bound into an owning call-result temporary's field; diagnostic steers to `alias`. LANDED T426 (ed6245401, ed6245401): applies to ANY raw pointer read or field address of an owning temp (the compiler cannot tell where a pointer field points), incl. pointer arithmetic; this supersedes the 312d202de allowance for a non-unique pointer field of a temp (`.borrow`). Main-session interpretation - maintainer may narrow.
- `p3/alias-return-byvalue-param-leftovers-after-b21`: refuse `alias string[]`, `alias string?`, alias of a using-alias of string (resolved on the type); generic alias T stays legal.
- `p3/cpp-return-named-local-implicit-move-and-byvalue-elision`: C++20 parity - return of a named local / by-value param tries the && overload first.
- `p3/chained-assign-raw-inner-into-unique-refused`: ternary into a unique behaves like if/else (declaration and assignment, selected arm consumed); borrow-returning calls refused on assignment like the declaration.
- `p3/same-scope-value-and-enum-same-name`: refuse with the T371 text.
- `p3/immovable-cflat-struct-factory-return`: allow by-value return of fresh operands (brace-init, default, same-type call, ternary of those) built in the caller's sret slot; named locals still refused.
- `p3/cflat-unique-dot-dispatches-to-pointee-member`: `.` on unique<T> resolves unique's own members first, then forwards to T.
- `p3/global-default-spelling-zeroes-without-the-note`: refuse a global whose default construction is not computable at compile time (all spellings); no zero-fill. About 20 in-tree sites first.
- `p4/global-string-array-view-initializer`: infer a hidden backing array for a file-scope view initializer. Ratified.
- `p4/fixed-array-length`: no `.length()` on fixed arrays; add intrinsic `countof(a)` (compile-time count, error on pointers/views); sizeof unchanged. Ratified.
- `p4/raw-string-literal-prefix`: Rust-style fully raw `r"..."` and `r#"..."#`, no interpolation, no escapes. Ratified.
- `p4/owning-nullable-string` + `T?` suffix: do NOT remove `T?`; finish the nullable feature as a planned feature tied into the safety checks; plan at internal/plan/nullable-types.md (T? == T* today except default-null; ~37 test lines, 16 compiler sites).
- `p2/cpp-byvalue-ctor-move-arg-source-not-nulled` (was hold): explicit `move f` of a `function<>` value NULLS the source at every sink (call arg, local, field, C++ ctor/call), like every other value type; fix once for all sinks.
- `p4/string-split-on-whitespace`: `split(string sep, bool removeEmpty)` overload. Ratified.
- `p4/string-functional-construction-spelling`: `string(ptr)` and `string(ptr, len)` are non-allocating borrows, same meaning as `(string)ptr`. Ratified.
- CLIBNAME (`p3/core-defines-externally-visible-libc-functions` + the o2 builtin-folding item): CFlat definitions of libc names are marked `nobuiltin`, so LLVM calls the CFlat body; users may still override libc names.

## Rulings 2026-10-24: main-session sweep of "needs ruling" items (maintainer may veto any line)
Ruled from existing direction (C/C++ meaning where CFlat has no safety reason to differ, assignment = declaration,
silent UAF never acceptable). Per-item detail and probes (scratch/rulings1024/) live in the named issue file.
- `p2/function-pointer-call-brace-argument-crashes` (T478): `&f` on a named function IS the thin `function<>` (C decay); `function<>* p = &f` refused with a drop-the-& hint; a `function<>*` always addresses a slot.
- `p3/function-type-unrelated-pointee-param-accepted` (T427): function types match exactly, `void*` is no wildcard pointee (LANGUAGE.md already says so); the int*/void* crossing leg and the "ambiguous void(void*)" err text are rewritten.
- `p3/owned-view-overwrite-and-unsunk-field-leak` (T472): disarm the local-aggregate own bit when a method can hand out a view/pointer into its object; the read-only predicate rewrite was a regression - restore master's.
- `p3/chained-assign-raw-inner-into-unique-refused` part 2 (T443): a parameter-borrow-returning call is refused on assignment into a unique like the declaration; the four accept legs that pin a non-owning `unique` become err_ legs.
- T442: untyped `return { ... }` is supported for EVERY CFlat struct, not only `[immovable]` (movable structs had no brace-return spelling at all). T449: closed by the no-narrowing-at-calls + exact function-type rulings.
- `p3/member-destruction-declaration-order`: members destroyed in REVERSE declaration order (C++; matches locals and globals). T368 control leg updated.
- `p3/moved-from-plain-struct-destructed-after-move-param`: a moved-from plain struct is dead - no second destructor (bitwise relocation has no valid shell to destroy). SUPERSEDED 2026-10-31 (maintainer): value dtors always run on the zero-filled source; see p3/moved-from-struct-leftovers-after-t490.md.
- `p3/array-of-non-default-ctor-elements-accepted`: by design - field initializers make every struct default-constructible; a ctor with arguments never deletes that (scalar form behaves the same). Document, then close.
- `p3/cpp-ctor-address-of-pointer-spelling-vs-clang`: `&p` is a `T**` value whenever any candidate accepts that reading (clang pick wins); the `T*&` slot binding is only a fallback.
- `p3/cpp-ctor-ranking-leftovers` item 3: no floating -> integer at C++ ctor args in any form (`new` = declaration = expression), reference parameters included.
- `p3/cpp-pointer-return-unrequested-specialization-not-retried`: no `a @= b` -> `a = a @ b` fallback on imported C++ classes; refuse as clang does.
- `p3/cpp-unique-field-move-from-field-refused`: a field path is a legal C++ move-assignment source (`h.w = move g.w`), like the CFlat twin.
- `p3/cxx-request-cache-trusts-equal-mtime-and-size`: accept the git-equivalent restored-mtime limitation; document in doc/CACHING.md.
- `p3/extern-redeclaration-conflict-gaps`: lowered signature is the linkage identity; same-lowering respellings are working as intended. Closed.
- `p3/c-flexible-array-member-leftovers`: `move` of an array member (fixed, zero-length or flexible) is refused - nothing to transfer.
- `p3/named-brace-init-partial-unwind` item 1: `T x = move *p;` keeps refusing a later read through `p`; only the diagnostic wording changes.
- NOT ruled here (needs the maintainer): T422 global default construction vs runtime-constructed globals, T438 `->` on unique<T> / name hiding, R9 heap array through `move T*`, `move R*` param reassign release, `return move p->f` of a non-owning field, `new` of a virtual-base class. Questions with recommendations: scratch/rulings1024/maintainer_questions_2026-10-24.md.

## Rulings 2026-10-25: maintainer answers to scratch/rulings1024/maintainer_questions_2026-10-24.md
- `p3/global-default-spelling-zeroes-without-the-note` (T422): NATIVE globals Rust-strict - refuse every non-foldable default construction (3 spellings), no zero-fill, no runtime construction; foreign C++ globals follow clang (dynamic init, declaration order). 3 in-tree sites to rewrite. Unparked.
- `p3/cflat-unique-dot-dispatches-to-pointee-member` (T438): `.` and `->` are one operator, identical resolution; own members first with STRICT name hiding on any struct with operator-> (no shape fallback); hidden pointee member via `(*u).m` / `u.get().m`. Unparked.
- `p2/unique-field-heap-array-through-move-param` (R9/T415): hold LIFTED for option 1 only - callee-side "adopted into unique<T>" parameter fact, call-site refusal on precise array provenance; `move T*` keeps the hidden count; runtime trap never default. `move R* m` reassigned by `m = new R()` releases the old value.
- `p3/cpp-implicit-self-move-field-return-refused`: `move p->f` of a non-owning value field through a borrow = plain copy, no nulling, any position.
- `p3/cpp-new-virtual-base-class-unsized`: stays refused.
- FYI items (T426 .borrow reading, T447 alias gap, alias-return item 3 hold, reverse member destruction, T443 part 2) stand as ruled on 2026-10-24.
- Second round, same day (scan of remaining "needs ruling" files): `p2/iface-return-dangle-via-calls-aggregates-and-rebinds` (R17): Rust lifetime elision - a non-owning call result borrows from every pointer argument + receiver unless the callee summary proves fresh/global/param N; heap aggregate carrying a frame alias is refused the same way. `p3/self-pointer-struct-return-not-in-place`: C++ guaranteed elision - every ctor- or dtor-bearing native struct is returned via sret and `new`-constructed in place; plan first. `p3/returned-pointer-from-call-result-field-temp-dangles` item 1: REFUSE a temp-field pointer passed to a callee that may store it in an outliving arm (mixed-select legs -> err_, both-local stays). `p4/cpp-header-unreferenced-global-initializers-skipped`: follow clang, run every harvested header global's dynamic initializer, budget-gated.


## Rulings 2026-10-27: main-session sweep of the box-4 leftovers (maintainer may veto any line)
Ruled from existing direction (bucket table 2026-10-21, "refuse first, refine later", C/C++ meaning where CFlat has no
safety reason to differ, Rust elision precedent of T522, a frozen accept-set changes only by deliberate ruling).
Probes in scratch/rulings_1027/; the veto list is scratch/rulings_1027/maintainer_questions_2026-10-27.md.
- R7 `p2/statement-temp-escapes-via-out-param-or-global` (T521): CONVERT the accepted leg Test/test_collection_leaks.cb:1021
  (`rkIndCallI`: `&(new PtrLeak())->v` into a `function<>` callee) to an err_ leg with the T521 r2 text "cannot pass an
  owning statement temporary to a callee whose retention cannot be proven". Same policy as T522: unprovable callee
  (C, `function<>`, fn pointer) fails closed; the escape is the one-line rebind the message names. Condition: the
  refusal fires on that leg ONLY - every other test_collection_leaks leg and the suite stay green, and the C-callee
  UAF + fn<> leak shapes become located errors (p2 -> closed by bucket rule B). Unparked for Luna.
- R16 `p2/delete-borrow-via-named-local`: CONVERT the accepted leg Test/test_list_ownership.cb helperDepth1 ->
  helperDepth2 ("two-level helper stores"). Measured on master: the ONE-level shape `helperStores(&l, p)` and the
  global shapes are already refused with "'p' still owns the object it was given ... stored element would dangle"
  (scratch/rulings_1027/r16_a..d.cb); the two-level explicit-pointer shape is the only accepted one and only because
  T507 froze it. Consistency wins: the fix propagates "param N stored into param M's container" through the chain
  using the T522 summary, and the leg becomes an err_ leg (the `helperStoresMove` / `unique T*` spellings next to it
  are the accepted replacements). No delete-time rule changes. Unparked.
- R21 `p2/string-copy-through-pointer-subscript`: NO runtime provenance. A `string` read through a `string*` subscript
  whose slot provenance is not proven at compile time (global base, implicit-this / `this->` field base, unproven
  `(*pp)[i]`) COPIES, as `std::string t = g[0]` does in C++ and as Rust refuses the move. Adoption stays an
  optimization for the proven raw-new shapes T413 already accepts. The leak this leaves in raw-new cases (p02, p04)
  is the raw `delete[]` of a `string*` array skipping element destructors, which is the real defect there and belongs to
  the raw-array desugar direction (2026-09-03), not to this row; file it as p3 at landing. Changed alloc/free counts
  (p08) are expected and the expectation is updated. Confirm before unparking (design line; see the veto list).
- Enum members are writable (`Band.High = 5`, `Band.High++`, `&Band.High` all compile and change the runtime value):
  a bug, p3 (safe but wrong; no idiomatic program assigns to an enumerator). An enumerator is an rvalue constant as in
  C/C++: refuse assignment, increment and address-of with a located error. Filed p3/enum-member-assignable.
- A SECOND bare file-scope `expect_error(...)` is never verified: the first arm is checked, a later arm whose message
  never appears still exits 0 (scratch/rulings_1027/two_expect_b.cb). Parser-level arms are unaffected (the
  reserved-word fixture still fails on a bogus message). No in-tree fixture is vacuous today; the hole bites the next
  one. p3, harness: every bare file-scope arm is verified when the next arm is set or at module end. Filed
  p3/expect-error-second-bare-file-scope-arm-unverified.
- trivial_abi by-value double destroy ("1702 2" vs clang "1702 12"): NOT reproduced on master cb5c3eb6e in six shapes
  (scoped local, unscoped, read-after-call, by-value param forward, `move x`, copied local; JIT and AOT all match
  clang; scratch/rulings_1027/ta*.cb). The r6 repro left with the t518 worktree. Not filed until a repro exists.
- LLVMBackend_CInterop.cpp:3288 matches `__closure_fat_ptr.dtor` by prefix: tighten to the T529 exact-name + numeric
  `.N` rule by sharing IsClosureHelperName (move it to a header). p3, one change, no new test file; a leg in an existing
  closure fixture with a user `_closure_fat_ptr` namespace covers it. Filed p3/closure-dtor-prefix-match-in-cinterop.
- 2026-10-27 maintainer: "Confirm all" - every line above stands as ruled, R21 included (copy on unproven read, no
  runtime provenance). R7, R16 and R21 are unparked; the veto list is closed.

## Design record 2026-10-28: call-temp field keep-alive leaks are accepted (T510 / RET510 / RET510c)

- A raw pointer read from an owning call temporary's field and passed to a callee the store walk cannot classify
  (Unknown: indirect callee, bound exhausted, address escape, integer cast, local container add, heap object freed in
  the callee) keeps the temporary alive and leaks it by design (d=0 where clang destroys at full-expression end).
  Proving None there would need container-aware summaries; do not re-file. Ternary-of-temps owners follow the same rule.
- `expect_error` matches the SOURCE-ENGLISH `LogError` format text, never catalog text (ruling 2026-10-31); the test.sh
  pseudo-locale discovery pass depends on it. Write expectations from the format string (`unknown type '`), do not re-file.
- A mixed owning/borrow `?:` join stays refused in every sink, argument position included (ruling 2026-10-31, from the
  2026-09-03 join ruling): clang accepts by copying the borrowed arm; CFlat never inserts that copy. Escape: both arms owning,
  or bind the join to a local. err_ternary_mixed_ownership.cb case (d) pins it; do not re-file.
- An imported file cannot see the importer's declarations, earlier or later (ruling 2026-10-31: an import is a module, not a
  textual include); "cannot find the type X" stands. C's `struct X;` forward declaration is not added. Do not re-file.
- A `depth` cap does not bound a walk that re-enters through a helper without a depth parameter: FindConstWriteCause calls
  ValueConstLevels / StoredConstLevels at depth 0, so nested `?:` pointer joins were walked exponentially (2026-11-01 ternexp,
  fixed with a per-query memo). Look for re-entry before blaming the parser.
- Native arithmetic result types (RULED 2026-10-31, from the retired arithmetic-result-names issue): follow C's usual arithmetic conversions (`s + s` is int, shift = promoted left operand, same-type ternary keeps the type, pointer difference is ptrdiff_t); C spellings are aliases of the fixed-width types, so a name is never a ranking matter; `long` follows the target. Assignment narrowing stays accepted (`short r = s + s;`).
- C++ request-cache prune (closed 2026-11-14, prune2 caddcf883 + caddcf883): a store skips the prune when its owner+scope
  sentinel (`<owner>_<scope>.prn`) holds the current validity; demand-verdict cohorts take real owner/scope
  (CxxRequestPruneScopeFor). A stamp flip over a full cache costs ~1% of test.sh. Do not reintroduce a per-store dir scan.

## Design record 2026-11-16: by-value parameter last use in a declaration moves (T229 R1, issue retired with AUTONEST)
`void f(S s) { S y = s; }` with `s` dead afterwards MOVES (copy 1 + move 1), typed and `auto` alike, ruled 2026-10-15: the
compiler infers copy vs move (design north star); clang's copy here is not a parity target. Legs Test/test_cpp_interop.cb
7340/7341 pin it. The rest of the issue (R2 `f(S(5))`, R3 `S w = S(S(6))` typed and `auto`) matches clang (1/0/0/1).

## Design record 2026-11-23: const is transitive through pointer fields (trailing-const issue retired with CACHEHYG)
`T Read() const { return v; }` with T = int* is refused: const is transitive through pointer fields (const plan phase 2);
C++ is shallow. Kept by design unless the maintainer rules otherwise. The issue's remaining LSP item landed in 15d58fbbc.

## Design record 2026-11-23: discarding a moved raw owning field frees nothing (discard-ternary issue retired with CONVCTOR2)
`_ = move o.raw;` where `~O()` deletes the raw `Val*` field leaks the Val, by design: a raw pointer owns nothing
(memory-safety-at-function-boundaries ruling), the move nulls the field so ~O deletes nothing, and a non-owning discard
has no drop. clang's twin also frees nothing. Owning spelling: `Val* p = move o.raw; delete p;`. The issue's last open
item (native converting ctor `A a = mkB();`) landed in 2c0221a2b.

## Design record 2026-11-24: literal 0 into a DATA pointer stays accepted (pointer-depth carrier issue retired with PTRDEPTH)
CONFIRMED 2026-11-18 (maintainer: "land the rest"): `int* z = 0;` stays accepted, as C and C++; the data-pointer
literal-0 legs in Test/test_basic.cb are value legs. The function-slot refusals (`(void*)0`, `(int*)0`, `(int*)nullptr`)
do not reach data pointers. The carrier (RULED 2026-11-04, depth like C up to 31 levels) is complete with 2c0221a2b.

## Design records 2026-11-27: record-only issues retired in the box 18 RECORDS run
- C++ class with a virtual base: `new VB()`, `new VB[2]`, `VB v;` stay REFUSED (RULED 2026-10-25, plan M6, pinned by
  err_cpp_virtual_base.cb; `new` reports the real layout refusal, err_cpp_new_virtual_base.cb). Templates are sized as clang
  blobs and work. Reopen only for a real user program: blob storage + ctor thunk + lifting the by-value gate.
- `?.` / `->` chains on an owned temp whose result is a pointer INTO the receiver (`(new T())?.pv()`, `make(3)->pv()`,
  `(new T())?.self()?.next?.v`, `(move p)?.v`) leak the root by design: freeing at the merge or full-expression end is a
  use-after-free while the result is bound. Fix needs a lifetime view of the bound local; legs pin values only (T222).
- C++ assignment result as a value (B9): `a = (mkR(4)).get()`, discarded `-=`, move-only discarded `+=`, by-value param
  elision, brace-list element order, global destination, trivial `operator=(int)` rows are out of scope by ruling.
- Char-only C++ ctor with an int argument (`r.SCo(300)`, `takeSCo(0 | 300)`) is refused by the no-implicit-narrowing-at-calls
  rule; clang accepts. By design (T132 item 3).
- Dynamic-index field moves (`consume(boxes[i].item)`) are untracked on purpose: no `[*]` wildcard family (it rejects valid
  drain/rehash loops), no runtime check; constant indices keep exact paths.
- block_pool / arena_channel / page_pool keep manual teardown: destroy() needs "all producers finished", which a dtor cannot
  check (same shape as thread-cannot-go-raii); g_page_pool dtor would only add import-order shutdown coupling. Revisit only
  with an outstanding-arena counter the dtor asserts.
- C flexible / zero-length array members: `move a->data` refused (array member); address-of provenance move refused
  (UQRAW); borrowed-param move into plain `T*` is a copy (RULED 2026-11-04). `auto row = m[0];` decaying to `int*` for
  `int[2][3] m` is out of scope; the C++ class method + anonymous struct report never reproduced.
- Array-view element gate: the element-spelled message fires with several overload candidates too (verified 2026-11-27,
  two `f(int[])` / `f(double[])` overloads with a `u8[]` argument). Never re-model the scorer for a post-resolution hint.

## Design record 2026-11-27: `move p->v` of a borrowed view field copies into non-owning destinations (VIEWMOVE)
RULED 2026-11-23 (main session, precedent 2026-10-25 / 2026-11-04; maintainer may veto): `move p->v` as a NON-MOVE
parameter argument or as the RHS of an assignment to a LOCAL view copies the view, source intact (like the local
declaration and the spelling without `move`). Move-sink argument, global, field and `return` stay refused. A local that
took a borrowed field keeps that provenance until a dominating owned store (top-level statement of its declaring block);
stores under if / loop / switch never clear it. Conditional RHS `r = c ? p->v : mk3()` (and `??`)
closed by VIEWTERN 98b1f320e: each arm's codegen-resolved field borrow is interned as a 4-byte id on the join and
stamped on assignment (a text-based arm re-model was rejected). Still open, master-equal: a join passed straight to a
move-sink argument, a copy of a declared join, `this->v` reads (not marked borrowed), a view-PARAMETER arm.

## Design record 2026-11-27: pointer stores follow the call rule (PTRCONST, two p2 issues retired)
RULED 2026-11-23 (main session, precedents 2026-09-27 C++ const, 2026-09-30 late batch "different pointees: BLOCK,
explicit cast is the workaround"; maintainer may veto) and landed: a C++ `const T*` result passed DIRECTLY to a CFlat
`T*` parameter, function value or interface method parameter is refused ("the conversion discards const"); generic
parameters spelled with a type parameter stay exempt (deduced), others are checked by declared position. At stores,
`char* q = &s` (string*), `NS* r = &u` (unique<NS>*), view-vs-pointer compares, a `string` from a non-char data
pointer, and `int** q = &i` are refused exactly as the call is. Open questions moved to
p3/pointer-store-questions-after-ptrconst.md.

## Design record 2026-11-27: tuple leftovers retired (L-TUPLE)
A non-literal tuple into a generic needs an exact type (`t = idg((3,4))` refused, ruled 2026-11-01). A tuple literal that is
a ternary arm of a call argument types its nullptr element as void* like the direct call literal (RULED 2026-11-27 from
precedent, maintainer may veto): into a generic / `(void*, string)` / nested `((void*, string), int)` it is ACCEPTED
(legs in test_generics testTupleLiteralElementConversions); into `(O*, string)` / `(unique O*, string)` it stays refused,
located at the call with demangled tuple names (err_tuple_ternary_arg_refused.cb). By-value tuple parameter dtors balance
(tdp_* legs). Pre-existing, not built: `auto t = (nullptr, "b");` still prints "cannot find the type ''" at the function line.

## Design record 2026-11-27: const levels of auto copies and C imports (NCONST 98b1f320e)
`auto q = e` takes its pointee ConstMask from the SAME predicate the typed copy uses (ConversionSourceConstLevels /
ConstCheckedConversionDepth, extracted from ConversionDiscardsConst), so auto == typed by construction. Never retry the parked
T348 shapes (merge ValueConstLevels under a native-cause gate; always merge - regresses C++ shallow const). C globals, results
and record fields keep their EXACT clang mask (R11: a level with no CFlat spelling stays enforced through ConstMask). A const
field of a C record is SHALLOW like a C++ one (cRecords_ registry, by origin): it refuses writes to its own storage only, and
FindConstWriteCause keeps walking past it so a native const holder above still refuses. `delete` of a `(const T)*` is accepted
(clang). CARR 98b1f320e closed the three open items: an array GEP element keeps exactly the array's levels, so pointee writes
through `int* const garr[N]` are accepted and `garr[0] = p` refused (clang); `data()` takes the cv-twin matching the receiver;
an unknown-extent C global (`extern int x[];`) binds as `[0 x T]`, decays to its address constant (file-scope initializers
work), is completed by a later redeclaration or the .c definition (RAUW), refuses sizeof / length / assignment. Open,
master-equal: sizeof after one-TU completion, C++ header incomplete arrays, foreach over an auto view of an `int*` array
(module verify), `auto v = pb[1]` on a 2-D pointer array loses a level, class-type `inline` C++ globals undefined.

## Design record 2026-11-28: frame views stored into longer-lived slots (NESC 98b1f320e)

A view of a frame local (local array, row, view local, view field, a relaying call that borrows frame storage, or a
view field of a local struct copied whole - nested structs and fixed arrays of structs up to 64 elements walked) stored
into a slot that outlives the frame is refused: globals, global fields, statics (assignment and initializer), memory
behind a global's address or a pointer read from a global, and a pointer local whose every reaching store is one of
those. `g = move v;` stays legal (the view is moved back out). A fresh `new` holder is deliberately NOT treated as
outliving the frame (main-session veto, box 18: test_core brHeap deletes it before the frame ends; needs a lifetime
analysis). Out of scope, accepted: heap destinations, `this.v = m`, `out->v = m` through a pointer param, raw pointers,
an inner-block local stored into an outer local view, return-gate holes `return m;` / `return h.v;` as `int[]`.
Same commit: `T x = f(f(a));` owns only the temps that flowed down the chain (n6 double free closed).
RETVIEW 98b1f320e (2026-11-28) extends the same rule to returns: a `T[]` return of frame storage (`return m;`, a row `m[1]`,
a view or fixed-array field of a local or of a by-value struct param, nested fields, `alias int[]`, generic `T[] f<T>()`)
and a struct returned by value whose view field points into the frame (`h.v = m; return h;`, `return move h;`, brace
returns, one-branch stores) are refused through NESC's FrameRootOfView; static / global / heap / view-param sources stay
accepted. Open, master-equal (review): a whole-struct copy before the view read (`H h2 = h; return h2.v;`, and NESC's
`gview = h2.v;`), a store through a pointer to the local (`H* hp = &h; hp.v = m; return h;`), call-result false refusals
(`return s.data()` on a local span over a heap view, `return h.getv()`, `return passthru(n)` of a heap view), and the
misleading "heap array from 'new'" text for `return k ? m : g;`.
VIEWESC2 98b1f320e (2026-11-28): the frame-view root walk follows whole-struct copies (`H h2 = h;`, `h2 = h;`, chains,
`hs[0] = h`, `*hp = h`) and a store through an address-only pointer whose every reaching value is `&h` + constant offset
counts as a store into `h` (a mixed `k ? &h : &gh` is unknown and accepted); a guarded store through the alias refuses
exactly like the same store written on `h`. Open, master-equal: `return k ? g : g2;` of two globals refused with the
heap-array text; a copy through a by-value call `H h2 = idH(h);`, a pointer-to-pointer `(*pp).v = m` and a pointer kept in a
field `w.hp.v = m` stay unknown (accepted); `hs[1].v` is named 'hs.v'; reassigned alias `hp = &h2; hp = &h;` accepted.

VIEWESC3 98b1f320e (2026-11-29 box 19 landing): a call result is frame-rooted only when an argument it may return is
frame-rooted; frame views follow each field through by-value struct calls and member reads off them; an alias merged
across a branch or loop is a weak update; a `?:` of fixed arrays is not a heap array. An unproven or invisible callee may
move any field to any other, so every field of each struct argument is walked (a shortcut that matched the same field of a
same-typed struct was a hole, review r3). Ruled costs (main session, refused although runtime-safe): a correlated branch
(`if (k) hp = &h; ... if (!k) read`), `lateMk2(m, g).w`, `lateId(h).w` beside a frame-rooted sibling field. Open,
master-equal: a raw `int*` struct field returned through a call (incl. a C extern); an owning local passed to a
later-defined callee; a run-time index `a.e[i].v`; `return passthru(h.v)` with a heap field the dtor frees; an owning
local's view stored into a global; `h.getw()` / span-over-global `s.data()` refused on both; `hs[1].v` named 'hs.v'
(blocked by the leg rvAliasElement). Corpus scratch/repro_keep/viewesc3/.

- RELGEN relational call args (landed 9e1e9910c, 2026-12-06; issue relational-call-args-parsed-as-generic-args deleted):
RULED 2026-12-05 (maintainer, accepted the rule-issues pick; PARENT MEANING - C++ decides `a < b, c > (d)` by looking the name up,
a variable makes `<` relational; C has only the relational reading; C# alone keeps the generic reading before `(`, and C++ wins):
RATIFIED - the `(` half of RELGEN (fix/relgen 20cc76726, stack131) stands and the commit lands whole. A two-or-more-entry
generic-looking list in expression position is re-read as relational when the token after its `>` cannot follow a generic name, or
when that token is `(` and the name is a variable declared in an enclosing scope. This does not narrow the 2026-08-27
no-parser-predicates ruling: CFlat.g4 stays rules only (one `tokens {}` entry + one relational alternative; no predicate, action or
members block); the lookup is a post-parse normalizer step. Rejected: dropping the `(` half (`f(a < b, d > (c))` stays refused with
"cannot find the type 'b'" where clang runs it); a grammar predicate. Test consequence: none beyond the commit - `rel_args_paren` in
Test/test_c.cb stays a value leg (review cell L1: `h2(a < b, c > (d))` 11 beside `k(g<int, int>(1), 2)` 72). NOT decided: names the
scope walk cannot see (an implicit-this field, a member path `S.a < b, c > (d)`) still read generic - pre-existing, parenthesize;
closing it later uses the same lookup, never a predicate.

**`delete[_]` keeps its no-destructor contract (RULED 2026-12-05, closed raw-delete-string-array-skips-element-dtors).**
`delete[_]` frees memory only and runs no element destructor, for CFlat and C++ element types alike (doc/LANGUAGE.md,
test_cpp_interop.cb `delete[_] onRaw; // frees, runs no dtor`); an owned element still alive at a `delete[_]` is a user leak and
`delete[n]` is the fix. Rejected: running destructors when the count is known (splits the rule by whether the count happens to be
known; a count-known variant was implemented and reverted at N-COPY), refusing `delete[_]` of a destructor-bearing array (turns
documented programs into errors). NOT decided: an optional diagnostic when the element type has a destructor and the count is
statically known (not owed).

## Design record 2026-12-07: char formats as a character; narrow ints never bind char* (narrow-int-overload-binds-char-ptr retired)

RULED 2026-12-05 (maintainer): a `char` value formatted to text is the CHARACTER (`"{'z'}"`, `"{c}"` give `z`, `c.toString()` is the
one-character string); `i8` / `u8` stay numbers (`"{k}"` for `i8 k = 122` is `122`). Prior art: C++ std::format, C# interpolation, Rust
format! all print the character; precedent 2026-09-20 "char literal is char everywhere". Rejected: printing the code (122). NOT decided:
c8/c16/c32/wchar formatting. RULED 2026-12-24: stringbuilder.append(char) appends the character too (RULLIB d6465c93a). Landed: NARROWSTR 9e1e9910c (an integer / float is never viable for
a char* parameter), CHARFMT 9e1e9910c + FMTLOOKUP e00e61cbb (the ruling), NARROWRES 9e1e9910c (u32/ulong ambiguities), NARROWMSG
f71830dec (no-viable message names the real argument type and the narrowing-only candidate, verified by re-running the resolver with
that argument at the parameter type). Calls still never narrow implicitly (2026-09-04 ruling); f(3000000000u) into f(int) is accepted
as a same-width sign change (= master, not filed).

## Design record 2026-12-12: the Windows Release build stays on MSVC (clang-cl preset declined)

RULED 2026-12-12 (maintainer): win-x64-release keeps MSVC. Measured in the 2026-12-12 Mac/Windows perf box: the Windows host is ~1.85x
slower hardware; a clang-cl build of cflat lands at that ratio (test_basic 6.00 s vs ~3.17 s on the Mac), MSVC with /Ob3 (landed) trails it.
Do not re-propose a clang-cl Release preset as a perf fix; compiler-side wins (the same box: noopunits, typeonlyset, cohortdigest, defindex)
help both toolchains.

## Design record 2026-12-25: assignment runs its right side first (ASGORD done; issue cpp-class-assignment-false-refusals and its plan retired)

RULED 2026-12-16 and 2026-12-24 (delegated; veto open): every assignment operator evaluates its RIGHT operand completely, then the destination (index, receiver, call),
then drops the old value and stores - C++17, one order for native and C++ targets. The safety reason decides it over C#'s left-first order: no destination address is
held across user code (`l[i] = grow(l)`). Binary operators and call arguments stay left to right; inside a destination left to right (`a[f()][g()] = h()` runs h, f, g).
Landed: native 8c8c6ded2, C++ classes 8c8c6ded2, stepped names 8c8c6ded2. Destination first only where nothing can tell (no call, no shared stepped name).
Still old order: `??=`; a whole fixed array; `v[bump(&i)] = v[i]` (a call in the destination changes what a call-free right side reads); a call-free right side that only names an
object (`addErr(v) = v[0]`: right first is a use after free, in clang++ too); an argument a C++ compound operator converts; a move-only struct from an lvalue; a right side that moves
a name the destination reads (`d[m.key] = wrap(move m)`).
Do not retry: moving the destination's emitted instructions behind the right side (2026-12-16) - it works only for straight-line code, so the order depended on `noexcept`.
Rulings kept from the retired issue (maintainer, 2026-12-05): cflat's own refusal text for C++ assignment stays (no relayed clang wording); assignment of a class whose copy assignment
is implicitly deleted for a reference member is refused; assignment to a class prvalue is accepted where clang accepts it, an `&`-qualified operator= on a prvalue is refused.
