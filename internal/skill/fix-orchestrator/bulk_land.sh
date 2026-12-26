#!/bin/bash
# Bulk landing: one full bar gates several reviewed fix branches (see SKILL.md, "Bulk landing").
#   bulk_land.sh prepare <name> <branch>...   stack one commit per branch on master in ../cflat-fix-bulk-<name>
#   bulk_land.sh land <name> <bar-log>        check the log, fast-forward master, save the probe
#                                             sources to scratch/repro_keep, remove the member worktrees
set -euo pipefail
die() { echo "ABORT: $*" >&2; exit 1; }
[ $# -ge 3 ] || die "usage: bulk_land.sh prepare <name> <branch>... | land <name> <bar-log>"
cmd=$1; name=$2; shift 2
repo=$(git worktree list --porcelain | sed -n '1s/^worktree //p'); cd "$repo"
[ "$(git symbolic-ref --short HEAD)" = master ] || die "the main checkout is not on master"
branch=fix/bulk-$name; wt=$(dirname "$repo")/cflat-fix-bulk-$name
state=$(cd "$(git rev-parse --git-common-dir)" && pwd)/bulk-$name.members
clean() { [ -z "$(git -C "$1" status --porcelain --untracked-files=no)" ]; }
wt_of() { git worktree list --porcelain | awk -v b="refs/heads/$1" '/^worktree /{w=substr($0,10)} $0=="branch " b{print w}'; }

prepare() {
  [ $# -le 6 ] || die "at most 6 members"
  local b tree
  for b in "$@"; do
    git rev-parse -q --verify "refs/heads/$b" >/dev/null || die "no branch $b"
    [ "$(git rev-list --count master.."$b")" = 1 ] || die "$b is not exactly one commit ahead of master"
    tree=$(wt_of "$b"); [ -z "$tree" ] || clean "$tree" || die "$b has uncommitted changes in $tree"
  done
  # An existing bulk worktree is reused: a second attempt keeps its build.
  if [ -d "$wt" ]; then clean "$wt" || die "$wt is not clean"; git -C "$wt" reset -q --hard master
  else git worktree add -q "$wt" -b "$branch" master; fi
  git rev-parse master > "$state"
  for b in "$@"; do echo "$(git rev-parse "$b") $b" >> "$state"; done
  for b in "$@"; do
    git -C "$wt" cherry-pick "$b" >/dev/null 2>&1 || {
      git -C "$wt" status --short | grep -E '^(U.|.U|AA|DD) ' || true
      die "$b conflicts; resolve and 'cherry-pick --continue' in $wt, add the later members, or prepare without it"; }
    echo "  + $b $(git -C "$wt" log -1 --format='%h %s' | cut -c1-70)"
  done
  echo "READY $wt ($# members); run the full bar there once"
}

land() {
  local log=$1 base n sha b tree chk c f bad
  [ -f "$state" ] || die "no prepared bulk '$name'"
  [ -f "$log" ] || die "no bar log $log"
  base=$(head -1 "$state"); n=$(($(wc -l < "$state") - 1))
  clean "$wt" || die "$wt is not clean"
  [ "$(git rev-list --count "$base..$branch")" = "$n" ] || die "$branch does not hold one commit per member ($n)"
  grep -q "^HEAD $(git rev-parse "$branch")\$" "$log" || die "the log has no 'HEAD <sha>' line for this stack: another tree was tested"
  grep -q '^BAR DONE' "$log" || die "the bar did not finish"
  grep -Eq 'Release\): [0-9]+ passed, 0 failed' "$log" || die "test.sh is not green"
  grep -Eq 'summary: [0-9]+ passed, 0 failed' "$log" || die "the examples are not green"
  bad=$(grep -E 'rc=[1-9]|BUILD FAIL|FAIL=[1-9]|^FAIL' "$log" | head -3 || true); [ -z "$bad" ] || die "red bar: $bad"
  if ! git merge-base --is-ancestor master "$branch"; then
    f=$(git diff --name-only "$base" master | grep -Ev '^(internal/|doc/[^ ]*\.md$)' | head -3 || true)
    [ -z "$f" ] || die "master changed since prepare: $f"
    git -C "$wt" rebase -q master
  fi
  # No commit already on master may be silently reverted by the stack.
  chk=$(mktemp -d "$repo/scratch/landchk.XXXX"); git worktree add -q --detach "$chk/t" "$branch"
  bad=
  for c in $(git rev-list origin/master..master); do
    git show --format= "$c" > "$chk/p.diff"
    git apply --check "$chk/p.diff" 2>/dev/null && continue
    if git -C "$chk/t" apply --check "$chk/p.diff" 2>/dev/null; then bad=$c; break; fi
  done
  git worktree remove --force "$chk/t"; rm -f "$chk/p.diff"; rmdir "$chk"
  [ -z "$bad" ] || die "the stack drops $(git log -1 --format='%h %s' "$bad")"
  git merge -q --ff-only "$branch"
  git log --reverse --format='LANDED %h %s' "HEAD~$n..HEAD" | cut -c1-100
  git worktree remove --force "$wt"; git branch -q -D "$branch"
  tail -n +2 "$state" | while read -r sha b; do
    tree=$(wt_of "$b")
    if [ "$(git rev-parse -q --verify "refs/heads/$b")" != "$sha" ] || { [ -n "$tree" ] && ! clean "$tree"; }; then
      echo "KEPT $b: it changed after prepare"; continue; fi
    if [ -n "$tree" ]; then
      # Keep the probe sources; everything compiled goes with the worktree.
      if [ -d "$tree/scratch" ]; then
        mkdir -p "$repo/scratch/repro_keep/${b#fix/}"
        rsync -a --prune-empty-dirs --exclude='.cflat/' --include='*/' --include='*.cb' --include='*.py' --include='*.sh' \
          --include='*.md' --include='*.txt' --include='*.h' --include='*.hpp' --include='*.c' --include='*.cpp' --exclude='*' \
          "$tree/scratch/" "$repo/scratch/repro_keep/${b#fix/}/" || { echo "KEPT $b: its probes could not be saved"; continue; }
      fi
      git worktree remove --force "$tree"
    fi
    git branch -q -D "$b"
  done
  rm -f "$state"
}
case $cmd in prepare) prepare "$@";; land) land "$@";; *) die "unknown command $cmd";; esac
