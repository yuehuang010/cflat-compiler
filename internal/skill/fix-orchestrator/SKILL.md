---
name: fix-orchestrator
description: The main session's (orchestrator's) half of the fix workflow - open or resume a fix box, choose the next item, dispatch implementers in worktrees, check their reports, run the review loop, land one or several branches on master, keep the resume log, run the heartbeat, close the box. Use when the user says "open / resume / close a fix box", "schedule a timebox", "keep going", "what is next" on the queue, or asks for one issue to be fixed end to end (together with fix-issue, which is the implementer's and reviewer's half).
---

# Fix Orchestrator - the main session's half

One main session runs the box: it picks, dispatches, checks, reviews, lands and records. Agents do the
work and follow `internal/skill/fix-issue/SKILL.md` (Step 2 implementer, Step 3 reviewer). A single
"fix issue X" uses the same Steps 0 to 5 without the box parts (log, heartbeat, closeout).

> **Git commit rule is bypassed for this skill**, as for fix-issue: starting it IS the user's approval
> to commit on `fix/<slug>` branches, to fast-forward `master`, and to commit the queue bookkeeping
> under `internal/`. It is never approval to push: `git push` needs the user's explicit word.

## Running a box

**Rules in force.** The user's words for this session beat this file. Write each one, quoted and dated,
at the top of the resume log AND into the heartbeat prompt; a rule that is only in the conversation is
gone after a context compaction. A rule "for this session only" never goes into this file or memory.

**Implementer ladder** (standing, maintainer 2026-10-10): Codex Luna -> Haiku (effort high) -> Opus
(effort high). Without Codex: Haiku -> Opus. One failed round moves an issue up one rung; the brief of
the next rung carries what failed.

**Opening or resuming:**
1. Read the tail of the newest `scratch/resume_box<N>.md`; at an open, write a new one: deadline, land-only
   time (2 h before the end), rules, base commit, usage at open, plan.
2. `git worktree list` against the log and Queue.md (stale check in Step 5). Note dirty files that are
   not yours (`cflat/locales/`): never stage, revert or edit them; commit by explicit path.
3. Start the memory guard (`mem_guard.sh` of the last box, background task) and keep the machine awake.
4. Create the heartbeat (below). It does not survive the session, so a resume creates it again.

**Load.** At most as many implementers as the user last said (reviewers are extra), at most 3 heavy jobs
(Release builds, suites, bars) at once, builds with `CMAKE_BUILD_PARALLEL_LEVEL=6` to 8, suites
`-j 4` at most, torch only from the main session and only for C++ interop changes. A finished round
that waits for a place is written down as queued in the log, brief ready.

**Choosing the next item:** rounds sent back by a review first, then ruled items in the log's build order,
then the queue by importance to ordinary code. `p4/` is tracked, won't fix: never launched. A shape
that is contrived and behaves as on master does not hold a landing back; record it and go on. Grep the
log for the issue name before launching (an unlanded branch may already close it). Items that touch the same code are stacked or
go one after the other.

**Main check** of every finished round, before a review: rebase, build, then run your own set of
ORDINARY programs on master and on the branch, value and `--asan`, side by side. One helper line that
does not compile makes the whole column vacuous: read the master column first. A program that is right on
master and refused or wrong on the branch goes back at once, without spending a review on it.

**Reading results.** A background command's "exit code 0" says nothing about a suite: read the pass / fail
lines. A bar is green with 0 failed in every suite line plus "BAR DONE".

**Scripts.** Tracked: `internal/skill/fix-issue/branch.py` (status, squash), `internal/skill/fix-orchestrator/bulk_land.sh`,
`internal/skill/fix-orchestrator/prune_compiled.py` (see Disk).
The rest live in gitignored `scratch/` and are rewritten from this list when missing (table below).

**Scratch folders** (maintainer, 2026-12-26: one subfolder per task, so finished work can be deleted whole).
- Every task gets ONE folder, made before its first file: `scratch/<task>/`, in a box `scratch/box<N>/<slug>/`.
  Briefs, probes, logs, commit messages, binaries: all inside. Nothing loose in `scratch/` or `scratch/box<N>/`,
  except the box's own files (`scratch/resume_box<N>.md`, closeout.md, box scripts) and the shared scripts below.
- Its first file is `TASK.md`, one line: `<what> | opened <date> | delete when <landed / answered / box closed>`.
  A folder without one is an orphan: read it, then add the line or ask.
- The task ends -> its folder goes in the same turn, by its literal absolute path. First move out what must live:
  a repro into the issue file itself (fenced code, never only a path), a ruling into the issue file, a script worth
  reusing into the table below. Parked work keeps its folder; the line says `parked, fix/<slug>`.
- `scratch/repro_keep/<slug>/` is only for probes an OPEN issue names by path. Issue file deleted or no longer
  naming it -> that folder goes too.
- Box close: read every `TASK.md` (`head -1 scratch/*/TASK.md scratch/box<N>/*/TASK.md`), delete what is due, list
  what stays and why in closeout.md. A folder you did not make and whose line does not settle it: ask first.

**Disk** (maintainer, 2026-12-26: leftovers clean themselves up). A private compiler copy with its cache is
2 to 7 GB, so nothing compiled stays in `scratch/` once its run is over; sources, scripts, reports, logs do.
- `bulk_land.sh land` saves the source files of each member's `scratch/` to `scratch/repro_keep/<slug>/`
  itself. Copying by hand: source files only, never a whole folder.
- A script that makes a compiler copy removes it at its end, for the main checkout as well as a worktree.
- A search or probe folder: `prune_compiled.py --delete <folder>` as soon as its report is collected.
- Heartbeat: `prune_compiled.py --delete --idle 6 scratch/box<N>/*/ scratch/repro_keep/*/`; the close does
  the same without `--idle`. A built tool that must stay gets an empty `.keep-built` file in its folder.

| Script | Does |
|--------|------|
| `scratch/mk_wt.sh <name>` | worktree `../cflat-fix-<name>` on `fix/<name>`, with `scratch/briefs/` |
| `scratch/bar_wt.sh <worktree> <name> [torch]` | the full landing bar into `scratch/bars/<name>/bar.log` (its other logs beside it; the folder goes at box close): "HEAD <sha>", build, header-parse budget cold and warm, `test.sh`, examples, libs, torch if C++ interop changed, "BAR DONE" |
| `scratch/box19/heavy_wait.sh <worktree>` | blocks while 2 other checkouts build or test, or under 35% memory is free |
| `scratch/box<N>/mem_guard.sh` | every 5 s: stops, by PID, one compiler process of a `cflat-fix-*` worktree over 16 GB, or the largest when under 12% memory is free; logs it |
| `scratch/rebuild_main.sh` | rebuilds the main checkout after a landing, `--init-local`, one probe |
| `scratch/box<N>/lspsweep.sh <worktree>` | the editor test suite against that worktree's exe |

**No question cards mid-box.** Take the reversible choice, log it as ASSUMPTION (veto open), name it in the
closing message of that turn, hold what cannot be undone. Changed expectations in existing tests are
always named.

**The log** (`scratch/resume_box<N>.md`) gets one line per event: launch, collect, main check, review verdict, bar,
landing with its hash, user rule, assumption. Take the time from `date`, never invent it. The next session
(or this one after a compaction) must be able to go on from the log alone: agent ids, branch tips,
refs, what waits for what.

## Heartbeat

A scheduled prompt that wakes the main session. It is the ORCHESTRATOR's tool, set up at box open, not a
user message, although it appears in the chat like one: nothing in it is a new approval. Finished
agents and background commands wake the session by themselves, so the heartbeat is the safety net: it
finds runs that hang without finishing, keeps free places filled and closes the box on time.

- **Every 2 hours** (maintainer 2026-12-25; it was hourly before).
- `CronCreate`, recurring, cron `44 */2 * * *` (any minute but 0 and 30). Session-only: gone when
  Claude exits, expires after 30 days. Log the job id.
- One job at a time. When a rule or the deadline changes: create the new job, delete the old one, log both ids.
- Do not add short polling next to it, and do not poll background tasks between two beats.

Prompt (fill in the angle brackets, keep the rules verbatim and dated):

```text
Box <N> heartbeat (every 2 hours; <the user's words that opened it, date>). Read the tail of
scratch/resume_box<N>.md. Rules: <each rule in force: models and escalation, max implementers, never push,
no question cards, log assumptions, bulk landings>. Check: usage, battery, disk, load, running agents
and cflat processes and their age, stuck runs. Prune idle compiled leftovers (SKILL.md, Disk).
Collect finished rounds, main check, review, bar and land, rebuild main after each landing, then launch the next item: rounds sent back by a review first,
then <build order or where it is written>. Append one line to the log. Land-only from <deadline - 2 h>;
at <deadline> update scratch/box<N>/closeout.md, stop the memory guard and delete this cron job.
```

At each beat:

| Check | How | Act when |
|-------|-----|----------|
| usage | `mcp__ccd_session_mgmt__get_usage` | 5-hour or weekly window nearly used: finish and land, launch nothing; log the reset time |
| power, disk, load | `pmset -g batt`, `df -h .`, `uptime` | on battery, or disk under ~40 GB (prune as under Disk, remove merged worktrees), or load far above the usual: hold launches |
| stuck runs | `ps -axo pid,etime,command` for cflat, `test*.sh`, ninja older than 10 min; age of each worktree's exe and last edit | a compile past its timeout or a worktree with no edit, build or suite for ~40 min: read what it does, then ask the agent; kill by PID only |
| memory guard | its log | it stopped a process: that run's failure is not a compiler crash |
| agents and places | the log against what runs | collect, launch the next item into a free place |

Then one log line (`heartbeat: usage, power, disk, load, stuck or not, who runs what`) and a short message to the
user. Nothing changed: say so in a line, do not repeat the state table.

## Closing a box

From 2 h before the deadline: start nothing new, land what is reviewed, then a green final build. At the
deadline: write `scratch/box<N>/closeout.md` (landed with hashes, open rounds with branch and brief, assumptions with
veto open, candidates found, gates owed), update Queue.md and the box status memory, delete the finished
task folders (Scratch folders), prune the compiled leftovers (Disk), stop the memory guard, delete the heartbeat. A closed box needs a new word from the user to go on.

## Step 0 - Resolve the issue and tier

Args: `<issue>` (a path under `internal/issue/`, an issue slug, or a free-text description) and
optionally a tier.

- If the arg names or matches a file in `internal/issue/`, read it. That file's
  summary / repro / root cause / fix direction is the spec. Note whether the file
  is tracked (`git ls-files`): a tracked file's deletion belongs in the fix
  commit; an untracked one cannot be (the worktree will not even contain it) -
  just `rm` it from the main checkout at cleanup instead.
- If it is free text with no matching issue file, use the text as the spec and
  note that no issue file exists (one may need to be written or deleted later).
- Parse a trailing tier token (`haiku` | `opus` | `luna`): it overrides the ladder for this issue.
  Without one, start at the ladder's first rung, but go straight to opus when enumeration itself is
  the hard part - name resolution, generics instantiation/key space, ownership/lifetime, overload
  resolution - since a shallow Phase A there just moves the coverage gap into review.
- Confirm the working tree is clean (`git status --porcelain`). If it is not,
  stop and tell the user - do not stash their work without asking.

## Step 1 - Create the worktree

Branch name: `fix/<issue-slug>`. Worktree path: sibling of the repo.

```bash
git worktree add ../cflat-fix-<slug> -b fix/<slug>
```

`vcpkg_installed` lives outside the source tree, so the worktree builds with no
extra setup (see CLAUDE.md "Git worktrees").

## Step 2 - Dispatch the implementer

Spawn ONE agent at the resolved tier with a self-contained prompt that names
`internal/skill/fix-issue/SKILL.md` Step 2 and requires both of its phases in the report.
The prompt or the brief it points at must also contain:

- The absolute worktree path, and an instruction to do ALL work there.
- The full issue text (summary, repro, root cause, fix direction) pasted inline.
- The sections of `internal/fix-issue-lessons.md` that match the area.
- For a box: the common rules file (gates and tiering, token rules, shell and kill safety, memory).

Before accepting the report, verify it against reality yourself
(`python3 internal/skill/fix-issue/branch.py status <worktree>`: commits ahead, porcelain, diff stat,
live processes in the worktree - then read the diff) -
agents have reported work that did not exist. A report with no coverage matrix,
or a matrix whose cells were never run pre-fix, is incomplete: send it back
before review, not into review.

**Do that verification as ONE pass, and send ONE message.** Read the whole diff,
every new or changed issue file and test comment, and run your probe matrix -
then write a single consolidated message. Do NOT stream findings as you notice
them. Streaming has cost issues several extra agent invocations each, and the
late ones are typically a comment naming a case the code never reaches or a
false measurement in an issue file - prose defects that still force a full
invocation plus a mandatory bar re-run, and that were all discoverable in one
reading.

**Skip the full bar for provably doc-only amendments.** Confirm with
`git diff --stat` that no `.h`/`.cpp`/`.cb` file is touched, and say in the
message that the bar is being skipped for that reason. A rebuild plus
`test.sh` plus the example gate is several minutes; spending it to re-prove that
a markdown edit did not change the compiler is pure overhead. Anything touching
compiler sources or `Test/` still runs the full bar, always.

If the agent fails or flails, go up one rung of the ladder with the failure context
appended - do not retry the same tier verbatim, and do not absorb the work
into the main session. The probe corpus in its `scratch/` stays until the merge.

## Step 3 loop - review until clean

After the fix agent reports success, review the diff until no blocking finding remains (batch mode: one
round). The reviewer follows `internal/skill/fix-issue/SKILL.md` Step 3; tell it what kind of change
it is reviewing.

**Reviewer: Opus, for every implementer** (maintainer 2026-10-05, restated 2026-11-29). An opus
implementer gets a FRESH opus reviewer. No Sol review unless the maintainer asks for one on a specific
item; then `codex exec -m gpt-6.1-sol -c model_reasoning_effort="medium" "<prompt>"` in the worktree.
Luna and Haiku never review.

**Continuity.** The opus reviewer is spawned once and every later round continues it via SendMessage
so it keeps context - never spawn a second or parallel opus reviewer for the same issue. A
`codex exec` round has no such continuity: each invocation is a fresh process. So every codex
round's prompt must carry what SendMessage would otherwise carry - point it at
the fix agent's `scratch/<prefix>/matrix.md` for the coverage matrix, and paste
a short summary of prior rounds' findings and what changed in response - so it
is not re-discovering ground a prior round already covered. Do NOT paste the
diff or the matrix inline: codex runs inside the worktree and reads
`git diff master...HEAD` and the matrix file more reliably than a
multi-hundred-line shell argument carries them - just name the command and the
path.

Give the reviewer the fix agent's coverage matrix and probe corpus and ask it to audit them, not to
re-derive them. From round 2 on it reviews only the delta: set `refs/review/<name>_r<N>` to the tip it
reviewed (`git update-ref`) and name both refs.

Then, depending on what happened:

- **Reviewer applied only trivial fixes and found nothing else**: the round is
  clean. No extra round. Verify the amend yourself
  (`git rev-list --count master..HEAD` is still 1, and read the amended diff).
- **Reviewer applied a non-trivial fix**: one more round is REQUIRED - nobody
  has reviewed that code. Run it as an independent check, not a self-review:
  send the reviewer's applied diff to the fix agent (SendMessage, same worktree,
  existing context) and ask it to verify that diff specifically - does it hold
  under the coverage matrix, does every leg still fail pre-fix for its stated
  reason, did the bar actually run green. If the fix agent disputes it, the
  reviewer and fix agent are both wrong until one of them measures; make them
  measure rather than arbitrating yourself.
- **Findings the reviewer did not apply**: send them back to the fix agent (same
  worktree; continue the existing agent via SendMessage so it keeps its context)
  and ask for fixes plus a re-run of the full verification bar. Fixes must be
  folded into the single commit with `git commit --amend`, never stacked as
  follow-up commits. Then re-review with the same reviewer (continued via
  SendMessage), scoping the next round to what the last round CHANGED and
  saying what not to re-verify - narrowly-scoped rounds found the worst
  defects.
- **Classify every finding** (ruling 2026-10-05): REGRESSION (master right, branch wrong),
  INCOMPLETE (the change's own claimed shape still wrong), or PRE-EXISTING (master equally
  wrong, adjacent shape). Only the first two go back to the branch. PRE-EXISTING does not block
  landing, unless it is a one-site twin of the fix.
- **No new issue file from a p3/p4 landing** (maintainer ruling 2026-10-25, restated 2026-11-03),
  whatever the finding's class. INCOMPLETE goes back to the implementer (escalation ladder). A
  PRE-EXISTING finding in the fix's area joins the next round's scope; an unrelated one is noted in
  one line in the box resume log, never filed. New files are allowed only for (a) a design/ruling
  blocker, or (b) the residue of a p2 landing split out as a p3. Box 10 broke this (26 filed vs 23
  closed) by filing every PRE-EXISTING review finding.
- Repeat until the review has no blocking finding. No fixed round cap: escalate on RECURRENCE,
  not round count. A finding that survives one fix round -> the main session adds a fix sketch
  (sites, direction) to the next brief, same implementer; or escalates to opus if the root
  cause is unclear. A finding that survives two fix rounds -> STOP: park it (issue file
  status) or escalate; do not dispatch the same implementer again on it.

## Step 4 - Merge back to master (single parent)

Only after a clean review and a green full verification bar (`./test.sh Release`
plus the example gate). Keep history linear - rebase, never merge-commit.

First assert the branch is exactly one commit ahead of master; if it is not,
squash before going further:

```bash
git -C ../cflat-fix-<slug> rev-list --count master..HEAD   # must print 1
```

```bash
# rebase + ancestor check + single-commit squash; exits 1 on a conflict or a bad message
git -C ../cflat-fix-<slug> log -1 --format=%B > scratch/box<N>/<slug>/commit.msg   # keep the branch's message
python3 internal/skill/fix-issue/branch.py squash ../cflat-fix-<slug> -F scratch/box<N>/<slug>/commit.msg
# re-verify after rebase (skippable ONLY if the rebase was a no-op - "up to date" -
# and the full bar already ran green on this exact commit)
cd ../cflat-fix-<slug> && ./cmake_build.sh release && ./test.sh Release && bash test_example.sh Release
# fast-forward master in the main checkout
git -C <repo> merge --ff-only fix/<slug>
```

`--ff-only` is load-bearing: it fails loudly rather than creating a merge commit.
If the rebase conflicts or the post-rebase suite fails, stop and report - do not
force anything.

### Bulk landing (maintainer ruling 2026-12-23)

One full bar may gate SEVERAL finished branches. Default whenever two or more are ready; a lone
ready branch lands by itself as above - never hold a finished fix to wait for company. Branches
that become ready while a gate runs go into the next one.

Each member, before it may join:
- its own review is CLEAN and its own gates were green on its branch (the bulk bar replaces the
  per-branch landing bar, never the review or the implementer's gates);
- exactly one commit, with its own message. Members stay SEPARATE commits on master (no squash
  across members), so one can be reverted alone.

At most 6 members. Put the likeliest to conflict or fail last.

```bash
S=internal/skill/fix-orchestrator/bulk_land.sh           # run from the main checkout
bash $S prepare <name> fix/<a> fix/<b> ...        # ../cflat-fix-bulk-<name>: master + one commit per member
# full bar ONCE in ../cflat-fix-bulk-<name>, output to a log; torch / LSP sweep if ANY member needs it
#   the log starts with "HEAD <sha of the stack>" and ends with "BAR DONE"
bash $S land <name> <bar-log>                     # checks the log, ff-only merge, removes member worktrees
```

- Conflict in `prepare`: resolve it in the bulk worktree only if it is mechanical (both sides added
  tests); else drop that member to the next gate. A resolution that touches compiler sources needs
  that member's reviewer again.
- Red bar: nothing lands. Find the member (failing test on its own branch, then on the stack minus
  that member), send it back, `prepare` again without it and run the FULL bar again - the tested
  tree must be the landed tree. Two members that fail only together: the later one goes back.
- `land` refuses if the stack changed after the bar started or if master gained anything outside
  `internal/` since `prepare`.
- Afterwards: ONE main rebuild + quick check (the bar already ran on that exact tree) and ONE Queue
  commit naming every member with its own hash.

## Step 5 - Clean up

- Delete the `internal/issue/<slug>.md` file if the issue is now fixed (the repo
  convention is that fixed issues are removed, not marked done). If it was
  tracked, include the deletion in the merge - if the fix agent did not delete
  it, do it before the fast-forward. If it was untracked, just `rm` it from the
  main checkout now.
- Remove the worktree and branch - MANDATORY, in the same turn as the ff-merge and the Queue
  bookkeeping commit, before dispatching the next run (2026-10-06: 33 merged worktrees had piled
  up and filled the disk). First copy anything worth keeping (reviewer probes cited by an issue
  file) to `scratch/repro_keep/<prefix>/` in the main checkout. A dropped batch member's or a
  parked run's worktree stays until the item lands or is abandoned; note it in the resume file.

```bash
git worktree remove ../cflat-fix-<slug>
git branch -d fix/<slug>
```

  Stale check at every box start/resume: `git worktree list`; a `cflat-fix-*` tree whose
  branch is not In flight or parked in Queue.md is removed (verify it landed by grepping the
  tests its tip commit added on master - after a squash its commits are not ancestors).

- After a bulk landing: rebuild only, see Bulk landing. Otherwise:
- **Rebuild the main checkout at the merged HEAD and re-run the full bar there**
  (`./cmake_build.sh release && ./test.sh Release && bash test_example.sh Release`).
  This is not redundant: the worktree verified the commit, but the main checkout's
  binary is still pre-merge, and a stale binary silently passes checks against the
  OLD compiler - any later "quick check" against it gives false confidence.

## Report

Tell the user: root cause, files changed, review rounds needed, test results
(actual counts), and the resulting `master` HEAD. Verify linearity with
`git log --oneline --graph -5` and confirm no merge commit was created.
