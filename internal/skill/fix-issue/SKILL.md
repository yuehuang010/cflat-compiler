---
name: fix-issue
description: How ONE known issue (or a BATCH of small unrelated ones) is fixed and reviewed - a semantic issue is a pointer to a problem area, so the implementer enumerates coverage axes and builds a pre-fix behaviour matrix before fixing; a batch of one-site fixes skips the matrix and ships in one round; the reviewer audits the matrix and classifies its findings. Use when the user says "fix issue X", "fix batch qNN", names a file in internal/issue/, or asks to work an issue end-to-end in a worktree. The main session reads internal/skill/fix-orchestrator/SKILL.md as well: dispatch, main check, landing, cleanup and the heartbeat live there.
---

# Fix Issue

The work on one issue: explore, then fix (Step 2), then review (Step 3).

| You are | Read |
|---------|------|
| the implementer | this file: Two modes, Step 2 |
| the reviewer | this file: Two modes, Step 3 |
| the main session | `internal/skill/fix-orchestrator/SKILL.md` (Steps 0, 1, 4, 5, the review loop, the heartbeat), then this file for what a brief must demand |

An agent never needs the fix-orchestrator skill and never spawns agents.

**The issue file is a POINTER to a problem area, not the boundary of the work.**
The recurring failure of past rounds was incomplete coverage found only in
review: the fix closed the filed spelling while a sibling spelling, a
neighbouring construct kind, or a mixed sub-case still reproduced. The fix agent
must therefore enumerate the area FIRST - axes, spellings, neighbours - build a
pre-fix behaviour matrix, and only then fix, so the first implementation pass is
already holistic and review verifies rather than discovers.

> **Git commit rule is bypassed for this skill.** CLAUDE.md's "Do not commit to
> git" does NOT apply here: invoking this skill IS the user's approval to commit.
> The workflow is built on commits (branch commits, rebase, `--ff-only`) and
> cannot work without them. Commit on the `fix/<slug>` branch freely; never
> commit directly to `master` - `master` only ever advances by fast-forward.

## Two modes - pick before Step 0

The full procedure below (coverage matrix, accept-set, review rounds until clean)
exists because ownership, name-resolution and guard changes have shipped regressions without
it. It costs 30-60 minutes of wall clock per issue regardless of the diff's size. Applied to a
one-site fix it is pure overhead, and on 2026-09-03 it produced a day where 14 issues landed
and 29 were filed - the review probes found siblings faster than the ceremony could close them.

**Full mode** (default): ONE issue whose fix changes a rule - adds or widens a rejection,
touches ownership / lifetime / alignment / move codegen, overload resolution, mangling,
name resolution, generic instantiation, or anything every program flows through. Everything
below applies unchanged.

**Batch mode**: SEVERAL small issues in one worktree, one commit, one review round. An issue
qualifies when ALL hold:

- the fix is one site (or one site plus its documented twin), and the issue file already
  names the site and the intended lowering / text;
- it adds no rejection and changes no guard predicate's firing condition (a bug->error
  conversion of an LLVM assert or verifier dump is fine; a new accept/reject rule is not);
- it needs no ruling and touches no ownership / lifetime semantics;
- members are disjoint (different functions or different files).

Cap a batch at 4 members. Branch `fix/batch-<name>`, worktree `../cflat-fix-batch-<name>`.
Batch-mode deltas to the steps below:

- Step 2, Phase A shrinks to: verify each filed repro on the current binary, record the
  pre/post pair per member, and for a lowering change read the `--symbol-dump-ir` of the leg.
  No axis enumeration, no `scratch/<prefix>/matrix.md`, no accept-set. If verifying a repro
  reveals the fix is NOT one-site (a second root cause, a rule question), the agent drops that
  member from the batch and says so - it does not grow the batch into a full-mode fix.
- Step 2, Phase B unchanged except every member gets at least one value leg AND, for a
  lowering change, one IR-reading leg or a recorded `--symbol-dump-ir` line in the report: the
  poison-fill review showed a runtime leg alone let a wrong `fcmp` predicate through.
- Step 3: ONE review round, scoped to the changed sites and their documented twins - the
  reviewer verifies each pre/post pair and each leg's discriminator and does NOT build a
  neighbour-axis probe matrix. A finding that shows a member is not one-site removes that
  member from the batch (revert its hunk, keep its issue file); it does not extend the round
  budget. A second round only if the reviewer applied a non-trivial fix.
- The single commit deletes every landed member's issue file; the queue bucket row goes to
  LANDED with one hash for all of them.

**Fix-in-place rule (both modes).** A defect the fix agent or reviewer finds during the work
that would itself qualify for batch mode - a wrong predicate, a wrong message, a missed flag
plumb, a doubled suffix in a diagnostic - is fixed in the SAME worktree and commit with one
leg, and is never filed. Filing a one-site fix costs more than fixing it. File a finding only
when it needs a ruling, needs its own accept-set, or has a different root cause AND more than
one site. When filing, put the qualifying bucket in the file's first line so the queue absorbs
it without re-triage.

## Step 2 - Fix agent

Work in two phases and report both.

**Phase A - Explore the area and build the coverage matrix (before touching the
compiler):**

- Verify the filed repro first and report what actually happened - issue files
  have recorded wrong severities, non-reproducing repros, and wrong root causes.
  A filed root cause is a hypothesis with a citation, not a measurement.
- Treat the issue as a pointer to an AREA. Enumerate the coverage axes before
  writing any leg or any fix:
  - **Spelling axis**: every spelling that reaches the same code path - bare,
    namespace-qualified, aliased (`using X = ...`), as a generic argument,
    nested, inferred. Past fixes have been half-done along this axis twice.
  - **Syntax axis**: every way the SAME construct can be written, which is a
    different question from what type it is written on. `T x = {...}` vs
    `T x {...}`; prefix vs postfix; parenthesized vs bare receiver; the
    statement form vs the declaration form. An enumeration that covers only
    TYPES and SCOPES - struct/union/class, global/local, namespaced, `static`,
    `const`, containers, arrays, nesting - looks exhaustive and still misses a
    second grammar spelling of the same construct. Check the grammar for
    alternate spellings rather than inferring them from the source you have
    read; a filed bug has survived a fix untouched under a
    one-character-different spelling.
  - **Collision axis**: the same name declared in two scopes, plus its
    unique-name twin (the twin proves the bare spelling reaches its own key).
  - **Neighbour axis**: adjacent construct kinds that flow through the same
    machinery (e.g. a bug filed against interfaces that lives in all generic
    template kinds). Probe them - it is cheap and sets the real scope.
  - **Sub-case axis**: a deferred or filed item is often two sub-cases with
    different answers (e.g. mixed vs fully-generic). Split and test each.
- ALL temp files of the run go in one folder, `scratch/<prefix>/`, nothing loose in `scratch/`. First file:
  `TASK.md`, one line: `<what> | opened <date> | delete when <condition>`. It is deleted whole after the merge.
- Write the matrix as a probe corpus in the agent's own `scratch/<prefix>/` directory and run
  every cell against the CURRENT binary, recording verbatim pre-fix behaviour
  per cell. A leg that behaves identically before and after the fix tests
  nothing - this pre-fix recording is the one process step that has worked
  every time.
- Write the matrix itself to `scratch/<prefix>/matrix.md` - one row per cell:
  probe file, shape, pre-fix behaviour, intended post-fix behaviour, in/out of
  scope. This file is the handoff artifact every review round reads from disk;
  keep it updated if later rounds change a cell.
- Report the matrix: each cell's shape, its pre-fix behaviour, and whether the
  fix will change it. Cells deliberately left out of scope must be listed with
  a reason each, not silently dropped.
- **If the fix will REJECT anything, the ACCEPT-SET is a Phase A deliverable -
  produced and frozen as value legs BEFORE any guard is written.** Enumerate the
  programs in the same syntactic neighbourhood that master compiles and runs
  CORRECTLY, measure each one's value on the current binary, and commit them as
  must-still-work legs. Only then write the guard, and re-run that set after.
  False rejections are the single highest-cost failure mode in this workflow -
  they have consumed whole 3-round budgets and landed nothing more than once.
  The ordering is the point. Writing the guard first and letting the review hunt
  for what it broke puts discovery in the most expensive place, and the reviewer
  has to reconstruct the accept-set anyway - so it gets built either way, just
  later and by the wrong party. A guard whose accept-set was never enumerated is
  not ready to review. See "On guard polarity" in
  `internal/fix-issue-lessons.md` for the case history.
  Corollary: a rejection's DIAGNOSTIC must be true of the site it fires at, and
  every site added to a reject must be shown broken from the `--no-opt` IR -
  never from a probe value alone. A decimal probe cannot distinguish corrupted
  field bytes from a valid address, and a site has been added to a reject, with
  a message that was false there, on exactly that confusion.

**Phase B - Fix and test to the matrix:**

- Fix ALL cells that share the root cause, not just the filed spelling. If a
  cell genuinely needs separate work, say so explicitly per cell (the main session
  decides; on a p3/p4 it is not filed - see Step 3 "No new issue file").
- **Audit every COPY of the predicate you are changing, and report per-site.**
  Before reporting, grep for every site that asks the same question the fixed
  predicate asks - the same field comparison, the same flag test, the same
  early-out - and state for each whether it has the same defect and why it does
  or does not need the same treatment. A site left out of the report is a site
  nobody checked. This has repeatedly cost real defects - a gating condition
  fixed in one declarator path and not its twin, and a receiver-identity
  comparison fixed at one of two sites where the unfixed one turned an abort
  into a silent leak. Given as an instruction up front, agents produce a clean
  per-site audit immediately, so it is a required deliverable, not a review
  finding.
- Regression tests must cover every in-scope cell of the matrix, assert VALUES
  (never "it compiled"), and each leg must fail on the pre-fix binary for the
  reason its comment states - state the discriminator that proves the leg
  reaches the arm it names.
- **Assert the RESOURCE, not only the value, wherever the change touches
  ownership, lifetime, or destruction** - free counts, null-after-move, and an
  actual leak measurement (`leaks --atExit` on macOS). A value can be right
  while the resource is wrong: a leg asserting only values passes when the
  leaked buffer is the OLD destination, since the new value is correct either
  way. Record the leak baseline before and after and compare the numbers. Apply
  this to EVERY owning type the change can reach, not just the one being
  reasoned about - a fix that counted destructors rigorously for a pointer type
  and not at all for `string` shipped its defect in exactly that gap.
- **Sweep your own new legs for ones that cannot fail** before reporting. A leg
  like `Test("x_survived_teardown", 1, 1)` asserts `1 == 1` and can never go
  red; it reads as coverage and is worse than no leg. Any leg that would still
  pass with the fix reverted is in the same category - check by reverting.

### Rules for the implementer (a brief may add to them)

- **Claims discipline.** Every "pre-existing" / "unchanged" / "not a regression"
  / "identical on both binaries" claim must ship with a MEASURED pre/post pair,
  in the exact spelling the claim is about. Asserting equivalence by inference
  from a sibling spelling is banned - two spellings of one construct have
  diverged (one genuinely unchanged, its twin going from `undef` to a corrupt
  value), and a cell reported as "now behaves exactly like its named-local
  equivalent" was leaking. Each such claim costs a full round-trip to correct
  after the fact.
- **The oracle caution.** If the fix is specified as "make X agree with Y" - a
  scope matching another scope, a new path matching an existing one - Y must be
  verified INDEPENDENTLY before it is used as the reference. When one declarator
  path was used as the oracle for another, the copied gating condition carried
  the identical hole: every check the agent could run said the two now matched,
  and they did, including in the hole. Agreement with a broken reference is
  invisible to a strategy built on agreement.
- Do ALL work in the worktree your brief names, by absolute path.
- Read `internal/fix-issue-lessons.md` before starting: at minimum "On tests", "On guard polarity",
  and any section matching the issue's area.
- Repo constraints from CLAUDE.md: both copies of `ParseDeclarationSpecifiers`
  must be updated together; `LogError` / `LogErrorContext` only (no `LogWarning`,
  no `std::cout`); ASCII-only text; inline comments <= 2 lines; do not create new
  test files - extend an existing related `Test/*.cb`; any new `TypeAndValue` /
  `StructData` / `AnnotationValue` field read by an analysis must be added to the
  `--init` cache round-trip in `LLVMBackend.cpp`.
- Verification bar: `./cmake_build.sh release && ./test.sh Release` must be green
  in the worktree, AND the host example gate must pass with 0 failures
  (`bash test_example.sh Release` on macOS, `test_example.bat` on Windows). The example
  gate is mandatory whenever the diff touches the compiler or `core/*.cb` -
  examples exercise core libraries (GUI, shell) that `test.sh` never compiles, and
  a diagnostics change can break them while the test suite stays green. Report the
  actual PASS/FAIL counts for both.
- Land the regression legs by extending an existing related
  `Test/*.cb` file (no new test files). Leave the probe corpus in `scratch/` for the reviewer,
  never tracked: a corpus outside every test glob is run by nothing and rots.
- COMMIT the fix on the branch as **exactly one commit** - fix,
  regression test, and issue-file deletion (unless the brief says the main session
  edits issue files) all in it. Squash intermediate commits down to one before
  reporting (`python3 internal/skill/fix-issue/branch.py squash . -F <msgfile>` - it rebases, refuses
  if master is not an ancestor, and checks the message's issue paths are in git). This is the one place
  committing is expected and the user has authorized it by invoking this skill.
  Still never commit to `master` directly.
- Report: the coverage matrix with pre/post behaviour per cell,
  files changed, root cause confirmed vs. issue file (with what the repro
  actually showed), test results, out-of-scope cells with reasons, and anything
  you could not resolve. A report with no coverage matrix, or a matrix whose cells were never
  run pre-fix, is sent back before review.

## Step 3 - Review

Batch mode: one round, scoped as described under "Two modes". The main session runs the loop
(who reviews, how many rounds, what goes back): `internal/skill/fix-orchestrator/SKILL.md` "Step 3 loop".

**Scope the review to the change's blast radius.** The neighbour-axis probe matrix is the
right tool for a rule change and the wrong tool for a lowering or text fix: on a small fix it
spends the round finding pre-existing siblings that then get filed, and the tracker grows
while the fix waits. The brief says what kind of change it is; for a small one, findings outside the
changed rule are fixed in place if one-site or reported in one line, not probed further.

Review `git diff master...HEAD` in the worktree for correctness bugs, and for the CLAUDE.md
constraints listed above. Audit the implementer's coverage matrix, do not re-derive it:

- Is any axis missing a cell - a spelling, collision twin, neighbouring
  construct kind, or sub-case that reaches the same code path but was never
  enumerated? A missing cell is a finding even if the code in the diff is
  correct.
- Does each regression leg fail on the pre-fix binary FOR THE STATED REASON
  (reaches the arm it names), not merely fail?
- For changes to anything every program flows through (guard predicates,
  overload resolution, mangling, type-flag semantics), require the corpus
  sweep: run the fix binary over every `.cb` in `Test/` and `example/` and
  require it clean. Do NOT build the parent commit for comparison - master is
  assumed green before any commit, so any corpus regression is the diff's.
- **Guard against removed or weakened tests via the diff.** Landing an issue
  should only ADD test legs. Scan `git diff master...HEAD -- Test/` for
  removed lines: a deleted leg, a loosened assertion, a changed expected
  value, or a rewritten `expect_error` substring in a PRE-EXISTING test is a
  finding by default - the fix agent silencing a test its change broke. The
  only exception is a behaviour change the issue file's ruling explicitly
  ratifies, and then the report must name the ruling next to each such hunk.
- **Use the fix agent's probe corpus; do NOT rebuild one.** It is in the worktree's
  `scratch/`. The reviewer's job on that corpus is to
  SPOT-CHECK it - re-measure a sample, and confirm the pre/post pairs say what
  the report claims - and then spend its budget on the axes the corpus does NOT
  cover. Both parties independently building a full probe corpus is the largest
  avoidable duplication in this workflow, and the duplicated half is the half
  that finds nothing: real defects come from attacking an unprobed axis, never
  from re-running a cell the fix agent already ran.
  Weight the evidence accordingly. The whole-corpus sweep is the
  WEAK half for any change that adds a rejection - it structurally cannot see a
  crossing no corpus file performs, and it has certified changes that targeted
  probes then broke. Targeted crossings are the strong half. A clean sweep is
  necessary, never sufficient.

Work only in your own `scratch/<prefix>/` directory (e.g. `scratch/rev/`) so you cannot
collide with the fix agent's files, report findings as a ranked list with
file:line, and state plainly if the diff is clean - "safe with listed fixes"
is not clean.

**The reviewer MAY apply fixes directly, when its brief grants that** (box briefs usually do not:
"you do NOT fix code").
It is in the worktree and already holds the context; bouncing a one-line
correction back to the fix agent costs a full invocation plus a bar re-run for
nothing. The rules:

- It applies the fix, folds it into the single commit with `git commit --amend`
  (never a follow-up commit), re-runs the full verification bar
  (`./cmake_build.sh release && ./test.sh Release` plus the host example gate),
  and reports what it changed as a diff summary alongside its findings.
- It must still REPORT every finding it fixed. A silently-applied fix is a
  finding nobody reviewed.
- It must NOT weaken, delete, or loosen a regression leg to make something pass,
  and must not narrow the fix's scope. Those go back to the fix agent as
  findings instead.
- If a finding is large enough to need re-enumeration - a missing coverage axis,
  a guard whose accept-set was never built, a root cause the diff does not
  actually address - it does NOT apply it. That is fix-agent work; report it.
- It classifies each fix it applied as **trivial** or **non-trivial**. Trivial
  means it cannot change compiled behaviour or test strength: comments, message
  wording, ASCII/formatting, dead code removal, a test comment that misnames the
  arm it reaches. Everything else - any `.h`/`.cpp` logic edit, any new or
  changed assertion, anything touching a guard predicate or a diagnostic's
  firing condition - is non-trivial, however small the diff.
- **Cosmetic findings are the reviewer's to fix, not a punch-list.** A comment
  with a wrong example, an over-long comment, a message that mis-describes a
  declaration - the reviewer amends these itself and reports them. Do not spend
  a round-trip on any of them. If such a fix is provably doc-only
  (`git diff --stat` shows no `.h`/`.cpp`/`.cb` touched), the bar re-run is
  skipped - say so in the report. Correctness findings and
  false claims in a tracked record follow the non-trivial path above.
- **Classify every finding** (ruling 2026-10-05): REGRESSION (master right, branch wrong),
  INCOMPLETE (the change's own claimed shape still wrong), or PRE-EXISTING (master equally
  wrong, adjacent shape). Only the first two go back to the branch. PRE-EXISTING does not block
  landing, unless it is a one-site twin of the fix.
- A PRE-EXISTING finding is reported in one line, never filed by the reviewer (the filing rule is in
  the fix-orchestrator skill).
