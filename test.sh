#!/usr/bin/env bash
# test.sh - POSIX (Linux/WSL + macOS arm64) counterpart of test.bat.
#
# Compiles and runs the platform-portable subset of Test/*.cb against the
# native ELF cflat built by `cmake --preset linux-x64-release` (deployed to
# x64/<Config>/cflat), plus the Test/errors/*.cb and explicit policy negatives.
# Runs in
# parallel with a per-test timeout and prints a PASS/FAIL/SKIP summary.
#
# Usage:
#   ./test.sh            # Release (default)
#   ./test.sh Debug      # Debug
#   ./test.sh -j 8       # cap parallelism (default: nproc)
#   ./test.sh --run      # opt-in in-process JIT smoke set
#
# Like test.bat, this warms the local bitcode cache up front; after the first pass it re-runs
# `cflat --init-local-prune` and the negative tests against the warm bitcode cache. --init reconstructs compiler
# state from a hand-written serializer (a second code path), so a field the
# analysis reads but that is missing from the serializer is silently dropped on a
# warm cache - the expect_error then stops firing. The warm pass catches that here
# instead of only on Windows. See
# internal/issue/init-cache-state-drop-invisible-on-posix.md.
#
# Per-test compiler flags: a first line `// cflat-args: <flags>` in a Test/*.cb is read by
# cb_extra_args() below and appended to that test's compile command. Error fixtures use a
# `<name>.cb.flags` sidecar instead (flags=..., see run_err).
#
# SKIP list: tests that cannot pass on Linux because they exercise Windows-only
# functionality. These are TEST-CONTENT or unrelated-subsystem limitations, not
# core-library gaps (every portable core library compiles + runs on Linux).
#
# Keep this list HONEST: a test whose only Windows tie is an incidental symbol does
# not belong here. test_basic, test_stream, test_process and test_core were each
# skipped for one such reason (a Win32 extern, os.windows.* stdio, a hardcoded `cmd`
# shell -- and test_core for no reason at all) and were hiding thousands of lines of
# portable coverage. Before adding a test here, prove the whole file is Windows-bound.
#
# C interop is NOT on this list: test_c_interop binds the mathlib fixture, which
# cinterop/build_mathlib.sh rebuilds from source above (the archive keeps its .lib name
# on every platform), and test_crt binds the system CRT headers straight from the SDK.
#
# Remaining, genuinely Windows-only:
#   - Windows-only features (WinMD, the Win32/console test suites)
set -u

CONFIG=Release
JOBS=$(nproc 2>/dev/null || echo 4)
RUN_MODE=0
while [ $# -gt 0 ]; do
  case "$1" in
    Debug|debug)     CONFIG=Debug ;;
    Release|release) CONFIG=Release ;;
    --run)           RUN_MODE=1 ;;
    -j) shift; JOBS="$1" ;;
    *) echo "unknown arg: $1"; exit 2 ;;
  esac
  shift
done

SCRIPT_START=$(date +%s)
ROOT="$(cd "$(dirname "$0")" && pwd)"
CFLAT="$ROOT/x64/$CONFIG/cflat"
SRC="$ROOT/Test"
LIB="$ROOT/Test/library"
LOCALE_DIR="$ROOT/cflat/locales"
OUT="$ROOT/out-linux"
RES="$OUT/results"
# 240: test_cpp_interop cold-compiles in ~117 s standalone (every C++ type request re-runs
# clang; see internal/issue/p2/cpp-interop-fixture-near-timeout.md). test.bat uses 600.
TIMEOUT_SECS=240
# The three cpp-interop files: cold compile measured 197-237 s on 2026-09-16/17 under suite load
# for the single file they were split from, so each gets its own budget instead of raising the
# global one (same issue file).
HEAVY_TIMEOUT_SECS=900
HEAVY_TESTS=" test_cpp_interop test_cpp_interop_template test_cpp_interop_bridge "

# GNU coreutils timeout: `timeout` on Linux, `gtimeout` on macOS (brew coreutils).
# Fall back to no wrapper if neither exists so tests still run (just unbounded).
if command -v timeout >/dev/null 2>&1; then
  TIMEOUT="timeout $TIMEOUT_SECS"
elif command -v gtimeout >/dev/null 2>&1; then
  TIMEOUT="gtimeout $TIMEOUT_SECS"
else
  echo "warning: no timeout/gtimeout found (brew install coreutils on macOS); running without per-test timeout"
  TIMEOUT=""
fi

if [ ! -x "$CFLAT" ]; then
  echo "cflat not found at $CFLAT - build it first:"
  echo "  cmake --preset linux-x64-${CONFIG,,} && cmake --build --preset linux-x64-${CONFIG,,}"
  exit 1
fi

rm -rf "$RES"; mkdir -p "$RES"

# Pre-build the C-interop fixture archive so test_c_interop.cb can bind it (the
# counterpart to test.bat's build_mathlib.bat call).
if [ -x "$SRC/cinterop/build_mathlib.sh" ]; then
  "$SRC/cinterop/build_mathlib.sh" >/dev/null 2>&1 \
    || echo "WARNING: failed to build cinterop fixture lib - test_c_interop may fail"
fi

# Windows-only .cb tests - see header comment for the category of each.
SKIP="test_helper \
  test_windows test_windows_cache test_winmd"

# OS-specific skip: the per-thread FP environment is implemented on Windows (_controlfp_s
# -> MXCSR) and on macOS/arm64 (FPCR.FZ via fegetenv/fesetenv), but core/thread.cb's
# __fp_apply is still a no-op on Linux (x86 MXCSR not ported), so flush-to-zero cannot
# take effect there. See internal/issue/fpenv-not-ported-to-linux.md.
case "$(uname -s)" in
  Linux) SKIP="$SKIP test_fpenv" ;;
esac

# Architecture-specific skips: test_intrinsic asserts __X86__==1 and exercises the
# x86 RDTSCP/LFENCE/PAUSE intrinsics, so it cannot pass on arm64 (Apple Silicon).
case "$(uname -m)" in
  arm64|aarch64) SKIP="$SKIP test_intrinsic" ;;
esac

# Windows-only negative tests: they assert messages tied to Windows headers
# (windows.h / tlhelp32.h C-interop), the Windows core externs (os.windows.fwrite), or
# WinMD/WinRT metadata, none of which exist on Linux/macOS. A WinMD import is rejected
# outright off-Windows, so the expected error never gets a chance to fire.
ERR_SKIP="err_orphan_header err_c_struct_incomplete_by_value err_extern_collides_with_core \
  err_winmd_alias_collides_with_interface"

is_skipped() {
  for s in $SKIP; do [ "$1" = "$s" ] && return 0; done
  return 1
}
is_err_skipped() {
  for s in $ERR_SKIP; do [ "$1" = "$s" ] && return 0; done
  return 1
}

cpp_budget_enabled() {
  case "${CFLAT_CPP_INCREMENTAL:-}" in
    0|off|false) return 1 ;;
  esac
  return 0
}

is_cpp_interop_test() {
  case "$1" in
    test_cpp_interop*) return 0 ;;
  esac
  return 1
}

# Millisecond wall clock: bash's $SECONDS is too coarse and BSD date has no %N,
# so use perl Time::HiRes (present on macOS and Linux), falling back to seconds.
now_ms() {
  if command -v perl >/dev/null 2>&1; then
    perl -MTime::HiRes=time -e 'printf "%d", time()*1000'
  else
    echo $(( $(date +%s) * 1000 ))
  fi
}

# write_result <name> <status> <start_ms> - one-line .result plus a .time sidecar.
write_result() {
  local ms; ms=$(( $(now_ms) - $3 ))
  echo "$2" >"$RES/$1.result"
  echo "$ms" >"$RES/$1.time"
}

# Per-test compiler flags: a Test/*.cb whose FIRST line is `// cflat-args: <flags>` is compiled
# with those extra flags appended. One line in the test itself, so the flag travels with the test
# instead of becoming a name-matched special case in this script.
cb_extra_args() {
  local first; first="$(head -n 1 "$1" 2>/dev/null)"
  case "$first" in
    '// cflat-args:'*) printf '%s' "${first#'// cflat-args:'}" ;;
  esac
}

# A FIRST line `// cflat-twin-args: <flags>` keeps the default compile and runs the test a second
# time with those flags (e.g. -O2), so one file is covered at both optimization levels.
cb_twin_args() {
  local first; first="$(head -n 1 "$1" 2>/dev/null)"
  case "$first" in
    '// cflat-twin-args:'*) printf '%s' "${first#'// cflat-twin-args:'}" ;;
  esac
}

# Worker: compile (and for .cb run) one test, writing a one-line .result file.
run_cb() {
  local f="$1" n; n="$(basename "$f" .cb)"
  local log="$RES/$n.log" status t0; t0=$(now_ms)
  local -a xargs_cb=()
  read -r -a xargs_cb <<< "$(cb_extra_args "$f")"
  if cpp_budget_enabled; then
    xargs_cb+=(--error-on-cpp-reparse)
  fi
  local TIMEOUT="$TIMEOUT"
  case "$HEAVY_TESTS" in *" $n "*) TIMEOUT="${TIMEOUT/$TIMEOUT_SECS/$HEAVY_TIMEOUT_SECS}" ;; esac
  if [ "$RUN_MODE" -eq 1 ]; then
    if $TIMEOUT "$CFLAT" "$f" -i "$LIB" --locale-dir "$LOCALE_DIR" \
        ${xargs_cb[@]+"${xargs_cb[@]}"} --run --nologo >"$log" 2>&1; then
      status="PASS"
    else
      status="FAIL run"
    fi
  elif ! $TIMEOUT "$CFLAT" "$f" -i "$LIB" --locale-dir "$LOCALE_DIR" \
        ${xargs_cb[@]+"${xargs_cb[@]}"} -o "$RES/$n.bin" >"$log" 2>&1; then
    status="FAIL compile"
  elif $TIMEOUT "$RES/$n.bin" </dev/null >>"$log" 2>&1; then
    status="PASS"
  else
    status="FAIL run(rc=$?)"
  fi
  local -a twin_cb=()
  read -r -a twin_cb <<< "$(cb_twin_args "$f")"
  if [ "$status" = "PASS" ] && [ "$RUN_MODE" -eq 0 ] && [ "${#twin_cb[@]}" -gt 0 ]; then
    if ! $TIMEOUT "$CFLAT" "$f" -i "$LIB" --locale-dir "$LOCALE_DIR" \
          ${xargs_cb[@]+"${xargs_cb[@]}"} "${twin_cb[@]}" -o "$RES/$n.twin.bin" >>"$log" 2>&1; then
      status="FAIL compile(${twin_cb[*]})"
    else
      $TIMEOUT "$RES/$n.twin.bin" </dev/null >>"$log" 2>&1
      local twin_rc=$?
      [ "$twin_rc" -eq 0 ] || status="FAIL run(${twin_cb[*]}, rc=$twin_rc)"
    fi
  fi
  write_result "$n" "$status" "$t0"
}

load_err_flags() {
  local sidecar="$1" line value
  ERR_FLAGS=()
  ERR_EXPECT_EXIT=""
  ERR_EXPECT_OUTPUT=""
  ERR_LINK=""
  if [ -f "$sidecar" ]; then
    while IFS= read -r line || [ -n "$line" ]; do
      case "$line" in
        flags=*)
          value="${line#flags=}"
          local -a sidecar_flags=()
          read -r -a sidecar_flags <<< "$value"
          ERR_FLAGS+=("${sidecar_flags[@]}")
          ;;
        expect_exit=*) ERR_EXPECT_EXIT="${line#expect_exit=}" ;;
        expect_output=*) ERR_EXPECT_OUTPUT="${line#expect_output=}" ;;
        link=*) ERR_LINK="${line#link=}" ;;
      esac
    done <"$sidecar"
  fi
}

check_err_result() {
  local rc="$1" log="$2"
  if [ "$ERR_EXPECT_EXIT" = "nonzero" ]; then
    [ "$rc" -ne 0 ] && [ -n "$ERR_EXPECT_OUTPUT" ] \
      && grep -Fq -- "$ERR_EXPECT_OUTPUT" "$log"
    return
  fi
  [ "$rc" -eq 0 ]
}

# Mode args for a sidecar fixture: `link=1` compiles and links to $RES/<name>.out (a link-time
# failure is the leg) instead of --check.
err_mode_args() {
  if [ "$ERR_LINK" = "1" ]; then ERR_MODE=(-o "$RES/$1.out"); else ERR_MODE=(--check); fi
}

# Worker: an err_*.cb passes when expect_error matches, or when its sidecar expects
# a nonzero exit and an output substring.
run_err() {
  local f="$1" n; n="$(basename "$f" .cb)"
  local log="$RES/$n.log" rc=0 t0; t0=$(now_ms)
  local -a compiler_env=()
  local -a tu_check=()
  if [ "$n" = "err_cpp_header_parse_budget" ]; then
    compiler_env=(env CFLAT_CPP_MAX_HEADER_PARSES=0)
  elif cpp_budget_enabled; then
    tu_check=(--error-on-cpp-reparse)
  fi
  load_err_flags "$f.flags"
  err_mode_args "$n"
  $TIMEOUT "${compiler_env[@]}" "$CFLAT" "$f" -i "$LIB" --locale pseudo --locale-dir "$LOCALE_DIR" "${ERR_MODE[@]}" \
    ${tu_check[@]+"${tu_check[@]}"} ${ERR_FLAGS[@]+"${ERR_FLAGS[@]}"} >"$log" 2>&1 || rc=$?
  if check_err_result "$rc" "$log"; then
    write_result "$n" "PASS" "$t0"
  else
    write_result "$n" "FAIL" "$t0"
  fi
}

# Warm-cache worker: same negative test, but run after `cflat --init`, so the
# compiler state comes from the bitcode-cache serializer rather than a fresh parse.
# A ".warm" suffix keeps its result/log distinct from the cold run's.
run_err_warm() {
  local f="$1" n; n="$(basename "$f" .cb).warm"
  local log="$RES/$n.log" rc=0 t0; t0=$(now_ms)
  local -a compiler_env=()
  if [ "${n%.warm}" = "err_cpp_header_parse_budget" ]; then
    compiler_env=(env CFLAT_CPP_MAX_HEADER_PARSES=0)
  fi
  load_err_flags "$f.flags"
  err_mode_args "$n"
  $TIMEOUT "${compiler_env[@]}" "$CFLAT" "$f" -i "$LIB" --locale pseudo --locale-dir "$LOCALE_DIR" "${ERR_MODE[@]}" \
    ${ERR_FLAGS[@]+"${ERR_FLAGS[@]}"} >"$log" 2>&1 || rc=$?
  if check_err_result "$rc" "$log"; then
    write_result "$n" "PASS" "$t0"
  else
    write_result "$n" "FAIL" "$t0"
  fi
}

# One pool for the positive tests and the cold negative pass: the negatives fill the cores the
# short positive tests free while the C++ interop fixtures (queued first) are still compiling.
run_cb_or_err() {
  case "$1" in
    */errors/*) run_err "$1" ;;
    *) run_cb "$1" ;;
  esac
}

export -f run_cb_or_err run_cb cb_extra_args cb_twin_args load_err_flags check_err_result err_mode_args run_err run_err_warm \
  is_cpp_interop_test cpp_budget_enabled is_skipped \
  now_ms write_result
export CFLAT LIB LOCALE_DIR RES TIMEOUT RUN_MODE TIMEOUT_SECS HEAVY_TIMEOUT_SECS HEAVY_TESTS

# The JIT path is deliberately opt-in. This list excludes fixtures that require a prebuilt C
# library or the C-backed HeapAudit oracle; those remain AOT-only by design. The macOS JIT
# keeps its image mapped until host exit, so test_program is included for its program and
# real-C imported program adapters.
RUN_TESTS="test_allocators test_basic test_bitmap test_c test_com test_core test_crt \
  test_cpp_interop test_filesystem test_fpenv test_function_ptr test_generics test_hpc test_hpc_kernels \
  test_import_group test_initializer_list test_interface test_linear_mat test_math test_module \
  test_operators test_parallel test_process test_program test_random test_regex \
  test_socket test_stdio test_stream test_sync test_terminal test_threadpool test_time test_vectorize"

# Build the work list, then fan out across $JOBS workers via xargs -P.
cb_list=""
cpp_list=""
if [ "$RUN_MODE" -eq 1 ]; then
  for n in $RUN_TESTS; do
    f="$SRC/$n.cb"
    [ -f "$f" ] || { echo "missing opt-in --run fixture: $f"; exit 1; }
    is_skipped "$n" && continue
    if is_cpp_interop_test "$n"; then cpp_list="$cpp_list$f"$'\n';
    else cb_list="$cb_list$f"$'\n'; fi
  done
else
  for f in "$SRC"/test_*.cb; do
    n="$(basename "$f" .cb)"
    is_skipped "$n" && continue
    if is_cpp_interop_test "$n"; then cpp_list="$cpp_list$f"$'\n';
    else cb_list="$cb_list$f"$'\n'; fi
  done
fi
err_list=""
err_files=()
err_discovery_files=()
err_sidecar_files=()
if [ -d "$SRC/errors" ]; then
  for f in "$SRC"/errors/err_*.cb; do
    n="$(basename "$f" .cb)"
    is_err_skipped "$n" && continue
    err_list="$err_list$f"$'\n'
    err_files+=("$f")
    # A fixture with a `.cb.flags` sidecar is discovered one at a time below, with its flags.
    if [ -f "$f.flags" ]; then
      err_sidecar_files+=("$f")
    elif [ "$n" != "err_cpp_header_parse_budget" ]; then
      err_discovery_files+=("$f")
    fi
  done
  if [ -d "$SRC/errors/policy" ]; then
    for f in "$SRC"/errors/policy/err_*.cb; do
      [ -f "$f" ] || continue
      n="$(basename "$f" .cb)"
      is_err_skipped "$n" && continue
      err_list="$err_list$f"$'\n'
      err_files+=("$f")
    done
  fi
fi

# Warm the local bitcode cache up front, as test.bat does: after a rebuild the core bitcode is
# stale and every compile below would re-parse core from source (~0.4 s per err test).
# The --init-local-prune before the warm pass below stays the gating, reported call.
"$CFLAT" --init-local-prune >"$RES/_init_pre.log" 2>&1

if [ "$RUN_MODE" -eq 0 ] && [ -f "$SRC/errors/err_cpp_header_parse_budget.cb" ]; then
  if ! CFLAT_CPP_MAX_HEADER_PARSES=0 "$CFLAT" --locale pseudo --update-locale en-pseudo \
      --locale-dir "$LOCALE_DIR" --check -i "$LIB" \
      "$SRC/errors/err_cpp_header_parse_budget.cb" >"$RES/_header_budget_locale.log" 2>&1; then
    echo "FAIL: header-parse budget diagnostic discovery failed"
    tail -n 20 "$RES/_header_budget_locale.log"
    exit 1
  fi
fi

# The C++ interop fixtures are the suite's long pole and compile in the en locale, which the
# discovery passes below never write: start them now instead of after ~2 min of serial discovery.
cpp_pid=""
pool_jobs="$JOBS"
# Stops the early fixtures (the xargs and every process under it, by PID) when the suite exits early.
kill_tree() {
  local child
  for child in $(pgrep -P "$1"); do kill_tree "$child"; done
  kill "$1" 2>/dev/null
}
if [ "$RUN_MODE" -eq 0 ] && [ -n "$cpp_list" ]; then
  printf '%s' "$cpp_list" | grep -v '^$' | xargs -P "$JOBS" -I{} bash -c 'run_cb_or_err "$@"' _ {} &
  cpp_pid=$!
  # The pool below runs beside them: keep the total at $JOBS compiles.
  cpp_count=$(printf '%s' "$cpp_list" | grep -c .)
  pool_jobs=$(( JOBS > cpp_count ? JOBS - cpp_count : 1 ))
  cpp_list=""
fi

# Discovery pass: the error suite is the authoritative diagnostic inventory. Run it
# serially with pseudo output so expect_error continues to match source English while
# --update-locale records every template encountered by the batch.
if [ "$RUN_MODE" -eq 0 ] && [ "${#err_discovery_files[@]}" -gt 0 ]; then
  if ! "$CFLAT" --locale pseudo --update-locale en-pseudo --locale-dir "$LOCALE_DIR" \
      --check -i "$LIB" "${err_discovery_files[@]}" >"$RES/_locale.log" 2>&1; then
    echo "FAIL: pseudo-locale diagnostic discovery failed"
    # Name the failing fixtures with the output that led to each FAIL, then the batch summary.
    grep -B 8 "^FAIL: " "$RES/_locale.log" | tail -n 40
    tail -n 1 "$RES/_locale.log"
    [ -n "$cpp_pid" ] && kill_tree "$cpp_pid"
    exit 1
  fi
fi

# Sidecar fixtures (every policy fixture, plus any top-level err_*.cb with a `.cb.flags`) carry
# their own flags, so discover their diagnostic templates one file at a time; expected failures
# are data, not discovery errors.
if [ "$RUN_MODE" -eq 0 ]; then
  for f in "${err_sidecar_files[@]}" "$SRC"/errors/policy/err_*.cb; do
    [ -f "$f" ] || continue
    load_err_flags "$f.flags"
    "$CFLAT" --locale pseudo --update-locale en-pseudo --locale-dir "$LOCALE_DIR" \
      --check -i "$LIB" ${ERR_FLAGS[@]+"${ERR_FLAGS[@]}"} "$f" >"$RES/$(basename "$f").locale.log" 2>&1 || true
  done
fi

# Test-leg lint (utilities/lint_test_legs.py): each failing check writes one lint_*.result into
# $RES, so it counts as one failed test with file:line. A lint that dies without a verdict fails too.
run_leg_lint() {
  local phase="$1" rc=0
  # ERR_SKIP fixtures write no log on purpose; any other fixture without one fails check 1.
  python3 "$ROOT/utilities/lint_test_legs.py" --phase "$phase" --results "$RES" --skip "$ERR_SKIP" \
    >"$RES/_lint_$phase.log" 2>&1 || rc=$?
  grep -E '^LINT (FAIL|NOTE)' "$RES/_lint_$phase.log"
  tail -n 1 "$RES/_lint_$phase.log"
  # Exit 1 with the summary line is a lint verdict; anything else (traceback, exit 2) is a crash.
  if [ "$rc" -ne 0 ] && ! grep -q '^LINT: [0-9]* failure' "$RES/_lint_$phase.log"; then
    echo "FAIL: leg lint ($phase) exited $rc" >"$RES/lint_${phase}_crashed.result"
    cp "$RES/_lint_$phase.log" "$RES/lint_${phase}_crashed.log"
  fi
}
# Runs in the background beside the test pool (private cache dir, own result file): it is a
# ~50 s chain of serial compiles that used to add straight onto the suite wall time.
# C++ request cache consistency across compiles sharing one cache. (1) A store for program b
# must not prune program a's still-valid entries once their markers are past the prune grace
# (the prune used to delete by age alone, under concurrent readers). (2) An entry stamped by
# another compiler build must be a miss ("compiler build"), both with =1 and with the default
# unset switch, and the compile still succeeds.
# (3)/(4) demand replay across compiles; (5) a store by ANOTHER build must not prune either;
# (6) with CFLAT_CACHE_BUILD_STAMP=0 entries survive a rebuild. (2) and (5) exercise stamping;
# (7) an edit to a header reached only through another import's #include misses
# that import's entries and demand companion, repeated edits do not grow the request entries,
# and a touch-only change still hits. (8) a same-stamp primary-header edit invalidates the
# demand companion even when no type request independently hashes the header. (9) a poisoned
# body verdict from one program does not leak into another through a shared request entry.
run_cxx_request_cache_consistency() {
  cc_name="cxx_request_cache_consistency"
  cc_dir="$RES/$cc_name.d"
  cc_log="$RES/$cc_name.log"
  cc_t0=$(now_ms)
  rm -rf "$cc_dir"; mkdir -p "$cc_dir/cache"
  [ -d "$(dirname "$CFLAT")/.cflat/runtime" ] && cp -R "$(dirname "$CFLAT")/.cflat/runtime" "$cc_dir/cache/"
  printf '%s\n' 'import cpp "vector";' 'int main()' '{' '    std.vector<int> v = default;' \
    '    v.push_back(40);' '    v.push_back(2);' '    return v[0] + v[1] == 42 ? 0 : 1;' '}' \
    >"$cc_dir/a.cb"
  printf '%s\n' 'import cpp "vector";' 'int main()' '{' '    std.vector<double> v = default;' \
    '    v.push_back(40.0);' '    v.push_back(2.0);' '    return (int)(v[0] + v[1]) == 42 ? 0 : 1;' '}' \
    >"$cc_dir/b.cb"
  cc_compile() {
    local rc=0
    CFLAT_CACHE_DIR="$cc_dir/cache" $TIMEOUT "$CFLAT" "$cc_dir/$1.cb" -B -o "$cc_dir/$2.bin" "${@:3}" \
      >"$cc_dir/$2.log" 2>"$cc_dir/$2.err" || rc=$?
    cat "$cc_dir/$2.err" >>"$cc_dir/$2.log"
    [ "$rc" -eq 0 ] && "$cc_dir/$2.bin"
  }
  cc_fail=""
  if ! cc_compile a a_cold || ! cc_compile a a_ctl -v; then cc_fail="compile of a failed"
  else
    # Probes that are never stored miss on every run; the control counts them.
    cc_ctl="$(grep -c "request cache MISS" "$cc_dir/a_ctl.log")/$(grep -c "request cache HIT" "$cc_dir/a_ctl.log")"
    perl -e 'my $t = time - 1200; utime $t, $t, @ARGV' "$cc_dir"/cache/cheaders/v*/*.rq
    if ! cc_compile b b_store; then cc_fail="compile of b failed"
    elif ! cc_compile a a_warm -v; then cc_fail="warm compile of a failed"
    else
      cc_now="$(grep -c "request cache MISS" "$cc_dir/a_warm.log")/$(grep -c "request cache HIT" "$cc_dir/a_warm.log")"
      if [ "$cc_now" != "$cc_ctl" ] || [ "${cc_ctl#*/}" = 0 ]; then
        cc_fail="b's store pruned a's live entries (a warm misses/hits: $cc_now, control $cc_ctl)"
      # (1b) a hit re-dates its marker, which the 30-day residue prune reads as last use.
      elif cc_entry=$(grep -l '"cxxRequestKey":"|RQstd::vector<int>' "$cc_dir"/cache/cheaders/v*/*.json | head -n 1)
           cc_entry="${cc_entry%/*}"/*-"$(basename "$cc_entry" .json)".rq
           perl -e 'my $t = time - 2 * 86400; utime $t, $t, @ARGV' $cc_entry
           ! cc_compile a a_warm2; then cc_fail="warm compile of a over aged markers failed"
      elif [ -z "$(find $cc_entry -mtime -1)" ]; then
        cc_fail="a cache hit did not re-date its request marker ($cc_entry)"
      else
        # (2) restamp every entry, then forge one for explicit and default-on checks.
        if ! CFLAT_CACHE_BUILD_STAMP=1 cc_compile a a_stamped; then cc_fail="compile of a with the build stamp on failed"
        else
          cc_entry=$(grep -l '"cxxRequestKey":"|RQstd::vector<int>' "$cc_dir"/cache/cheaders/v*/*.json | head -n 1)
          perl -pi -e 's/"cstamp":"[^"]*"/"cstamp":"another-build"/' "$cc_entry"
        fi
        if [ -n "$cc_fail" ]; then :
        elif ! CFLAT_CACHE_BUILD_STAMP=1 cc_compile a a_mixed -v; then cc_fail="compile of a over a foreign-build entry failed"
        elif [ "$(grep -c 'request cache MISS for std::vector<int>.*(compiler build)' "$cc_dir/a_mixed.log")" != 1 ]; then
          cc_fail="an entry stamped by another build was not exactly one 'compiler build' miss"
        elif ! (perl -pi -e 's/"cstamp":"[^"]*"/"cstamp":"another-build"/' "$cc_entry"; \
                unset CFLAT_CACHE_BUILD_STAMP; cc_compile a a_default_mixed -v); then
          cc_fail="compile of a over a foreign-build entry with the default stamp setting failed"
        elif [ "$(grep -c 'request cache MISS for std::vector<int>.*(compiler build)' "$cc_dir/a_default_mixed.log")" != 1 ]; then
          cc_fail="the default stamp setting did not produce exactly one 'compiler build' miss"
        else
          # (3) Entries stored by two cold compiles (separate caches, merged) replay into one
          # interpreter for a program needing both: their chunk names must not collide.
          mkdir -p "$cc_dir/m1" "$cc_dir/m2"
          [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$cc_dir/m1/" \
            && cp -R "$cc_dir/cache/runtime" "$cc_dir/m2/"
          printf '%s\n' 'import cpp "vector";' 'int main()' '{' '    std.vector<int> v = default;' \
            '    v.push_back(40);' '    v.push_back(2);' '    std.vector<double> w = default;' \
            '    w.push_back(40.0);' '    w.push_back(2.0);' \
            '    return v[0] + v[1] == 42 && (int)(w[0] + w[1]) == 42 ? 0 : 1;' '}' >"$cc_dir/ab.cb"
          if ! (CFLAT_CACHE_DIR="$cc_dir/m1" $TIMEOUT "$CFLAT" "$cc_dir/a.cb" -B -o "$cc_dir/a.bin" \
                  >"$cc_dir/m1.log" 2>&1 \
                && CFLAT_CACHE_DIR="$cc_dir/m2" $TIMEOUT "$CFLAT" "$cc_dir/b.cb" -B -o "$cc_dir/b.bin" \
                  >"$cc_dir/m2.log" 2>&1); then
            cc_fail="cold compile into a separate cache failed"
          else
            for cc_f in "$cc_dir"/m2/cheaders/*/*.json "$cc_dir"/m2/cheaders/*/*.rq; do
              cc_t="$cc_dir/m1/cheaders/${cc_f#"$cc_dir"/m2/cheaders/}"
              [ -e "$cc_t" ] || cp "$cc_f" "$cc_t"
            done
            if ! CFLAT_CACHE_DIR="$cc_dir/m1" $TIMEOUT "$CFLAT" "$cc_dir/ab.cb" -B -o "$cc_dir/ab.bin" -v \
                >"$cc_dir/ab.log" 2>&1 || ! "$cc_dir/ab.bin"; then
              cc_fail="program over merged entries failed"
            elif grep -q "demand replay failed" "$cc_dir/ab.log"; then
              cc_fail="replaying two compiles' entries failed: $(grep -o 'demand replay failed ([^)]*' "$cc_dir/ab.log" | head -n 1)"
            elif ! grep -q "replayed [0-9]* cached chunk" "$cc_dir/ab.log"; then
              cc_fail="program over merged entries did not replay (leg is vacuous)"
            else
              # (4) p1 stores two requests sharing a [cpp] struct prefix (the second chunk parsed
              # with that prefix already seen); p2 needs only the second. Its replay must still
              # declare the struct ('undeclared identifier __cflat_user' before the fix).
              mkdir -p "$cc_dir/m3"
              [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$cc_dir/m3/"
              printf '%s\n' 'import cpp "vector";' '[cpp] struct Leaf' '{' '    int v = 0;' '};' \
                'int main()' '{' '    std.vector<Leaf> a = default;' '    Leaf one = default;' \
                '    one.v = 40;' '    Leaf two = default;' '    two.v = 40;' '    a.push_back(move two);' \
                '    std.vector<Leaf*> b = default;' '    b.push_back(&one);' \
                '    return a[0].v + 2 == 42 && b[0].v == 40 && b.size() == 1 ? 0 : 1;' '}' >"$cc_dir/p1.cb"
              printf '%s\n' 'import cpp "vector";' '[cpp] struct Leaf' '{' '    int v = 0;' '};' \
                'int main()' '{' '    Leaf one = default;' '    one.v = 40;' \
                '    std.vector<Leaf*> b = default;' '    b.push_back(&one);' \
                '    return b[0].v + 2 == 42 && b.size() == 1 ? 0 : 1;' '}' >"$cc_dir/p2.cb"
              if ! CFLAT_CACHE_DIR="$cc_dir/m3" $TIMEOUT "$CFLAT" "$cc_dir/p1.cb" -B -o "$cc_dir/p1.bin" \
                  >"$cc_dir/p1.log" 2>&1 || ! "$cc_dir/p1.bin"; then
                cc_fail="cold compile of p1 failed"
              elif ! CFLAT_CACHE_DIR="$cc_dir/m3" $TIMEOUT "$CFLAT" "$cc_dir/p2.cb" -B -o "$cc_dir/p2.bin" -v \
                  >"$cc_dir/p2.log" 2>&1 || ! "$cc_dir/p2.bin"; then
                cc_fail="p2 over p1's entries failed"
              elif grep -q "demand replay failed" "$cc_dir/p2.log"; then
                cc_fail="replaying a subset of p1's chunks failed: $(grep -o 'demand replay failed ([^)]*' "$cc_dir/p2.log" | head -n 1)"
              elif ! grep -q "replayed [0-9]* cached chunk" "$cc_dir/p2.log"; then
                cc_fail="p2 did not replay p1's chunks (leg is vacuous)"
              else
                # (5) A second cflat build (a copy of the exe: new mtime, so a new build stamp)
                # stores into the group with the stamp switch on; a's aged, still-valid entries
                # must survive its prune. (6) With the switch off (default), a's entries must
                # survive a rebuild: the second build compiles a warm.
                mkdir -p "$cc_dir/alt" "$cc_dir/m4" "$cc_dir/m5"
                for cc_f in "$(dirname "$CFLAT")"/*; do
                  [ "$cc_f" = "$CFLAT" ] || ln -s "$cc_f" "$cc_dir/alt/"
                done
                cp -c "$CFLAT" "$cc_dir/alt/" 2>/dev/null || cp "$CFLAT" "$cc_dir/alt/"
                touch "$cc_dir/alt/$(basename "$CFLAT")"
                cc_alt="$cc_dir/alt/$(basename "$CFLAT")"
                # A private copy for build A: a rebuild or touch of $CFLAT mid-check would restamp A.
                mkdir -p "$cc_dir/prim"
                for cc_f in "$(dirname "$CFLAT")"/*; do
                  [ "$cc_f" = "$CFLAT" ] || ln -s "$cc_f" "$cc_dir/prim/"
                done
                cp -p "$CFLAT" "$cc_dir/prim/"; cc_prim="$cc_dir/prim/$(basename "$CFLAT")"
                [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$cc_dir/m4/" \
                  && cp -R "$cc_dir/cache/runtime" "$cc_dir/m5/"
                cc_run() { # <cache> <exe> <program> <log> [args]
                  CFLAT_CACHE_DIR="$cc_dir/$1" $TIMEOUT "$2" "$cc_dir/$3.cb" -B -o "$cc_dir/$3.bin" "${@:5}" \
                    >"$cc_dir/$4.log" 2>&1 && "$cc_dir/$3.bin"
                }
                cc_counts() { echo "$(grep -c "request cache MISS" "$cc_dir/$1.log")/$(grep -c "request cache HIT" "$cc_dir/$1.log")"; }
                export CFLAT_CACHE_BUILD_STAMP=1
                if ! cc_run m4 "$cc_prim" a x_cold || ! cc_run m4 "$cc_prim" a x_ctl -v; then
                  cc_fail="compile of a into the cross-build cache failed"
                else
                  cc_ctl=$(cc_counts x_ctl)
                  perl -e 'my $t = time - 1200; utime $t, $t, @ARGV' "$cc_dir"/m4/cheaders/v*/*.rq
                  if ! cc_run m4 "$cc_alt" b x_store; then
                    cc_fail="compile of b by a second build failed"
                  elif ! cc_run m4 "$cc_prim" a x_warm -v; then
                    cc_fail="warm compile of a after the second build's store failed"
                  else
                    cc_now=$(cc_counts x_warm)
                    if [ "$cc_now" != "$cc_ctl" ] || [ "${cc_ctl#*/}" = 0 ]; then
                      cc_fail="another build's store pruned a's live entries (a warm misses/hits: $cc_now, control $cc_ctl)"
                    fi
                  fi
                fi
                export CFLAT_CACHE_BUILD_STAMP=0
                if [ -n "$cc_fail" ]; then :
                elif ! cc_run m5 "$CFLAT" a y_cold || ! cc_run m5 "$CFLAT" a y_ctl -v; then
                  cc_fail="compile of a with the build stamp off failed"
                elif ! cc_run m5 "$cc_alt" a y_rebuilt -v; then
                  cc_fail="compile of a by a rebuilt cflat failed"
                else
                  cc_ctl=$(cc_counts y_ctl); cc_now=$(cc_counts y_rebuilt)
                  if [ "$cc_now" != "$cc_ctl" ] || [ "${cc_ctl#*/}" = 0 ] \
                      || grep -q "compiler build" "$cc_dir/y_rebuilt.log"; then
                    cc_fail="with the build stamp off a rebuild went cold (misses/hits: $cc_now, control $cc_ctl)"
                  fi
                fi
                unset CFLAT_CACHE_BUILD_STAMP
                # (7) An edit to a header the import only INCLUDES (a.h, under h2.h / h3.h) must
                # miss the requests and demand companions keyed on the importing groups. Keyed on
                # the top-level headers only, a warm compile replayed the old bodies: (7a) a stale
                # value, (7b) a definition strong before the edit colliding with the one now
                # emitted inline ("symbol multiply defined").
                cc_hdr() { # <dir> <inline|""> <bump>
                  printf '%s\n' '#pragma once' 'namespace ccinc' '{' \
                    '    struct R { int v = 0; R() = default; R(int x) : v(x) {} };' \
                    "    $2 R& operator*=(R& a, int k) { a.v = a.v * k + $3; return a; }" '}' >"$cc_dir/$1/a.h"
                }
                if [ -n "$cc_fail" ]; then :
                else
                  for cc_s in m6 m7; do
                    mkdir -p "$cc_dir/$cc_s"
                    [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$cc_dir/$cc_s/"
                    printf '%s\n' '#pragma once' '#include "a.h"' \
                      'namespace ccinc2 { template <class T> struct P2 { T v; P2(T x) : v(x) {} T get() const { return v * 2; } }; }' \
                      >"$cc_dir/$cc_s/h2.h"
                    printf '%s\n' '#pragma once' '#include "a.h"' \
                      'namespace ccinc3 { template <class T> struct P3 { T v; P3(T x) : v(x) {} T get() const { return v * 3; } }; }' \
                      >"$cc_dir/$cc_s/h3.h"
                  done
                  cc_inc() { # <dir> <expected r.v> <log> [-v]
                    printf '%s\n' 'import cpp "h2.h";' 'import cpp "h3.h";' 'int main()' '{' \
                      '    ccinc2.P2<int> p2 = ccinc2.P2<int>(1);' '    ccinc3.P3<int> p3 = ccinc3.P3<int>(1);' \
                      '    ccinc.R r = ccinc.R(10);' '    r *= 4;' \
                      "    return p2.get() + p3.get() == 5 && r.v == $2 ? 0 : 1;" '}' >"$cc_dir/$1/inc.cb"
                    CFLAT_CACHE_DIR="$cc_dir/$1" $TIMEOUT "$CFLAT" "$cc_dir/$1/inc.cb" -B -o "$cc_dir/$1/inc.bin" \
                      ${4:-} >"$cc_dir/$3.log" 2>&1 && "$cc_dir/$1/inc.bin"
                  }
                  cc_rq() { ls "$cc_dir"/m6/cheaders/v*/*.rq 2>/dev/null | wc -l | tr -d ' '; }
                  cc_age() { perl -e 'my $t = time - 1200; utime $t, $t, @ARGV' "$cc_dir"/m6/cheaders/v*/*.rq "$cc_dir"/m6/cheaders/v*/*.json; }
                  cc_req() { grep -c "request cache $1" "$cc_dir/$2.log"; }
                  cc_hdr m6 inline 1
                  if ! cc_inc m6 41 z_seed; then cc_fail="(7a) cold compile over an included header failed"
                  else
                    sleep 1; cc_hdr m6 inline 2
                    if ! cc_inc m6 42 z_edit; then
                      cc_fail="(7a) a warm compile ignored an edit to an included header (stale value or compile failure)"
                    # Past the prune grace, further included-header edits rewrite the same request
                    # entries (the closure is keyed on content) or prune the dead ones: no growth.
                    elif cc_n=$(cc_rq); cc_age; sleep 1; cc_hdr m6 inline 3; ! cc_inc m6 43 z_edit2; then
                      cc_fail="(7a) second included-header edit gave a stale value or failed"
                    elif cc_age; sleep 1; cc_hdr m6 inline 4; ! cc_inc m6 44 z_edit3; then
                      cc_fail="(7a) third included-header edit gave a stale value or failed"
                    elif [ "$(cc_rq)" -gt "$cc_n" ]; then
                      cc_fail="(7a) request entries grew across included-header edits ($cc_n -> $(cc_rq) .rq)"
                    # A touch that leaves the content alone must hit exactly like an unchanged run.
                    elif ! cc_inc m6 44 z_same -v || { sleep 1; touch "$cc_dir/m6/a.h"; ! cc_inc m6 44 z_touch -v; }; then
                      cc_fail="(7a) warm or touch-only compile failed"
                    elif [ "$(cc_req HIT z_same)" -eq 0 ] || [ "$(cc_req HIT z_touch)" -ne "$(cc_req HIT z_same)" ] \
                         || [ "$(cc_req MISS z_touch)" -ne "$(cc_req MISS z_same)" ]; then
                      cc_fail="(7a) touching an included header missed the request cache (hit $(cc_req HIT z_touch) vs $(cc_req HIT z_same))"
                    else
                      # Keep both timestamp and size stable across a content edit. A stamp two
                      # minutes from now stays inside the recorded dependency-hash race window.
                      cc_hdr m6 inline 5
                      perl -e 'my $t = time + 120; utime $t, $t, @ARGV' "$cc_dir/m6/a.h"
                      cp -p "$cc_dir/m6/a.h" "$cc_dir/m6/a.ref"
                      if ! cc_inc m6 45 z_racy_seed; then
                        cc_fail="(7c) racy-stamp seed compile failed"
                      else
                        cc_hdr m6 inline 6
                        touch -m -r "$cc_dir/m6/a.ref" "$cc_dir/m6/a.h"
                        if [ "$(wc -c <"$cc_dir/m6/a.h")" -ne "$(wc -c <"$cc_dir/m6/a.ref")" ] \
                           || ! cc_inc m6 46 z_racy_edit; then
                          cc_fail="(7c) same-mtime same-size included-header edit replayed stale request data"
                        fi
                      fi
                      # The strong seed does not link (one TU per import line); it only stores.
                      cc_hdr m7 "" 1; cc_inc m7 41 z_strong
                      sleep 1; cc_hdr m7 inline 1
                      if [ -z "$cc_fail" ] && ! cc_inc m7 41 z_inline; then
                        cc_fail="(7b) strong -> inline edit of an included header failed warm: $(grep -o 'Linking globals[^!]*!' "$cc_dir/z_inline.log" | head -n 1)"
                      elif [ -z "$cc_fail" ] && ! grep -q "multiply defined" "$cc_dir/z_strong.log"; then
                        cc_fail="(7b) the strong seed linked, so it stored no strong body (leg is vacuous)"
                      fi
                    fi
                  fi
                fi
              fi
            fi
          fi
        fi
      fi
    fi
  fi
  if [ -z "$cc_fail" ]; then
    mkdir -p "$cc_dir/free/cache"
    [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$cc_dir/free/cache/"
    printf '%s\n' '#pragma once' 'namespace ccfree { inline int value() { return 1; } }' \
      >"$cc_dir/free/free.h"
    printf '%s\n' 'import cpp "free.h";' 'int main() { return ccfree.value(); }' \
      >"$cc_dir/free/free.cb"
    cc_free() {
      CFLAT_CACHE_DIR="$cc_dir/free/cache" $TIMEOUT "$CFLAT" "$cc_dir/free/free.cb" -B -v \
        -o "$cc_dir/free/free.bin" >"$cc_dir/free_$1.log" 2>&1 || return 1
      "$cc_dir/free/free.bin"
      local cc_rc="$?"
      [ "$cc_rc" -eq "$2" ]
    }
    if ! cc_free seed 1 || ! cc_free warm 1; then
      cc_fail="(8) free-function demand companion seed or warm compile failed"
    elif ! grep -q 'full header parse count: 0' "$cc_dir/free_warm.log"; then
      cc_fail="(8) the unchanged free-function compile reparsed (leg is vacuous)"
    elif ! python3 -c 'import os,sys; p=sys.argv[1]; s=os.stat(p); b=open(p,"rb").read(); b=b.replace(b"return 1;",b"return 2;"); assert len(b)==s.st_size; open(p,"wb").write(b); os.utime(p,ns=(s.st_atime_ns,s.st_mtime_ns))' \
        "$cc_dir/free/free.h"; then
      cc_fail="(8) could not preserve the edited header stamp"
    elif ! cc_free edited 2; then
      cc_fail="(8) a same-size, same-mtime primary-header edit replayed a stale free-function body"
    fi
  fi
  # (9) A body that failed for program a's [cpp] Key must not be replayed as poisoned into
  # program b (a different Key) through an unrelated request entry both programs share.
  if [ -z "$cc_fail" ]; then
    mkdir -p "$cc_dir/pz/cache"
    [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$cc_dir/pz/cache/"
    printf '%s\n' '#pragma once' 'namespace pz {' 'struct HasV { int v_ = 4; };' \
      'struct NoV { int w_ = 4; };' \
      'template<class T> struct Obs { int n = 0; int observe(const T& k) { return k.v_ + 1; } };' \
      'struct Foo { int x = 3; int get() { return x; } };' '}' >"$cc_dir/pz/pz.h"
    printf '%s\n' 'import cpp "pz.h";' '[cpp] struct Key : pz.NoV { };' 'extern int main()' '{' \
      '    pz.Obs<Key> o = default;' '    Key k = default;' \
      '    expect_error("cannot be instantiated") {' '        int r = o.observe(k);' '    }' \
      '    pz.Foo f = default;' '    return f.get();' '}' >"$cc_dir/pz/a.cb"
    printf '%s\n' 'import cpp "pz.h";' '[cpp] struct Key : pz.HasV { };' 'extern int main()' '{' \
      '    pz.Obs<Key> o = default;' '    Key k = default;' '    pz.Foo f = default;' \
      '    int r = o.observe(k);' '    return f.get() + r;' '}' >"$cc_dir/pz/b.cb"
    cc_pz() {
      CFLAT_CACHE_DIR="$cc_dir/pz/cache" $TIMEOUT "$CFLAT" "$cc_dir/pz/$1.cb" -B \
        -o "$cc_dir/pz/$1.bin" >"$cc_dir/pz_$1.log" 2>&1 || return 1
      "$cc_dir/pz/$1.bin"
      local cc_rc="$?"
      [ "$cc_rc" -eq "$2" ]
    }
    if ! cc_pz a 3; then cc_fail="(9) program a (failing body under expect_error) failed"
    elif ! cc_pz b 8; then
      cc_fail="(9) program b replayed program a's poisoned body verdict from a shared entry"
    fi
  fi
  # (10) Two programs with different function demand sets share one cache. Their values must
  # match clang++ on cold and warm compiles.
  if [ -z "$cc_fail" ]; then
    mkdir -p "$cc_dir/dup/cache"
    [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$cc_dir/dup/cache/"
    printf '%s\n' '#pragma once' 'namespace cctwoprog {' \
      'int f() { return 40; }' 'int g() { return 2; }' '}' >"$cc_dir/dup/shared.h"
    printf '%s\n' 'import cpp "shared.h";' 'extern int main() {' \
      '    printf("%d\n", cctwoprog.f() + 1);' '    return 0;' '}' >"$cc_dir/dup/a.cb"
    printf '%s\n' 'import cpp "shared.h";' 'extern int main() {' \
      '    printf("%d\n", cctwoprog.f() + cctwoprog.g());' '    return 0;' '}' >"$cc_dir/dup/b.cb"
    printf '%s\n' '#include <cstdio>' 'namespace cctwoprog {' \
      'int f() { return 40; }' 'int g() { return 2; }' '}' \
      'int a_value() { return cctwoprog::f() + 1; }' \
      'int b_value() { return cctwoprog::f() + cctwoprog::g(); }' \
      'int main() { std::printf("%d\n%d\n", a_value(), b_value()); }' >"$cc_dir/dup/twin.cpp"
    cc_dup_run() {
      CFLAT_CACHE_DIR="$cc_dir/dup/cache" $TIMEOUT "$CFLAT" "$cc_dir/dup/$1.cb" -i "$cc_dir/dup" -B -v \
        -o "$cc_dir/dup/$1.bin" >"$cc_dir/dup/$1.compile.log" 2>&1 || return 1
      "$cc_dir/dup/$1.bin" >"$cc_dir/dup/$1.out" || return 1
    }
    if ! clang++ -std=c++20 "$cc_dir/dup/twin.cpp" -o "$cc_dir/dup/twin" \
        >"$cc_dir/dup/twin.compile.log" 2>&1 || ! "$cc_dir/dup/twin" >"$cc_dir/dup/twin.out"; then
      cc_fail="(10) clang++ twin did not compile or run"
    elif ! head -n 1 "$cc_dir/dup/twin.out" >"$cc_dir/dup/a.expected" \
        || ! tail -n 1 "$cc_dir/dup/twin.out" >"$cc_dir/dup/b.expected"; then
      cc_fail="(10) could not read clang++ twin values"
    elif ! cc_dup_run a || ! cc_dup_run b || ! cc_dup_run a || ! cc_dup_run b; then
      cc_fail="(10) shared-cache A/B/A/B compile or execution failed"
    elif ! grep -q "C++ demand companion cache hit" "$cc_dir/dup/a.compile.log" \
        || ! grep -q "C++ demand companion cache hit" "$cc_dir/dup/b.compile.log"; then
      cc_fail="(10) repeated A/B compiles did not hit their cached companions"
    elif ! cmp -s "$cc_dir/dup/a.out" "$cc_dir/dup/a.expected" \
        || ! cmp -s "$cc_dir/dup/b.out" "$cc_dir/dup/b.expected"; then
      cc_fail="(10) CFlat results did not match the clang++ twin values"
    fi
    if [ -z "$cc_fail" ]; then
      # A template-body rejection points into the included header, not the generated wrapper.
      # It must be re-evaluated on the next compile instead of replayed as a wrapper NEG hit.
      mkdir -p "$cc_dir/reject/cache"
      [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$cc_dir/reject/cache/"
      printf '%s\n' '#pragma once' 'namespace cctx {' \
        'template <class T> int bad(T value) { return value.no_such_member; }' '}' \
        >"$cc_dir/reject/bad.h"
      printf '%s\n' 'import cpp "bad.h";' 'int main() { return cctx.bad(1); }' \
        >"$cc_dir/reject/bad.cb"
      cc_reject_run() { # <log>
        CFLAT_CACHE_DIR="$cc_dir/reject/cache" $TIMEOUT "$CFLAT" "$cc_dir/reject/bad.cb" \
          -B -o "$cc_dir/reject/bad.bin" -v >"$cc_dir/reject/$1.log" 2>&1
        local reject_rc=$?
        [ "$reject_rc" -eq 1 ] \
          && grep -q "no instantiation of C++ function template 'cctx.bad'" "$cc_dir/reject/$1.log"
      }
      if ! cc_reject_run first || ! cc_reject_run second; then
        cc_fail="(11) C++ body-rejection cache regression probe did not reject twice"
      elif ! grep -q "request cache MISS for __cflat_tpl_.*(missing entry)" \
          "$cc_dir/reject/second.log"; then
        cc_fail="(11) header-originated clang rejection was replayed from wrapper NEG cache"
      elif grep -q "request cache HIT for __cflat_tpl_.*(disk)" "$cc_dir/reject/second.log"; then
        cc_fail="(11) header-originated clang rejection incorrectly hit wrapper NEG cache"
      fi
    fi
    if [ -z "$cc_fail" ]; then
      # The bridge fixture produces selector-prefixed constructor candidates whose rejected
      # bool&& wrappers must be cached as NEG entries and hit on the second compile.
      mkdir -p "$cc_dir/selector/cache"
      [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$cc_dir/selector/cache/"
      if ! CFLAT_CACHE_DIR="$cc_dir/selector/cache" $TIMEOUT "$CFLAT" \
          "$SRC/test_cpp_interop_bridge.cb" -i "$LIB" -B -o "$cc_dir/selector/cold.bin" -v \
          >"$cc_dir/selector/cold.log" 2>&1; then
        cc_fail="(12) selector-prefixed constructor cold compile failed"
      elif ! CFLAT_CACHE_DIR="$cc_dir/selector/cache" $TIMEOUT "$CFLAT" \
          "$SRC/test_cpp_interop_bridge.cb" -i "$LIB" -B -o "$cc_dir/selector/warm.bin" -v \
          >"$cc_dir/selector/warm.log" 2>&1; then
        cc_fail="(12) selector-prefixed constructor warm compile failed"
      else
        cc_selector_names=$(sed -n '/__cflat_sel_/p' "$cc_dir/selector/cold.log" \
          | grep -o '__cflat_ctor_[[:xdigit:]]*' | sort -u)
        cc_selector_hit=0
        for cc_selector_name in $cc_selector_names; do
          if grep -q "request cache STORE .*|RQ$cc_selector_name.*|NEG2" \
              "$cc_dir/selector/cold.log" \
              && grep -q "request cache HIT for $cc_selector_name.*(disk)" \
              "$cc_dir/selector/warm.log"; then
            cc_selector_hit=1
            break
          fi
        done
        if [ "$cc_selector_hit" -ne 1 ]; then
          cc_fail="(12) selector-prefixed constructor rejection did not hit warm NEG cache"
        fi
      fi
    fi
    if [ -z "$cc_fail" ]; then
      # (13) The prune sentinel (PruneCxxTypeRequestDiskCache): a prune that spares a dead entry in
      # the grace writes no sentinel; a store whose validity matches a clean sentinel skips the
      # prune, so a dead entry stays; an hour-old sentinel is rechecked and the dead entry goes.
      sk="$cc_dir/sentinel"
      mkdir -p "$sk/cache"
      [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$sk/cache/"
      sk_hdr() { # <V1 or V2: the body differs, so the validity does too>
        printf '%s\n' '#pragma once' 'namespace skn' '{' \
          "    template <class T> struct P { T v; P(T x) : v(x) {} T get() const { return v + $1; } };" \
          '}' >"$sk/sn.h"
      }
      sk_compile() { # <program>
        CFLAT_CACHE_DIR="$sk/cache" $TIMEOUT "$CFLAT" "$sk/$1.cb" -B -o "$sk/$1.bin" >"$sk/$1.log" 2>&1
      }
      sk_dead() { # <validity kept>: markers of any other validity
        local n=0 f
        for f in "$sk"/cache/cheaders/v*/*.rq; do
          [ -e "$f" ] || continue
          [ "$(sed -n 2p "$f")" = "$1" ] || n=$((n + 1))
        done
        echo "$n"
      }
      sk_age() { perl -e 'my $t = time - 1200; utime $t, $t, @ARGV' "$sk"/cache/cheaders/v*/*.rq "$sk"/cache/cheaders/v*/*.json; }
      sk_sentinels() { ls "$sk"/cache/cheaders/v*/*.prn 2>/dev/null | wc -l | tr -d ' '; }
      sk_prog() { # <name> <C++ type>: one program per instantiation, all importing sn.h
        printf '%s\n' 'import cpp "sn.h";' 'int main()' '{' \
          "    skn.P<$2> p = skn.P<$2>(1);" '    return 0;' '}' >"$sk/$1.cb"
      }
      sk_hdr 1
      sk_prog a int; sk_prog s short; sk_prog b long; sk_prog c char
      if ! sk_compile a || ! sk_compile s; then
        cc_fail="(13) seed compiles on V1 failed"
      else
        cp -Rp "$sk/cache/cheaders" "$sk/snap"
        sk_hdr 2
        # Phase 1: the V1 entries are young (inside the grace), so a's prune spares them and must
        # write no sentinel.
        if ! sk_compile a; then
          cc_fail="(13) compile of a on the edited header failed"
        elif [ "$(sk_sentinels)" != 0 ]; then
          cc_fail="(13) a prune that spared dead entries wrote a sentinel"
        else
          # Phase 2: aged, the V1 entries go and the prune is clean, so s writes the V2 sentinel.
          sk_age
          if ! sk_compile s; then
            cc_fail="(13) compile of s on the edited header failed"
          elif [ "$(sk_sentinels)" = 0 ]; then
            cc_fail="(13) a clean prune wrote no sentinel"
          elif [ "$(sk_dead "$(sed -n 1p "$sk"/cache/cheaders/v*/*.prn | head -n 1)")" != 0 ]; then
            cc_fail="(13) a clean prune left dead entries"
          else
            # Phase 3: put the aged V1 entries back. A store under the clean V2 sentinel skips the
            # prune: the dead entries stay and no sentinel is rewritten.
            cp -Rpn "$sk/snap/." "$sk/cache/cheaders/"
            sk_age
            sk_v2=$(sed -n 1p "$sk"/cache/cheaders/v*/*.prn | head -n 1)
            sk_before=$(sk_dead "$sk_v2")
            touch "$sk/ref"; sleep 1
            if [ "$sk_before" -eq 0 ]; then
              cc_fail="(13) leg is vacuous: no dead entries were restored"
            elif ! sk_compile b; then
              cc_fail="(13) compile of b on V2 failed"
            elif [ "$(sk_dead "$sk_v2")" != "$sk_before" ]; then
              cc_fail="(13) a store under a clean sentinel pruned (dead $sk_before -> $(sk_dead "$sk_v2"))"
            elif [ -n "$(find "$sk"/cache/cheaders -name '*.prn' -newer "$sk/ref")" ]; then
              cc_fail="(13) a skipped store rewrote the sentinel"
            else
              # Phase 4: an hour-old sentinel is rechecked, so the same store removes the dead entries.
              perl -e 'my $t = time - 7200; utime $t, $t, @ARGV' "$sk"/cache/cheaders/v*/*.prn
              if ! sk_compile c; then
                cc_fail="(13) compile of c on V2 failed"
              elif [ "$(sk_dead "$sk_v2")" != 0 ]; then
                cc_fail="(13) an hour-old sentinel was not rechecked (dead entries left: $(sk_dead "$sk_v2"))"
              fi
            fi
          fi
        fi
      fi
    fi
    if [ -z "$cc_fail" ]; then
      # (14) A standalone (CFLAT_CPP_INCREMENTAL=0) compile must not leave entries the incremental
      # path reuses: same cache, same stamp, standalone first and then default.
      nm="$cc_dir/noinc"
      mkdir -p "$nm/cache"
      [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$nm/cache/"
      printf '%s\n' 'namespace rvv { template <int N> struct IntBox { int get() const { return N; } }; }' >"$nm/r.h"
      printf '%s\n' 'import cpp "r.h";' 'extern int main() { rvv.IntBox<2> b = default; return b.get(); }' >"$nm/r.cb"
      CFLAT_CPP_INCREMENTAL=0 CFLAT_CACHE_DIR="$nm/cache" $TIMEOUT "$CFLAT" "$nm/r.cb" -B -o "$nm/a.bin" >"$nm/a.log" 2>&1 \
        || cc_fail="standalone compile failed (leg 14)"
      if [ -z "$cc_fail" ]; then
        CFLAT_CACHE_DIR="$nm/cache" $TIMEOUT "$CFLAT" "$nm/r.cb" -B -o "$nm/b.bin" >"$nm/b.log" 2>&1 \
          || cc_fail="default compile after a standalone one failed on a shared cache (leg 14)"
      fi
      if [ -z "$cc_fail" ]; then
        "$nm/b.bin"; [ $? -eq 2 ] || cc_fail="default compile after a standalone one ran wrong (leg 14)"
      fi
    fi
    if [ -z "$cc_fail" ]; then
      # (15) A C++ refusal served warm keeps the cold diagnostics: on one fresh cache, an -o
      # compile, then a forced -o and a --check recompile print the same expect_error lines.
      wm="$cc_dir/warmerr"
      for wm_f in sink emplace; do
        mkdir -p "$wm/$wm_f/cache"
        [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$wm/$wm_f/cache/"
        for wm_m in cold warm check; do
          if [ "$wm_m" = check ]; then wm_mode=(--check); else wm_mode=(-B -o "$wm/$wm_f/a.bin"); fi
          CFLAT_CACHE_DIR="$wm/$wm_f/cache" $TIMEOUT "$CFLAT" "$SRC/errors/err_cpp_struct_lvalue_$wm_f.cb" \
            -i "$LIB" "${wm_mode[@]}" >"$wm/$wm_f/$wm_m.log" 2>&1 \
            || cc_fail="(15) $wm_m compile of err_cpp_struct_lvalue_$wm_f.cb failed"
          grep '^err_cpp_struct_lvalue_' "$wm/$wm_f/$wm_m.log" >"$wm/$wm_f/$wm_m.msg"
          [ -n "$cc_fail" ] && break 2
        done
        if ! cmp -s "$wm/$wm_f/cold.msg" "$wm/$wm_f/warm.msg" \
            || ! cmp -s "$wm/$wm_f/cold.msg" "$wm/$wm_f/check.msg"; then
          cc_fail="(15) err_cpp_struct_lvalue_$wm_f.cb diagnostics differ between cold and warm"
          break
        fi
      done
    fi
    if [ -z "$cc_fail" ]; then
      # (15b) One program's stored refusal lends no key to another's: on one cache, put(int) of
      # SharedHelperBox is refused, then a second program's put(long) (same clang text) and put3,
      # whose own first error is the int overload's deleted copy, as a cold compile reports.
      xp="$cc_dir/warmerr/xprog"
      mkdir -p "$xp/cache"
      [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$xp/cache/"
      cat >"$xp/first.cb" <<'XPEOF'
import cpp "cpp_interop_sink_cause.h";
extern int main()
{
    expect_error("(clang: call to deleted constructor of 'OverloadSink')") {
        SharedHelperBox<OverloadSink> box = default;
        OverloadSink local = default;
        box.put(local, 0);
    }
    return 0;
}
XPEOF
      cat >"$xp/second.cb" <<'XPEOF'
import cpp "cpp_interop_sink_cause.h";
extern int main()
{
    expect_error("(clang: call to deleted constructor of 'OverloadSink')") {
        SharedHelperBox<OverloadSink> box = default;
        OverloadSink local = default;
        box.put(local, 0L);
    }
    expect_error("into parameter 't' of 'put3': its copy constructor is deleted") {
        SharedHelperLive live = default;
        OverloadSink local = default;
        live.put3(local);
    }
    return 0;
}
XPEOF
      if ! CFLAT_CACHE_DIR="$xp/cache" $TIMEOUT "$CFLAT" "$xp/first.cb" -i "$LIB" -o "$xp/first.bin" \
          >"$xp/first.log" 2>&1; then
        cc_fail="(15b) first program of the cross-program pair failed"
      elif ! CFLAT_CACHE_DIR="$xp/cache" $TIMEOUT "$CFLAT" "$xp/second.cb" -i "$LIB" -o "$xp/second.bin" \
          >"$xp/second.log" 2>&1; then
        cc_fail="(15b) second program after the first one's cache failed (-o)"
      elif ! CFLAT_CACHE_DIR="$xp/cache" $TIMEOUT "$CFLAT" "$xp/second.cb" -i "$LIB" --check \
          >"$xp/check.log" 2>&1; then
        cc_fail="(15b) second program after the first one's cache failed (--check)"
      fi
    fi
    if [ -z "$cc_fail" ]; then
      # (15c) A second call that clang reports as "no matching function" only because an earlier
      # call failed the same instantiation: the warm and --check compiles print the cold lines.
      wp="$cc_dir/warmerr/prior"
      mkdir -p "$wp/cache"
      [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$wp/cache/"
      cat >"$wp/cpp_interop_warm_prior.h" <<'WPEOF'
#pragma once
class WarmPriorValue
{
public:
    int v = 0;
};
class WarmPriorSecond
{
public:
    int v = 0;
};
namespace warmprior
{
template <typename T> void fail(const T& t) { t.nosuch(); }
template <typename T> void other(const T& t) { t.alsonot(); }
}
template <typename T> class WarmPriorBox
{
public:
    void put(const T& t) { warmprior::fail(t); }
};
class WarmPriorLive
{
public:
    template <typename T> void put2(const T& t) { warmprior::fail(t); warmprior::other(t); }
};
WPEOF
      cat >"$wp/warm_prior.cb" <<'WPEOF'
import cpp "cpp_interop_warm_prior.h";
extern int main()
{
    expect_error("nosuch") {
        WarmPriorValue x = default;
        warmprior.fail(x);
    }
    expect_error("no instantiation of C++ function template 'warmprior.fail'") {
        WarmPriorValue x = default;
        warmprior.fail(x);
    }
    expect_error("nosuch") {
        WarmPriorBox<WarmPriorSecond> b = default;
        WarmPriorSecond x = default;
        b.put(x);
    }
    expect_error("no matching function for call to") {
        WarmPriorLive b = default;
        WarmPriorValue x = default;
        b.put2(x);
    }
    return 0;
}
WPEOF
      for wp_m in cold warm check; do
        if [ "$wp_m" = check ]; then wp_mode=(--check); else wp_mode=(-B -o "$wp/a.bin"); fi
        CFLAT_CACHE_DIR="$wp/cache" $TIMEOUT "$CFLAT" "$wp/warm_prior.cb" -i "$wp" "${wp_mode[@]}" \
          >"$wp/$wp_m.log" 2>&1 || { cc_fail="(15c) $wp_m compile of warm_prior.cb failed"; break; }
        grep '^warm_prior\.cb' "$wp/$wp_m.log" >"$wp/$wp_m.msg"
      done
      if [ -z "$cc_fail" ] && { ! cmp -s "$wp/cold.msg" "$wp/warm.msg" \
          || ! cmp -s "$wp/cold.msg" "$wp/check.msg"; }; then
        cc_fail="(15c) warm_prior.cb diagnostics differ between cold and warm"
      fi
      # (15d) A body whose refusal another body's failure changes ("no matching function") is
      # not served across checking orders: each program's warm and --check lines equal its cold
      # lines, with the other program checked first and with it checked second.
      od="$cc_dir/warmerr/orders"
      mkdir -p "$od"
      cat >"$od/order_prior.h" <<'ODEOF'
#pragma once
class OrderValue
{
public:
    int v = 0;
};
namespace orderprior
{
template <typename T> void fail(const T& t) { t.nosuch(); }
template <typename T> void other(const T& t) { t.alsonot(); }
}
template <typename T> class OrderBox
{
public:
    void put(const T& t) { orderprior::fail(t); }
    void put2(const T& t) { orderprior::fail(t); orderprior::other(t); }
};
ODEOF
      cat >"$od/order_both.cb" <<'ODEOF'
import cpp "order_prior.h";
extern int main()
{
    expect_error("nosuch") {
        OrderBox<OrderValue> b = default;
        OrderValue x = default;
        b.put(x);
    }
    expect_error("no matching function for call to") {
        OrderBox<OrderValue> b = default;
        OrderValue x = default;
        b.put2(x);
    }
    return 0;
}
ODEOF
      cat >"$od/order_put2.cb" <<'ODEOF'
import cpp "order_prior.h";
extern int main()
{
    expect_error("nosuch") {
        OrderBox<OrderValue> b = default;
        OrderValue x = default;
        b.put2(x);
    }
    return 0;
}
ODEOF
      # od_step <cache dir> <program> <tag> [--check]: one compile on a cache that starts empty
      # (runtime copied in as above); its diagnostic lines go to <tag>.msg.
      od_step() {
        mkdir -p "$1"
        [ -d "$cc_dir/cache/runtime" ] && [ ! -d "$1/runtime" ] && cp -R "$cc_dir/cache/runtime" "$1/"
        if [ "${4:-}" = "--check" ]; then od_mode=(--check); else od_mode=(-B -o "$od/$3.bin"); fi
        CFLAT_CACHE_DIR="$1" $TIMEOUT "$CFLAT" "$od/$2.cb" -i "$od" "${od_mode[@]}" \
          >"$od/$3.log" 2>&1 || return 1
        grep '^order_' "$od/$3.log" >"$od/$3.msg" || true
      }
      for od_ref in put2 both; do
        od_step "$od/cache_ref_$od_ref" "order_$od_ref" "ref_$od_ref" \
          || { cc_fail="(15d) cold order_$od_ref compile failed"; break; }
      done
      for od_ord in a b; do
        [ -z "$cc_fail" ] || break
        if [ "$od_ord" = a ]; then od_first=put2; od_second=both; else od_first=both; od_second=put2; fi
        od_c="$od/cache_$od_ord"
        od_step "$od_c" "order_$od_first" "${od_ord}_first" \
          || { cc_fail="(15d) order $od_ord: order_$od_first compile failed"; break; }
        od_step "$od_c" "order_$od_second" "${od_ord}_second" \
          || { cc_fail="(15d) order $od_ord: order_$od_second compile failed"; break; }
        od_step "$od_c" "order_$od_second" "${od_ord}_check" --check \
          || { cc_fail="(15d) order $od_ord: order_$od_second --check failed"; break; }
        for od_pair in "${od_ord}_first:ref_$od_first" "${od_ord}_second:ref_$od_second" \
            "${od_ord}_check:ref_$od_second"; do
          if ! cmp -s "$od/${od_pair%%:*}.msg" "$od/${od_pair#*:}.msg"; then
            cc_fail="(15d) order $od_ord: ${od_pair%%:*} diagnostics differ from cold"
            break
          fi
        done
      done
      # (15e) An earlier failure drops an overload (fail(long)), so put2 is valid after put but
      # refused alone (ambiguous call, overloaded address). Neither verdict is served to the other
      # program, in both checking orders; clang one TU: only put's "nosuch" when both are used.
      # req: the drop flips probe's requires-clause, so probe is refused only after put.
      for oe_shape in ambig address req; do
        [ -z "$cc_fail" ] || break
        od="$cc_dir/warmerr/drop_$oe_shape"
        mkdir -p "$od"
        if [ "$oe_shape" = ambig ]; then
          oe_body='fail(0);'
          oe_alone='ambiguous'
        elif [ "$oe_shape" = req ]; then
          oe_body='fail(0);'
          oe_alone_call='b.probe(x);'
          oe_valid_call='expect_error("nosuch2") { b.probe(x); }'
        else
          oe_body='auto p = &OrderDrop::fail;'
          oe_alone="incompatible initializer of type '<overloaded function type>'"
        fi
        if [ "$oe_shape" != req ]; then
          oe_alone_call="expect_error(\"$oe_alone\") { b.put2(x); }"
          oe_valid_call='b.put2(x);'
        fi
        cat >"$od/order_drop.h" <<OEEOF
#pragma once
struct OrderDropValue {};
template <class T> struct OrderDrop
{
    void fail(long) { T t; t.nosuch(); }
    void fail(double) {}
    void put(const T&) { fail(0L); }
    void put2(const T&) { $oe_body }
    void probe(const T&) { if constexpr (requires (OrderDrop& b) { b.fail(0); }) { T t; t.nosuch2(); } }
};
OEEOF
        cat >"$od/order_alone.cb" <<OEEOF
import cpp "order_drop.h";
extern int main()
{
    OrderDrop<OrderDropValue> b = default;
    OrderDropValue x = default;
    $oe_alone_call
    return 0;
}
OEEOF
        cat >"$od/order_valid.cb" <<OEEOF
import cpp "order_drop.h";
extern int main()
{
    OrderDrop<OrderDropValue> b = default;
    OrderDropValue x = default;
    expect_error("nosuch") { b.put(x); }
    $oe_valid_call
    return 0;
}
OEEOF
        for od_ref in alone valid; do
          od_step "$od/cache_ref_$od_ref" "order_$od_ref" "ref_$od_ref" \
            || { cc_fail="(15e) $oe_shape: cold order_$od_ref compile failed"; break; }
        done
        for od_ord in a b; do
          [ -z "$cc_fail" ] || break
          if [ "$od_ord" = a ]; then od_first=alone; od_second=valid; else od_first=valid; od_second=alone; fi
          od_c="$od/cache_$od_ord"
          od_step "$od_c" "order_$od_first" "${od_ord}_first" \
            || { cc_fail="(15e) $oe_shape order $od_ord: order_$od_first compile failed"; break; }
          od_step "$od_c" "order_$od_second" "${od_ord}_second" \
            || { cc_fail="(15e) $oe_shape order $od_ord: order_$od_second compile failed"; break; }
          od_step "$od_c" "order_$od_second" "${od_ord}_check" --check \
            || { cc_fail="(15e) $oe_shape order $od_ord: order_$od_second --check failed"; break; }
          for od_pair in "${od_ord}_first:ref_$od_first" "${od_ord}_second:ref_$od_second" \
              "${od_ord}_check:ref_$od_second"; do
            if ! cmp -s "$od/${od_pair%%:*}.msg" "$od/${od_pair#*:}.msg"; then
              cc_fail="(15e) $oe_shape order $od_ord: ${od_pair%%:*} diagnostics differ from cold"
              break
            fi
          done
        done
      done
      # (15f) A cross-group refusal must replay the cold verdict; editing its failing header
      # invalidates only that contributor. Compare diagnostics, never a particular refusal text.
      if [ -z "$cc_fail" ]; then
        xg="$cc_dir/warmerr/cross_group_negative"
        mkdir -p "$xg/cache"
        [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$xg/cache/"
        xg_step() {
          local tag="$1" cache="$2" source="$3" mode="$4" expected_rc="$5" expected_value="$6"
          local rc=0 out="" log="$xg/$tag.log" bin="$xg/$tag.bin"
          if [ "$mode" = check ]; then
            CFLAT_CACHE_DIR="$cache" $TIMEOUT "$CFLAT" "$source" \
              -i "$(dirname "$source")" -i "$LIB" --check >"$log" 2>&1 || rc=$?
          else
            CFLAT_CACHE_DIR="$cache" $TIMEOUT "$CFLAT" "$source" \
              -i "$(dirname "$source")" -i "$LIB" -B -o "$bin" >"$log" 2>&1 || rc=$?
            if [ "$rc" -eq 0 ]; then out="$("$bin" 2>&1 | tr -d '\r\n')"; fi
          fi
          if [ "$rc" -ne "$expected_rc" ]; then
            cc_fail="(15f) $tag rc=$rc, expected $expected_rc"
            return 1
          fi
          if [ "$mode" != check ] && [ "$rc" -eq 0 ] && [ "$out" != "$expected_value" ]; then
            cc_fail="(15f) $tag value '$out', expected '$expected_value'"
            return 1
          fi
          grep -F "$(basename "$source")(" "$log" >"$xg/$tag.msg" || true
        }
        xg_same() {
          if ! cmp -s "$xg/$1.msg" "$xg/$2.msg"; then
            cc_fail="(15f) $1 and $2 diagnostics differ"
            return 1
          fi
        }
        write_xg_header() {
          cat >"$xg/cross_group_type.h" <<XGEOF
#pragma once
namespace $1 {
struct PickNC { PickNC() = default; PickNC(const PickNC&) = delete; };
namespace detail {
template<class T> void helper(const T& value, int) { T copy(value); (void)copy; }
}
struct MemberTie {
    void q(const PickNC& value, int) { detail::helper(value, 0); }
    template<class U> int q(U, long) { return 3; }
};
template<class T> struct MemberTieT {
    int q(const T& value, int) { T copy(value); (void)copy; return 1; }
    template<class U> int q(U, long) { return 3; }
    static int sq(const T& value, int) { T copy(value); (void)copy; return 51; }
    template<class U> static int sq(U, long) { return 52; }
};
}
XGEOF
        }
        write_xg_source() {
          cat >"$xg/cross_group_negative.cb" <<XGEOF
import cpp "cpp_interop_cxxpick.hpp";
import cpp "cross_group_type.h";
enum XgrpNegColor : int { XgrpNegRed = 3 };
extern int main() {
    $1.MemberTieT<$1.PickNC> t = default;
    printf("%d\\n", cpppick.tl(XgrpNegColor.XgrpNegRed));
    return 0;
}
XGEOF
        }
        write_xg_header cpppick
        write_xg_source cpppick
        xg_step first_cold "$xg/cache" "$xg/cross_group_negative.cb" cold 1 "" || true
        if [ -z "$cc_fail" ]; then
          xg_step first_warm "$xg/cache" "$xg/cross_group_negative.cb" warm 1 "" || true
          xg_step first_check "$xg/cache" "$xg/cross_group_negative.cb" check 1 "" || true
        fi
        if [ -z "$cc_fail" ]; then
          xg_same first_cold first_warm || true
          xg_same first_cold first_check || true
        fi
        if [ -z "$cc_fail" ]; then
          write_xg_header cpppickq
          write_xg_source cpppickq
          mkdir -p "$xg/fresh_cache"
          [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$xg/fresh_cache/"
          xg_step edit_cold "$xg/fresh_cache" "$xg/cross_group_negative.cb" cold 0 1 || true
          if [ -z "$cc_fail" ]; then
            xg_step edit_fresh_check "$xg/fresh_cache" "$xg/cross_group_negative.cb" check 0 "" || true
            xg_step edit_warm "$xg/cache" "$xg/cross_group_negative.cb" warm 0 1 || true
            xg_step edit_check "$xg/cache" "$xg/cross_group_negative.cb" check 0 "" || true
          fi
          if [ -z "$cc_fail" ]; then
            xg_same edit_cold edit_fresh_check || true
            xg_same edit_cold edit_warm || true
            xg_same edit_cold edit_check || true
          fi
        fi

        # X4/Xr/Y vary unrelated groups or order; Xns/XnsU add a same-namespace sibling.
        # Their warm verdicts after X must match cold compiles, including --check diagnostics.
        if [ -z "$cc_fail" ]; then
          xm="$xg/multi"
          mkdir -p "$xm/cache"
          [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$xm/cache/"
          write_xg_header cpppick
          cp "$xg/cross_group_type.h" "$xm/b.hpp"
          for u in u1 u2 u3; do
            printf '#pragma once\nnamespace %s { inline int one() { return 1; } }\n' "$u" >"$xm/$u.hpp"
          done
          printf '#pragma once\nnamespace cpppick { struct Zz { int v; }; }\n' >"$xm/u5ns.hpp"
          write_multi_source() {
            local name="$1" use="$2"; shift 2
            {
              for header in "$@"; do echo "import cpp \"$header\";"; done
              echo 'enum XgrpNegColor : int { XgrpNegRed = 3 };'
              printf 'extern int main() { cpppick.MemberTieT<cpppick.PickNC> t = default; %s printf("%%d\\n", cpppick.tl(XgrpNegColor.XgrpNegRed)); return 0; }\n' "$use"
            } >"$xm/$name.cb"
          }
          write_multi_source X "" cpp_interop_cxxpick.hpp b.hpp u1.hpp
          xg_step multi_X_cold "$xm/cache" "$xm/X.cb" cold 1 "" || true
          if [ -z "$cc_fail" ]; then
            xg_step multi_X_warm "$xm/cache" "$xm/X.cb" warm 1 "" || true
            xg_step multi_X_check "$xm/cache" "$xm/X.cb" check 1 "" || true
            xg_same multi_X_cold multi_X_warm || true
            xg_same multi_X_cold multi_X_check || true
          fi
          for variant in X4 Xr Y Xns XnsU; do
            [ -z "$cc_fail" ] || break
            if [ "$variant" = X4 ]; then
              write_multi_source X4 "" cpp_interop_cxxpick.hpp b.hpp u1.hpp u3.hpp
            elif [ "$variant" = Xr ]; then
              write_multi_source Xr "" u1.hpp cpp_interop_cxxpick.hpp b.hpp
            elif [ "$variant" = Y ]; then
              write_multi_source Y "" cpp_interop_cxxpick.hpp b.hpp u2.hpp
            elif [ "$variant" = Xns ]; then
              write_multi_source Xns "" cpp_interop_cxxpick.hpp b.hpp u1.hpp u5ns.hpp
            else
              write_multi_source XnsU 'cpppick.Zz z = default;' cpp_interop_cxxpick.hpp b.hpp u1.hpp u5ns.hpp
            fi
            mkdir -p "$xm/fresh_$variant"
            [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$xm/fresh_$variant/"
            xg_step "multi_${variant}_cold" "$xm/fresh_$variant" "$xm/$variant.cb" cold 1 "" || break
            xg_step "multi_${variant}_warm" "$xm/cache" "$xm/$variant.cb" warm 1 "" || break
            xg_step "multi_${variant}_check" "$xm/cache" "$xm/$variant.cb" check 1 "" || break
            xg_step "multi_${variant}_fresh_check" "$xm/fresh_$variant" "$xm/$variant.cb" check 1 "" || break
            xg_same "multi_${variant}_cold" "multi_${variant}_warm" || break
            xg_same "multi_${variant}_cold" "multi_${variant}_check" || break
            xg_same "multi_${variant}_cold" "multi_${variant}_fresh_check" || break
          done
        fi

        # The type-request NEG entry has the same dependency: editing B must expose A2's Wrap.
        if [ -z "$cc_fail" ]; then
          tp="$xg/typepath"
          mkdir -p "$tp/cache"
          [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$tp/cache/"
          cat >"$tp/a2.hpp" <<'TPEOF'
#pragma once
namespace cpppick { template<class T> struct Wrap { T v; int get() { return 5; } }; }
TPEOF
          write_xg_header cpppick
          cp "$xg/cross_group_type.h" "$tp/b.hpp"
          write_type_source() {
            cat >"$tp/t.cb" <<TPEOF
import cpp "a2.hpp";
import cpp "b.hpp";
extern int main() {
    $1.MemberTieT<$1.PickNC> t = default;
    cpppick.Wrap<int> w = default;
    printf("%d\\n", w.get());
    return 0;
}
TPEOF
          }
          write_type_source cpppick
          xg_step type_first_cold "$tp/cache" "$tp/t.cb" cold 1 "" || true
          if [ -z "$cc_fail" ]; then
            xg_step type_first_warm "$tp/cache" "$tp/t.cb" warm 1 "" || true
            xg_step type_first_check "$tp/cache" "$tp/t.cb" check 1 "" || true
            xg_same type_first_cold type_first_warm || true
            xg_same type_first_cold type_first_check || true
          fi
          if [ -z "$cc_fail" ]; then
            sed 's/namespace cpppick {/namespace cpppickq {/' \
              "$xg/cross_group_type.h" >"$tp/b.hpp"
            write_type_source cpppickq
            mkdir -p "$tp/fresh_cache"
            [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$tp/fresh_cache/"
            xg_step type_edit_cold "$tp/fresh_cache" "$tp/t.cb" cold 0 5 || true
            if [ -z "$cc_fail" ]; then
              xg_step type_edit_fresh_check "$tp/fresh_cache" "$tp/t.cb" check 0 "" || true
              xg_step type_edit_warm "$tp/cache" "$tp/t.cb" warm 0 5 || true
              xg_step type_edit_check "$tp/cache" "$tp/t.cb" check 0 "" || true
              xg_same type_edit_cold type_edit_fresh_check || true
              xg_same type_edit_cold type_edit_warm || true
              xg_same type_edit_cold type_edit_check || true
            fi
          fi
        fi
        # A successful request between the seeded refusals (MemberTieT<int>) must not split the
        # seeded refusal's key: warm -o and --check after X match a fresh-cache compile.
        if [ -z "$cc_fail" ]; then
          xi="$xg/intervening"
          mkdir -p "$xi/cache" "$xi/fresh_cache"
          for xi_c in cache fresh_cache; do
            [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$xi/$xi_c/"
          done
          write_xg_header cpppick
          cp "$xg/cross_group_type.h" "$xi/cross_group_type.h"
          for xi_p in seed pair; do
            xi_extra=""
            [ "$xi_p" = pair ] && xi_extra="cpppick.MemberTieT<int> z = default;"
            cat >"$xi/xi_$xi_p.cb" <<XIEOF
import cpp "cpp_interop_cxxpick.hpp";
import cpp "cross_group_type.h";
enum XgrpNegColor : int { XgrpNegRed = 3 };
extern int main() {
    cpppick.MemberTieT<cpppick.PickNC> t = default;
    $xi_extra
    printf("%d\\n", cpppick.tl(XgrpNegColor.XgrpNegRed));
    return 0;
}
XIEOF
          done
          xg_step int_fresh "$xi/fresh_cache" "$xi/xi_pair.cb" cold 1 "" || true
          if [ -z "$cc_fail" ]; then
            xg_step int_seed "$xi/cache" "$xi/xi_seed.cb" cold 1 "" || true
            xg_step int_warm "$xi/cache" "$xi/xi_pair.cb" warm 1 "" || true
            xg_step int_check "$xi/cache" "$xi/xi_pair.cb" check 1 "" || true
            xg_same int_fresh int_warm || true
            xg_same int_fresh int_check || true
          fi
        fi
        # A refused owner probe served warm (seed: probe then Wrap) must leave Wrap's TU as cold
        # had it when the pair asks Wrap<int> first: warm -o and --check match a fresh cache.
        if [ -z "$cc_fail" ]; then
          xr="$xg/served_probe"
          mkdir -p "$xr/cache" "$xr/fresh_cache"
          for xr_c in cache fresh_cache; do
            [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$xr/$xr_c/"
          done
          cat >"$xr/a2.hpp" <<'XREOF'
#pragma once
namespace cpppick { template<class T> struct Wrap { T v; int get() { return 5; } }; }
XREOF
          write_xg_header cpppick
          cp "$xg/cross_group_type.h" "$xr/b.hpp"
          xr_bad='cpppick.MemberTieT<cpppick.PickNC> t = default;'
          xr_use='cpppick.Wrap<int> w = default; printf("%d\n", w.get());'
          printf 'import cpp "a2.hpp";\nimport cpp "b.hpp";\nextern int main() { %s %s return 0; }\n' \
            "$xr_bad" "$xr_use" >"$xr/xr_seed.cb"
          printf 'import cpp "a2.hpp";\nimport cpp "b.hpp";\nextern int main() { %s %s return 0; }\n' \
            "$xr_use" "$xr_bad" >"$xr/xr_rev.cb"
          xg_step rev_fresh "$xr/fresh_cache" "$xr/xr_rev.cb" cold 1 "" || true
          if [ -z "$cc_fail" ]; then
            xg_step rev_seed "$xr/cache" "$xr/xr_seed.cb" cold 1 "" || true
            xg_step rev_warm "$xr/cache" "$xr/xr_rev.cb" warm 1 "" || true
            xg_step rev_check "$xr/cache" "$xr/xr_rev.cb" check 1 "" || true
            xg_same rev_fresh rev_warm || true
            xg_same rev_fresh rev_check || true
          fi
        fi
        # A served owner-probe refusal whose cold chunk only failed name lookup (b.hpp declares
        # no Wrap) left no TU state: warm never replays it (-v count 0) and matches fresh. The
        # served_probe refusal (a failed instantiation) is still replayed into its live TU.
        if [ -z "$cc_fail" ]; then
          xl="$xg/lookup_only"
          mkdir -p "$xl/cache" "$xl/fresh_cache" "$xl/sp_cache"
          for xl_c in cache fresh_cache sp_cache; do
            [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$xl/$xl_c/"
          done
          cp "$xr/a2.hpp" "$xr/b.hpp" "$xr/xr_seed.cb" "$xr/xr_rev.cb" "$xl/"
          xl_use='cpppick.Wrap<int> w = default; printf("%d\n", w.get());'
          xl_more='cpppick.MemberTie m = default; printf("%d\n", m.q(7, 1L));'
          printf 'import cpp "b.hpp";\nimport cpp "a2.hpp";\nextern int main() { %s return 0; }\n' \
            "$xl_use" >"$xl/xl_seed.cb"
          printf 'import cpp "b.hpp";\nimport cpp "a2.hpp";\nextern int main() { %s %s return 0; }\n' \
            "$xl_use" "$xl_more" >"$xl/xl_pair.cb"
          xl_verbose() {   # tag cache source expected_rc expected_value -> replay lines in $xl/$tag.replays
            local rc=0 out=""
            CFLAT_CACHE_DIR="$xl/$2" $TIMEOUT "$CFLAT" "$xl/$3" -i "$xl" -i "$LIB" -B \
              -o "$xl/$1.bin" -v >"$xl/$1.log" 2>"$xl/$1.err" || rc=$?
            # stdout is block buffered, stderr is not: one shared file splits lines mid-word.
            cat "$xl/$1.err" >>"$xl/$1.log"
            if [ "$rc" -eq 0 ]; then out="$("$xl/$1.bin" 2>&1 | tr -d '\r\n')"; fi
            grep -F "replayed into its live TU" "$xl/$1.log" >"$xl/$1.replays" || true
            if [ "$rc" -ne "$4" ] || { [ "$rc" -eq 0 ] && [ "$out" != "$5" ]; }; then
              cc_fail="(15f) $1 rc=$rc value '$out', expected rc $4 value '$5'"
              return 1
            fi
          }
          xg_step lookup_fresh "$xl/fresh_cache" "$xl/xl_pair.cb" cold 0 "53" || true
          [ -z "$cc_fail" ] && { xg_step lookup_seed "$xl/cache" "$xl/xl_seed.cb" cold 0 "5" || true; }
          [ -z "$cc_fail" ] && { xl_verbose lookup_warm cache xl_pair.cb 0 "53" || true; }
          if [ -z "$cc_fail" ] && [ -s "$xl/lookup_warm.replays" ]; then
            cc_fail="(15f) lookup_warm replayed a lookup-only refusal: $(head -n 1 "$xl/lookup_warm.replays")"
          fi
          [ -z "$cc_fail" ] && { xg_step lookup_sp_seed "$xl/sp_cache" "$xl/xr_seed.cb" cold 1 "" || true; }
          [ -z "$cc_fail" ] && { xl_verbose lookup_sp_warm sp_cache xr_rev.cb 1 "" || true; }
          if [ -z "$cc_fail" ] && ! grep -qF "'cpppick::MemberTieT<cpppick::PickNC>' replayed" \
              "$xl/lookup_sp_warm.replays"; then
            cc_fail="(15f) lookup_sp_warm did not replay the served MemberTieT<PickNC> refusal"
          fi
        fi
      fi
    fi
  fi
  if [ -z "$cc_fail" ]; then
    # (16) A class-typed global's request names the class by the spelling its writer knew. On
    # one fresh cache, the global's size (a) then std.vector<int> of it (b), and b then a, must
    # run as each does alone: a served entry must not bind a class name the program never registered.
    # A const class global stays const both ways (cgv.k() is 1, the non-const overload is 2).
    mkdir -p "$cc_dir/order/c1" "$cc_dir/order/c2"
    printf '%s\n' '#pragma once' '#include <vector>' '#include <map>' \
      'namespace ccorder { inline std::vector<int> gv{1, 2, 3}; inline std::map<int, int> gm{{1, 2}};' \
      'template <class T> struct Cg { T t{}; int k() const { return 1; } int k() { return 2; } };' \
      'inline const Cg<int> cgv; }' \
      >"$cc_dir/order/ccorder.h"
    printf '%s\n' 'import cpp {"vector", "map", "ccorder.h"};' 'extern int main()' '{' \
      '    printf("%d\n", (int)ccorder.gv.size());' '    return 0;' '}' >"$cc_dir/order/a.cb"
    printf '%s\n' 'import cpp {"vector", "map", "ccorder.h"};' 'extern int main()' '{' \
      '    std.vector<int> p = ccorder.gv;' '    printf("%d\n", (int)p.size() * ccorder.cgv.k());' '    return 0;' '}' \
      >"$cc_dir/order/b.cb"
    cc_order_run() { # <program> <cache dir>: compile into that cache, print the program's output
      local bin="$cc_dir/order/$1.$(basename "$2").bin"
      CFLAT_CACHE_DIR="$2" $TIMEOUT "$CFLAT" "$cc_dir/order/$1.cb" -i "$cc_dir/order" -B \
        -o "$bin" >"$cc_dir/order/$1.$(basename "$2").log" 2>&1 || return 1
      "$bin"
    }
    cc_order_fresh() { # <cache dir> <first> <second>: both print 3 on a fresh cache, in order
      rm -rf "$1"; mkdir -p "$1"
      [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$1/"
      cc_order_run "$2" "$1" >/dev/null 2>&1 || return 1
      cc_order_run "$3" "$1" >"$cc_dir/order/$3.$(basename "$1").out" 2>&1 || return 1
      [ "$(cat "$cc_dir/order/$3.$(basename "$1").out")" = "3" ]
    }
    cc_order_fresh "$cc_dir/order/c1" a b || cc_fail="(16) b compiled after a on one fresh cache did not run as b alone"
    [ -z "$cc_fail" ] && { cc_order_fresh "$cc_dir/order/c2" b a \
      || cc_fail="(16) a compiled after b on one fresh cache did not run as a alone"; }
  fi
  if [ -z "$cc_fail" ]; then
    # (17) A header harvest parsed under one macOS SDK is not served to a parse under another
    # spelling of it: after a compile against the SDK by its real path, the same program against
    # a symlink to that SDK must compile as a cold compile does (std::function's owner is the
    # group that declares it, so a stale harvest must not name the other group as its owner).
    sr_sdk="$(cd "${SDKROOT:-$(xcrun --show-sdk-path 2>/dev/null)}" 2>/dev/null && pwd -P)"
    if [ -n "$sr_sdk" ] && [ -d "$sr_sdk/usr/include/c++/v1" ]; then
      sr="$cc_dir/sysroot"
      mkdir -p "$sr/cache"
      [ -d "$cc_dir/cache/runtime" ] && cp -R "$cc_dir/cache/runtime" "$sr/cache/"
      ln -s "$sr_sdk" "$sr/Linked.sdk"
      printf '%s\n' 'import cpp "cpp_interop_sfinae.h";' 'import cpp "cpp_interop_basic.h";' \
        'import cpp "cpp_interop_t520_callable.h";' 'import cpp "functional";' 'extern int main()' '{' \
        '    std.function<int(cpptw.Twin*)> a;' '    std.function<void*()> b;' '    return 0;' '}' \
        >"$sr/sr.cb"
      # IR only: the link step shells out to xcodebuild, which rejects a symlinked -sdk path.
      if ! SDKROOT="$sr_sdk" CFLAT_CACHE_DIR="$sr/cache" $TIMEOUT "$CFLAT" "$sr/sr.cb" -i "$LIB" \
          --out-lli "$sr/real.ll" >"$sr/real.log" 2>&1; then
        cc_fail="(17) compile against the SDK by its real path failed"
      elif ! SDKROOT="$sr/Linked.sdk" CFLAT_CACHE_DIR="$sr/cache" $TIMEOUT "$CFLAT" "$sr/sr.cb" \
          -i "$LIB" --out-lli "$sr/link.ll" >"$sr/link.log" 2>&1; then
        cc_fail="(17) compile against a symlink spelling of the same SDK failed (stale harvest served)"
      fi
      # (18) The -o output, and the cached object of a .c file, name the SDK too: the same output
      # path is up to date only while SDKROOT is unchanged.
      printf '%s\n' 'int sr_c(void) { return 3; }' >"$sr/sr.c"
      printf '%s\n' 'import "sr.c";' 'extern int main() { return sr_c() - 3; }' >"$sr/srm.cb"
      # Xcode's own clang, not the /usr/bin stub: given an SDK path it cannot look up, the stub opens
      # the "install the command line developer tools" dialog.
      sr_cc="$(dirname "$(xcrun --find clang 2>/dev/null)")"
      sr_build() { SDKROOT="$1" PATH="$sr_cc:$PATH" CFLAT_CACHE_DIR="$sr/cache" $TIMEOUT "$CFLAT" "$sr/srm.cb" -v -o "$sr/srm" >"$sr/$2.log" 2>&1; }
      if [ -z "$cc_fail" ]; then
        CFLAT_CACHE_DIR="$sr/cache" $TIMEOUT "$CFLAT" --init >"$sr/init.log" 2>&1 || true  # an exe links the cached runtime
        if ! sr_build "$sr_sdk" c1 || ! sr_build "$sr_sdk" c2; then
          cc_fail="(18) a .c import against the SDK by its real path failed"
        elif ! grep -q '^up to date' "$sr/c2.log"; then
          cc_fail="(18) an unchanged compile was not up to date"
        else
          sr_build "$sr/Linked.sdk" c3 || true  # the link may refuse a symlinked SDK; the object compile comes first
          grep -q '#1 (object compile)' "$sr/c3.log" \
            || cc_fail="(18) another SDKROOT reused the output or the .c object of the first"
        fi
      fi
    fi
  fi
  cat "$cc_dir"/*.log >"$cc_log" 2>/dev/null
  if [ -z "$cc_fail" ]; then
    write_result "$cc_name" "PASS" "$cc_t0"
    rm -rf "$cc_dir"
  else
    write_result "$cc_name" "FAIL: $cc_fail" "$cc_t0"
  fi
}

if [ "$RUN_MODE" -eq 0 ]; then
  run_cxx_request_cache_consistency >"$RES/_cc_consistency.out" 2>&1 &
  cc_pid=$!
fi

# Static checks 2-5 read sources only: launched before the workers, in the background (~10 s of
# python), and waited for before check 1 runs.
run_leg_lint static &
leg_lint_pid=$!

# C++ interop fixtures go first (already started above unless --run) so the longest tests start first. One run each under the shared
# header cache: --error-on-cpp-reparse still fails any second parse of a header.
pool_err_list=""
[ "$RUN_MODE" -eq 0 ] && pool_err_list="$err_list"
printf '%s%s%s' "$cpp_list" "$cb_list" "$pool_err_list" | grep -v '^$' \
  | xargs -P "$pool_jobs" -I{} bash -c 'run_cb_or_err "$@"' _ {}
[ -n "$cpp_pid" ] && wait "$cpp_pid"

# The opt-in JIT smoke set also checks the deliberate prebuilt-library rejection. The fixture
# mixes an imported C source with a prebuilt package library; the latter must be diagnosed before
# JIT materialization rather than producing an unresolved-symbol list.
if [ "$RUN_MODE" -eq 1 ]; then
  rejected_name="run_prebuilt_c_rejected"
  rejected_log="$RES/$rejected_name.log"
  rejected_t0=$(now_ms)
  if $TIMEOUT "$CFLAT" "$SRC/test_c_interop.cb" -i "$LIB" --locale-dir "$LOCALE_DIR" \
      --run --nologo >"$rejected_log" 2>&1; then
    write_result "$rejected_name" "FAIL: prebuilt C library was accepted by --run" "$rejected_t0"
  elif grep -Fq "does not support prebuilt C libraries" "$rejected_log"; then
    write_result "$rejected_name" "PASS" "$rejected_t0"
  else
    write_result "$rejected_name" "FAIL: --run prebuilt-library diagnostic missing" "$rejected_t0"
  fi
fi

# --init writes the parser's prediction tables; a damaged or cut file must be ignored, never believed.
run_parser_tables_damage() {
  pt_name="parser_tables_damage"
  pt_dir="$RES/$pt_name.d"
  pt_t0=$(now_ms)
  pt_fail=""
  pt_good="$(dirname "$CFLAT")/.cflat/parser_tables.bin"
  rm -rf "$pt_dir"
  mkdir -p "$pt_dir/flip" "$pt_dir/cut"
  if [ ! -s "$pt_good" ]; then pt_fail="--init-local wrote no parser_tables.bin"
  else
    # Every fourth byte of the edge array, so undetected damage would change many predictions.
    perl -0777 -pe 'my $n = length; for (my $i = $n - 60000; $i < $n; $i += 4) { substr($_, $i, 1) ^= "\x01" }' \
      "$pt_good" >"$pt_dir/flip/parser_tables.bin"
    head -c 5000 "$pt_good" >"$pt_dir/cut/parser_tables.bin"
    for pt_case in flip cut; do
      CFLAT_CACHE_DIR="$pt_dir/$pt_case" $TIMEOUT "$CFLAT" "$SRC/test_operators.cb" -i "$LIB" \
        --check --locale en --locale-dir "$LOCALE_DIR" >"$pt_dir/$pt_case.log" 2>&1 \
        || pt_fail="$pt_fail a compile over a damaged table file failed ($pt_dir/$pt_case.log)"
    done
    # A compile adds what it learned. The second may add a few paths whose outcome the first had
    # memoized; after that the file stays as it is.
    mkdir -p "$pt_dir/learn"
    cp "$(dirname "$pt_good")/parser_tables.core.bin" "$pt_dir/learn/parser_tables.bin"
    for pt_case in first second third; do
      CFLAT_CACHE_DIR="$pt_dir/learn" $TIMEOUT "$CFLAT" "$SRC/test_operators.cb" -i "$LIB" \
        --check --locale en --locale-dir "$LOCALE_DIR" >"$pt_dir/learn_$pt_case.log" 2>&1 \
        || pt_fail="$pt_fail the $pt_case compile over learned tables failed ($pt_dir/learn_$pt_case.log)"
      cp "$pt_dir/learn/parser_tables.bin" "$pt_dir/learned_$pt_case.bin"
    done
    cmp -s "$(dirname "$pt_good")/parser_tables.core.bin" "$pt_dir/learned_first.bin" \
      && pt_fail="$pt_fail a large source added nothing to parser_tables.bin"
    cmp -s "$pt_dir/learned_second.bin" "$pt_dir/learned_third.bin" \
      || pt_fail="$pt_fail a repeated compile changed parser_tables.bin again"
  fi
  if [ -z "$pt_fail" ]; then write_result "$pt_name" "PASS" "$pt_t0"
  else write_result "$pt_name" "FAIL: $pt_fail" "$pt_t0"; fi
}

# macOS: clang spells an SDK header through a symlinked SDK path (MacOSX.sdk) while the importer resolves
# it; both name the same file. A name that is no file (<built-in>) must not resolve against the cwd.
run_macos_header_scope() {
  hs_name="macos_header_scope"
  hs_dir="$RES/$hs_name.d"
  hs_log="$RES/$hs_name.log"
  hs_t0=$(now_ms)
  hs_fail=""
  hs_sdk="${SDKROOT:-$(xcrun --show-sdk-path 2>/dev/null)}"
  [ -d "$hs_sdk/usr/include" ] || return 0   # no SDK installed: nothing to link to
  rm -rf "$hs_dir"; mkdir -p "$hs_dir/proj" "$hs_dir/cache"
  ln -s "$(cd "$hs_sdk" && pwd -P)" "$hs_dir/Linked.sdk"
  printf '%s\n' 'import "time.h";' 'import "stdlib.h";' 'extern int main()' '{' \
    '    qsort(nullptr, (size_t)0, (size_t)1, nullptr);' '    return time(nullptr) > 0 ? 0 : 1;' '}' >"$hs_dir/sdk.cb"
  printf '%s\n' '#define HS_ONE 1' 'static inline int hs_f(void) { return HS_ONE; }' >"$hs_dir/proj/hs.h"
  printf '%s\n' 'import "hs.h";' 'int _LP64 = 7;' 'extern int main() { return hs_f() + _LP64 - 8; }' >"$hs_dir/proj/cwd.cb"
  if ! SDKROOT="$hs_dir/Linked.sdk" CFLAT_CACHE_DIR="$hs_dir/cache" $TIMEOUT "$CFLAT" "$hs_dir/sdk.cb" --check \
      >"$hs_log" 2>&1; then
    hs_fail="C functions lost through a symlinked SDK"
  elif ! (cd "$hs_dir/proj" && CFLAT_CACHE_DIR="$hs_dir/cache" $TIMEOUT "$CFLAT" cwd.cb --check >>"$hs_log" 2>&1); then
    hs_fail="a predefined macro bound as a header macro from the header's own directory"
  fi
  if [ -z "$hs_fail" ]; then write_result "$hs_name" "PASS" "$hs_t0"
  else write_result "$hs_name" "FAIL: $hs_fail" "$hs_t0"; fi
}

# Warm/cold parity of global default-construction folding. A core constructor arrives LAZY from
# the bitcode cache, so a fold that reads its body must materialize it; when it does not, a global
# silently drops to zero-init and warns only under a warm cache. Compare the warning count of the
# same file compiled cold (an empty CFLAT_CACHE_DIR) and warm (the --init-local-prune cache).
# Runs beside the warm negative pass (it only needs the --init-local cache that pass reads).
run_fold_parity() {
  fold_name="global_default_fold_warm_parity"
  fold_log="$RES/$fold_name.log"
  fold_cold_cache="$RES/$fold_name.coldcache"
  fold_t0=$(now_ms)
  rm -rf "$fold_cold_cache"
  mkdir -p "$fold_cold_cache"
  CFLAT_CACHE_DIR="$fold_cold_cache" $TIMEOUT "$CFLAT" "$SRC/test_move.cb" -i "$LIB" \
    --check -v --locale en --locale-dir "$LOCALE_DIR" >"$fold_log" 2>&1
  fold_cold=$(grep -c "zero-initialized" "$fold_log")
  fold_warm_log="$RES/$fold_name.warm.log"
  CFLAT_CACHE_DIR="$(dirname "$CFLAT")/.cflat" $TIMEOUT "$CFLAT" "$SRC/test_move.cb" -i "$LIB" \
    --check -v --locale en --locale-dir "$LOCALE_DIR" >"$fold_warm_log" 2>&1
  fold_warm=$(grep -c "zero-initialized" "$fold_warm_log")
  rm -rf "$fold_cold_cache"
  if ! grep -q "core bitcode cache: miss" "$fold_log"; then
    write_result "$fold_name" "FAIL: cold leg reused a bitcode cache" "$fold_t0"
  elif ! grep -q "core bitcode cache: hit" "$fold_warm_log"; then
    write_result "$fold_name" "FAIL: warm leg did not hit the bitcode cache" "$fold_t0"
  elif [ "$fold_cold" = "$fold_warm" ]; then
    write_result "$fold_name" "PASS" "$fold_t0"
  else
    write_result "$fold_name" \
      "FAIL: zero-init warnings cold=$fold_cold warm=$fold_warm" "$fold_t0"
  fi
}

# Warm-cache pass: populate the local bitcode cache (--init-local-prune = --init-local
# plus deleting cache generations this build cannot read), then re-run the negative
# tests against it. This exercises the serializer round-trip that test.bat covers
# on Windows but test.sh previously never did. See
# internal/issue/init-cache-state-drop-invisible-on-posix.md.
# --init-local (not --init) so the cache lands in <exe dir>/.cflat: two worktrees or a
# Debug/Release pair testing concurrently then cannot collide on one ~/.cflat, and the
# suite never overwrites the developer's own per-user cache.
if [ "$RUN_MODE" -eq 0 ]; then
  if "$CFLAT" --init-local-prune >"$RES/_init.log" 2>&1; then
    run_parser_tables_damage &
    pt_pid=$!
    run_fold_parity &
    fold_pid=$!
    printf '%s' "$err_list" | grep -v '^$' | xargs -P "$JOBS" -I{} bash -c 'run_err_warm "$@"' _ {}
  else
    echo "FAIL: cflat --init-local-prune crashed (warm-cache pass could not run)"
    echo "FAIL" >"$RES/_init.result"
    tail -n 8 "$RES/_init.log" 2>/dev/null
    run_parser_tables_damage &
    pt_pid=$!
    run_fold_parity &
    fold_pid=$!
  fi
  wait "$fold_pid" "$pt_pid"
fi
# Check 1 (bare-leg count) reads the per-fixture err logs the cold and warm passes just wrote.
wait "$leg_lint_pid"
if [ "$RUN_MODE" -eq 0 ]; then
  run_leg_lint outputs
fi
if [ "$RUN_MODE" -eq 0 ] && [ "$(uname -s)" = "Darwin" ]; then
  run_macos_header_scope
fi

# Tooling regression: compile the existing function-pointer fixture with the ownership
# sanitizer, then verify a static-local move keeps both its runtime origin and DI record.
if [ "$RUN_MODE" -eq 0 ]; then
tooling_name="static_local_tooling"
tooling_log="$RES/$tooling_name.log"
tooling_bin="$RES/$tooling_name.bin"
tooling_ll="$RES/$tooling_name.ll"
run_tooling_probe() {
  $TIMEOUT sh -c 'trap "exit 134" ABRT; "$1" static-origin-check' sh "$tooling_bin" >>"$tooling_log" 2>&1
  return $?
}
tooling_t0=$(now_ms)
if ! $TIMEOUT "$CFLAT" "$SRC/test_function_ptr.cb" -i "$LIB" --locale-dir "$LOCALE_DIR" \
    --sanitize=ownership -o "$tooling_bin" --out-lli "$tooling_ll" >"$tooling_log" 2>&1; then
  write_result "$tooling_name" "FAIL compile" "$tooling_t0"
elif run_tooling_probe; then
  write_result "$tooling_name" "FAIL: sanitizer probe did not trap" "$tooling_t0"
elif ! grep -Fq "ownership violation: value moved at" "$tooling_log"; then
  write_result "$tooling_name" "FAIL: sanitizer probe lost the move origin" "$tooling_t0"
elif ! grep -Fq ".static.node.own_origin" "$tooling_ll" \
    || ! grep -Eq 'name: "node".*isLocal: true' "$tooling_ll"; then
  write_result "$tooling_name" "FAIL: static-local origin or debug metadata is missing" "$tooling_t0"
else
  write_result "$tooling_name" "PASS" "$tooling_t0"
fi
fi

# --symbol-dump-opt over a file that fails analysis, then a clean file: rc 1, never a crash (T65).
if [ "$RUN_MODE" -eq 0 ]; then
dumpopt_name="symbol_dump_opt_after_error"
dumpopt_log="$RES/$dumpopt_name.log"
dumpopt_t0=$(now_ms)
# A genuinely failing file (an err_*.cb fixture analyzes clean once its expect_errors match).
dumpopt_bad="$RES/$dumpopt_name.cb"
printf 'extern int main() { return dumpoptUndefinedName; }\n' >"$dumpopt_bad"
$TIMEOUT "$CFLAT" "$dumpopt_bad" "$SRC/test_basic.cb" -i "$LIB" \
    --locale-dir "$LOCALE_DIR" --symbol-dump-opt module >"$dumpopt_log" 2>&1
dumpopt_rc=$?
if [ "$dumpopt_rc" -ne 1 ]; then
  write_result "$dumpopt_name" "FAIL: rc $dumpopt_rc (expected 1)" "$dumpopt_t0"
elif ! grep -q "define" "$dumpopt_log"; then
  write_result "$dumpopt_name" "FAIL: clean file printed no optimized IR" "$dumpopt_t0"
else
  write_result "$dumpopt_name" "PASS" "$dumpopt_t0"
fi
fi

# --symbol-dump-ir/-opt honour --platform like a normal compile: the win64 view names C++ symbols
# MS-style and carries the win64 target triple; an unknown --platform is refused (rc 1, named).
if [ "$RUN_MODE" -eq 0 ]; then
platdump_name="symbol_dump_platform"
platdump_src="$RES/$platdump_name.cb"
platdump_ir="$RES/$platdump_name.ir.log"
platdump_opt="$RES/$platdump_name.opt.log"
platdump_bad="$RES/$platdump_name.bad.log"
platdump_t0=$(now_ms)
printf '%s\n' 'import cpp "cpp_interop_mm.h";' \
  'float platdumpUse(float v) { return mmprobe.accept_float(v); }' \
  'extern int main() { return (int)platdumpUse(1.0f); }' >"$platdump_src"
platdump_rc=0
$TIMEOUT "$CFLAT" "$platdump_src" -i "$LIB" --locale-dir "$LOCALE_DIR" --platform win64 \
  --symbol-dump-ir function:platdumpUse >"$platdump_ir" 2>&1 || platdump_rc=1
$TIMEOUT "$CFLAT" "$platdump_src" -i "$LIB" --locale-dir "$LOCALE_DIR" --platform win64 \
  --symbol-dump-opt module >"$platdump_opt" 2>&1 || platdump_rc=1
$TIMEOUT "$CFLAT" "$platdump_src" -i "$LIB" --locale-dir "$LOCALE_DIR" --platform windows \
  --symbol-dump-ir module >"$platdump_bad" 2>&1
platdump_badrc=$?
if [ "$platdump_rc" -ne 0 ]; then
  write_result "$platdump_name" "FAIL: win64 dump rc $platdump_rc" "$platdump_t0"
elif ! grep -Fq '?accept_float@mmprobe@@YAMM@Z' "$platdump_ir"; then
  write_result "$platdump_name" "FAIL: win64 IR dump is not MS-mangled" "$platdump_t0"
elif ! grep -Fq 'target triple = "x86_64-pc-windows-msvc"' "$platdump_opt"; then
  write_result "$platdump_name" "FAIL: win64 optimized dump has the wrong triple" "$platdump_t0"
elif [ "$platdump_badrc" -ne 1 ] || ! grep -Fq "unknown target platform 'windows'" "$platdump_bad"; then
  write_result "$platdump_name" "FAIL: unknown --platform not refused" "$platdump_t0"
else
  write_result "$platdump_name" "PASS" "$platdump_t0"
fi
fi

# Darwin debug-info tooling: -g must leave source lines reachable through either a dSYM
# or the retained object when dsymutil is unavailable.
if [ "$RUN_MODE" -eq 0 ] && [ "$(uname -s)" = "Darwin" ] \
    && command -v dwarfdump >/dev/null 2>&1; then
dsym_name="macos_g_dsym"
dsym_log="$RES/$dsym_name.log"
dsym_bin="$RES/$dsym_name.bin"
dsym_debug="$RES/$dsym_name.debug"
dsym_t0=$(now_ms)
if ! $TIMEOUT "$CFLAT" "$SRC/test_function_ptr.cb" -i "$LIB" -g \
    --locale-dir "$LOCALE_DIR" -o "$dsym_bin" >"$dsym_log" 2>&1; then
  write_result "$dsym_name" "FAIL compile" "$dsym_t0"
else
  dsym_artifact=""
  if [ -d "$dsym_bin.dSYM" ]; then
    dsym_artifact="$dsym_bin.dSYM"
  elif [ -f "$dsym_bin.o" ]; then
    dsym_artifact="$dsym_bin.o"
  fi
  if [ -z "$dsym_artifact" ] \
      || ! dwarfdump --debug-line "$dsym_artifact" >"$dsym_debug" 2>&1 \
      || ! grep -Fq "test_function_ptr.cb" "$dsym_debug"; then
    write_result "$dsym_name" "FAIL: source lines are not reachable" "$dsym_t0"
  else
    write_result "$dsym_name" "PASS" "$dsym_t0"
  fi
fi

# A C header inline (c_inline_hdr_only_call, static inline in Test/library/c_inline_demand_transitive.h,
# called by test_c_interop.cb) must get a concrete DW_TAG_subprogram (DW_AT_low_pc) under -g. The
# abstract DIE alone (DW_AT_inline, no code) is present on master too, so it does not count.
inline_name="macos_g_c_inline_subprogram"
inline_bin="$RES/$inline_name.bin"
inline_debug="$RES/$inline_name.debug"
inline_log="$RES/$inline_name.log"
inline_t0=$(now_ms)
if ! $TIMEOUT "$CFLAT" "$SRC/test_c_interop.cb" -i "$LIB" -O2 -g \
    --locale-dir "$LOCALE_DIR" -o "$inline_bin" >"$inline_log" 2>&1; then
  write_result "$inline_name" "FAIL compile" "$inline_t0"
else
  inline_artifact=""
  if [ -d "$inline_bin.dSYM" ]; then
    inline_artifact="$inline_bin.dSYM"
  elif [ -f "$inline_bin.o" ]; then
    inline_artifact="$inline_bin.o"
  fi
  if [ -z "$inline_artifact" ] \
      || ! dwarfdump --debug-info "$inline_artifact" >"$inline_debug" 2>&1 \
      || ! awk '/^0x/ { if (tag && pc && name) found = 1; tag = ($0 ~ /DW_TAG_subprogram/);
                        pc = 0; name = 0; next }
                tag && /DW_AT_low_pc/ { pc = 1 }
                tag && /DW_AT_name[[:space:]]+\("c_inline_hdr_only_call"\)/ { name = 1 }
                END { if (tag && pc && name) found = 1; exit !found }' "$inline_debug"; then
    write_result "$inline_name" "FAIL: C header inline has no concrete DW_TAG_subprogram" "$inline_t0"
  else
    write_result "$inline_name" "PASS" "$inline_t0"
  fi
fi

# A C++ header inline (cppinl::twice, Test/library/cpp_interop_inline.h) must get a concrete
# DW_TAG_subprogram (DW_AT_low_pc, header decl_file) under -g. A generated two-line caller keeps the
# -g compile cheap; the default -O0 keeps the body out of line. Before T181 no DIE named the header.
cxx_inline_name="macos_g_cxx_inline_subprogram"
cxx_inline_src="$RES/$cxx_inline_name.cb"
cxx_inline_bin="$RES/$cxx_inline_name.bin"
cxx_inline_debug="$RES/$cxx_inline_name.debug"
cxx_inline_log="$RES/$cxx_inline_name.log"
cxx_inline_t0=$(now_ms)
printf 'import cpp "%s/cpp_interop_inline.h";\nextern int main() { return cppinl.twice(5) == 30 ? 0 : 1; }\n' \
    "$LIB" >"$cxx_inline_src"
if ! $TIMEOUT "$CFLAT" "$cxx_inline_src" -i "$LIB" -g \
    --locale-dir "$LOCALE_DIR" -o "$cxx_inline_bin" >"$cxx_inline_log" 2>&1; then
  write_result "$cxx_inline_name" "FAIL compile" "$cxx_inline_t0"
else
  cxx_inline_artifact=""
  if [ -d "$cxx_inline_bin.dSYM" ]; then
    cxx_inline_artifact="$cxx_inline_bin.dSYM"
  elif [ -f "$cxx_inline_bin.o" ]; then
    cxx_inline_artifact="$cxx_inline_bin.o"
  fi
  if [ -z "$cxx_inline_artifact" ] \
      || ! dwarfdump --debug-info "$cxx_inline_artifact" >"$cxx_inline_debug" 2>&1 \
      || ! awk '/^0x/ { if (tag && pc && name && file) found = 1; tag = ($0 ~ /DW_TAG_subprogram/);
                        pc = 0; name = 0; file = 0; next }
                tag && /DW_AT_low_pc/ { pc = 1 }
                tag && /DW_AT_name[[:space:]]+\("twice"\)/ { name = 1 }
                tag && /DW_AT_decl_file.*cpp_interop_inline\.h/ { file = 1 }
                END { if (tag && pc && name && file) found = 1; exit !found }' "$cxx_inline_debug"; then
    write_result "$cxx_inline_name" "FAIL: C++ header inline has no concrete DW_TAG_subprogram" "$cxx_inline_t0"
  else
    write_result "$cxx_inline_name" "PASS" "$cxx_inline_t0"
  fi
fi
fi

# Sanitizer pass: test_core.cb carries legs gated on `if const (__SANITIZE_OWNERSHIP__)`
# (init_capacity poison fill). The ordinary pass compiles without the sanitizer, so those
# arms fold away and never run. Compile and run the same fixture once more with
# --sanitize=ownership (AOT -o, not --run: the sanitizer implies -g) and report it as
# test_core.sanitize. The fixture also raises its own expected-leg total under the gate,
# so a sanitized total no higher than the plain one means the gate did not take - that
# is the non-vacuity check below.
if [ "$RUN_MODE" -eq 0 ] && ! is_skipped test_core; then
san_name="test_core.sanitize"
san_log="$RES/$san_name.log"
san_bin="$RES/$san_name.bin"
san_t0=$(now_ms)
read_leg_total() {
  sed -n 's/^[0-9]* \/ \([0-9]*\) tests passed\.$/\1/p' "$1" | tail -n 1
}
if ! $TIMEOUT "$CFLAT" "$SRC/test_core.cb" -i "$LIB" --locale-dir "$LOCALE_DIR" \
    --sanitize=ownership -o "$san_bin" >"$san_log" 2>&1; then
  write_result "$san_name" "FAIL compile" "$san_t0"
elif ! $TIMEOUT "$san_bin" </dev/null >>"$san_log" 2>&1; then
  write_result "$san_name" "FAIL run" "$san_t0"
else
  san_total="$(read_leg_total "$san_log")"
  plain_total="$(read_leg_total "$RES/test_core.log")"
  if [ -z "$san_total" ]; then
    write_result "$san_name" "FAIL: sanitized run printed no leg total" "$san_t0"
  elif [ -n "$plain_total" ] && [ "$san_total" -le "$plain_total" ]; then
    write_result "$san_name" "FAIL: sanitizer-gated legs did not run ($san_total <= $plain_total)" "$san_t0"
  else
    write_result "$san_name" "PASS" "$san_t0"
  fi
fi
fi

# CLI regression: -D global defines. Covers the attached and separated spellings, an int
# and a string value, later-wins ordering, defines used as ordinary values and as
# compile-time constants in generic code, and the reserved-name rejection.
if [ "$RUN_MODE" -eq 0 ]; then
defines_name="cli_defines"
defines_log="$RES/$defines_name.log"
defines_off_log="$RES/$defines_name.off.log"
defines_ir="$RES/$defines_name.ll"
defines_t0=$(now_ms)
if ! $TIMEOUT "$CFLAT" "$SRC/cli_defines_fixture.cb" -i "$LIB" --locale-dir "$LOCALE_DIR" \
    -DCLI_DEF_ON=0 -DCLI_DEF_ON -D CLI_DEF_LEVEL=6 -DCLI_DEF_LEVEL=7 -DCLI_DEF_TAG=nightly -DCLI_SIMD_LANES=8 -DCAP=4 \
    -DCLI_DEF_BIG=3000000000 -DCLI_DEF_U=7u -DCLI_DEF_HEX=0x80000000 -DCLI_DEF_NEGU=-5u -DCLI_DEF_U64MAX=18446744073709551615 \
    --run --nologo >"$defines_log" 2>&1; then
  write_result "$defines_name" "FAIL: -D fixture did not compile or run" "$defines_t0"
elif ! grep -Fq "mode=on level=7 tag=nightly" "$defines_log"; then
  write_result "$defines_name" "FAIL: -D value or later-wins ordering is wrong" "$defines_t0"
elif ! grep -Fq "value sum=21 scaled=14" "$defines_log"; then
  write_result "$defines_name" "FAIL: -D constant did not fold as a value" "$defines_t0"
elif ! grep -Fq "generic cap=8 alias=8 count=2 pick=10" "$defines_log"; then
  write_result "$defines_name" "FAIL: -D constant did not reach generic code" "$defines_t0"
elif ! grep -Fq "value member=80 function=8 negative=-1 nested=8" "$defines_log"; then
  write_result "$defines_name" "FAIL: generic value parameter specialization is wrong" "$defines_t0"
elif ! grep -Fq "value bare=4 constarg=16" "$defines_log"; then
  write_result "$defines_name" "FAIL: a bare -D define or const global did not fold as a value argument" "$defines_t0"
elif ! grep -Fq "simd define=3 const=4" "$defines_log"; then
  write_result "$defines_name" "FAIL: -D or const global did not reach simd lane count" "$defines_t0"
elif ! grep -Fq "wide big=3000000000 u=7 umin8=4294967295 hex=2147483648 ifc=1" "$defines_log"; then
  write_result "$defines_name" "FAIL: a wide -D integer is not typed as its literal" "$defines_t0"
elif ! grep -Fq "neg u=4294967291" "$defines_log"; then
  write_result "$defines_name" "FAIL: a negative unsigned -D is not typed as its literal" "$defines_t0"
elif ! grep -Fq "u64 max=18446744073709551615" "$defines_log"; then
  write_result "$defines_name" "FAIL: a u64 -D is folded as a signed value argument" "$defines_t0"
elif ! $TIMEOUT "$CFLAT" "$SRC/cli_defines_fixture.cb" -i "$LIB" --locale-dir "$LOCALE_DIR" \
    -DCLI_DEF_ON=0 -DCLI_DEF_LEVEL=7 -DCLI_DEF_TAG=nightly -DCLI_SIMD_LANES=8 -DCAP=4 --run --nologo \
    -DCLI_DEF_BIG=3000000000 -DCLI_DEF_U=7u -DCLI_DEF_HEX=0x80000000 -DCLI_DEF_NEGU=-5u -DCLI_DEF_U64MAX=18446744073709551615 \
    >"$defines_off_log" 2>&1; then
  write_result "$defines_name" "FAIL: -D fixture did not run with the off define set" "$defines_t0"
elif ! grep -Fq "mode=off level=7 tag=nightly" "$defines_off_log" \
  || ! grep -Fq "generic cap=8 alias=8 count=2 pick=20" "$defines_off_log"; then
  write_result "$defines_name" "FAIL: flipping a -D did not reselect the if const arm" "$defines_t0"
elif ! $TIMEOUT "$CFLAT" "$SRC/cli_defines_fixture.cb" -i "$LIB" --locale-dir "$LOCALE_DIR" \
    -DCLI_DEF_ON=1 -DCLI_DEF_LEVEL=7 -DCLI_DEF_TAG=nightly -DCLI_SIMD_LANES=8 -DCAP=4 \
    -DCLI_DEF_BIG=3000000000 -DCLI_DEF_U=7u -DCLI_DEF_HEX=0x80000000 -DCLI_DEF_NEGU=-5u -DCLI_DEF_U64MAX=18446744073709551615 \
    --out-lli "$defines_ir" --nologo >>"$defines_log" 2>&1; then
  write_result "$defines_name" "FAIL: value-parameter IR probe did not compile" "$defines_t0"
elif [ "$(grep -c 'Buf\$int\$.8" = type' "$defines_ir")" -ne 1 ]; then
  write_result "$defines_name" "FAIL: equivalent folded values did not share one generic instantiation" "$defines_t0"
elif ! grep -Fq "simd define=3 const=4" "$defines_off_log"; then
  write_result "$defines_name" "FAIL: -D or const global did not reach simd lane count" "$defines_t0"
elif $TIMEOUT "$CFLAT" "$SRC/cli_defines_fixture.cb" -i "$LIB" --locale-dir "$LOCALE_DIR" \
    -D__MACOS__=0 --check >>"$defines_log" 2>&1; then
  write_result "$defines_name" "FAIL: -D redefined a builtin macro" "$defines_t0"
elif $TIMEOUT "$CFLAT" "$SRC/cli_defines_fixture.cb" "$SRC/no_such_extra_input.cpp" -i "$LIB" \
    -o "$RES/$defines_name.extra" --nologo >"$defines_off_log" 2>&1 \
  || ! grep -Fq "is not a C source (.c)" "$defines_off_log"; then
  write_result "$defines_name" "FAIL: an extra input that is not a .c file was ignored" "$defines_t0"
else
  write_result "$defines_name" "PASS" "$defines_t0"
fi
fi

# Header cache: a dead cheaders/v<M> directory whose newest mtime is over 24 hours old is removed on
# the first header import of a process; a fresh one, a non-numeric name, a symlink (and its target)
# and the live version stay. Private cache dir (core cache copied, header cache not); fake dirs
# back-dated with touch -t.
if [ "$RUN_MODE" -eq 0 ]; then
  pv_name="cheader_version_prune"
  pv_dir="$RES/$pv_name.d"
  pv_log="$RES/$pv_name.log"
  pv_t0=$(now_ms)
  rm -rf "$pv_dir"; mkdir -p "$pv_dir/cache/cheaders/v1" "$pv_dir/cache/cheaders/v2" \
    "$pv_dir/cache/cheaders/vX" "$pv_dir/outside"
  if [ -d "$(dirname "$CFLAT")/.cflat" ]; then
    for pv_e in "$(dirname "$CFLAT")/.cflat"/*; do
      [ "$(basename "$pv_e")" = cheaders ] || cp -R "$pv_e" "$pv_dir/cache/"
    done
  fi
  touch "$pv_dir/cache/cheaders/v1/f" "$pv_dir/cache/cheaders/v2/f" "$pv_dir/cache/cheaders/vX/f" \
    "$pv_dir/outside/f"
  ln -s "$pv_dir/outside" "$pv_dir/cache/cheaders/v3"
  pv_old=$(date -v-30d +%Y%m%d%H%M 2>/dev/null || date -d '30 days ago' +%Y%m%d%H%M)
  touch -t "$pv_old" "$pv_dir/cache/cheaders/v1/f" "$pv_dir/cache/cheaders/v1" \
    "$pv_dir/cache/cheaders/vX/f" "$pv_dir/cache/cheaders/vX" "$pv_dir/outside/f" "$pv_dir/outside"
  printf '%s\n' 'import "c_macro_helpers.h";' 'int main()' '{' '    return 0;' '}' >"$pv_dir/p.cb"
  if ! CFLAT_CACHE_DIR="$pv_dir/cache" $TIMEOUT "$CFLAT" "$pv_dir/p.cb" -i "$LIB" -B -o "$pv_dir/p.bin" \
      >"$pv_log" 2>&1; then
    write_result "$pv_name" "FAIL: header import did not compile" "$pv_t0"
  elif [ -e "$pv_dir/cache/cheaders/v1" ]; then
    write_result "$pv_name" "FAIL: a dead version directory older than 24 hours survived" "$pv_t0"
  elif [ ! -e "$pv_dir/cache/cheaders/v2/f" ]; then
    write_result "$pv_name" "FAIL: a fresh version directory was removed" "$pv_t0"
  elif [ ! -e "$pv_dir/cache/cheaders/vX/f" ]; then
    write_result "$pv_name" "FAIL: a non-numeric directory was removed" "$pv_t0"
  elif [ ! -L "$pv_dir/cache/cheaders/v3" ] || [ ! -e "$pv_dir/outside/f" ]; then
    write_result "$pv_name" "FAIL: a symlinked version directory or its target was removed" "$pv_t0"
  elif [ -z "$(find "$pv_dir/cache/cheaders" -mindepth 1 -maxdepth 1 -type d -name 'v[0-9]*' \
      ! -name v2 ! -name v1 | head -n 1)" ]; then
    write_result "$pv_name" "FAIL: the live version directory is missing (leg is vacuous)" "$pv_t0"
  else
    write_result "$pv_name" "PASS" "$pv_t0"
  fi
  rm -rf "$pv_dir"
fi

# Collect. Matches test.bat's per-test output: "PASSED: <name>  [<elapsed>]".
pass=0; fail=0; failed_names=""
# The request-cache consistency check started beside the pool; collect it before counting.
if [ -n "${cc_pid:-}" ]; then
  wait "$cc_pid"
  cat "$RES/_cc_consistency.out"
fi

for r in "$RES"/*.result; do
  n="$(basename "$r" .result)"
  read -r status <"$r"
  elapsed=""
  if [ -f "$RES/$n.time" ]; then
    read -r ms <"$RES/$n.time"
    elapsed="$(awk -v ms="$ms" 'BEGIN{printf "%.2fs", ms/1000}')"
  fi
  if [ "$status" = "PASS" ]; then
    pass=$((pass+1))
    echo "PASSED: $n  [$elapsed]"
  else
    fail=$((fail+1)); failed_names="$failed_names $n"
    echo; echo "=== $n ==="; tail -n 8 "$RES/$n.log" 2>/dev/null
    echo "$status"
  fi
done

skip=0
for s in $SKIP;     do [ "$s" = "test_helper" ] || skip=$((skip+1)); done
for s in $ERR_SKIP; do skip=$((skip+1)); done

echo
echo "Elapsed: $(( $(date +%s) - SCRIPT_START ))s"
echo "$(uname -s) ($CONFIG): $pass passed, $fail failed, $skip skipped (platform-specific)."
if [ "$fail" -ne 0 ]; then
  echo "FAILED:$failed_names"
  exit 1
fi
echo "All runnable tests passed."
