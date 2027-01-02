#!/usr/bin/env bash
# End-to-end checks: runs the real binary on real jobs and asserts on what happened.
#
#   scripts/e2e.sh                 uses build/ and python3
#   PYTHON=/path/to/python scripts/e2e.sh   also runs the checks that need Python libraries:
#                                  NumPy, scikit-learn, XGBoost, Polars, PyTorch, LightGBM,
#                                  CatBoost, DuckDB and Numba, whichever that Python can import
#   PYTHON_TF=/path/to/python      a Python that can import TensorFlow (it pins its own NumPy,
#                                  so it usually lives in an environment of its own)
#   RSCRIPT= JULIA= JAVA= CARGO=   where to find R, Julia, a JVM and Cargo, if not on PATH
#   COREPILOT_TEST_BURN=FILE       another build of the synthetic workload (scripts/release.sh)
#   HWLOC_MACHINES=DIR             hwloc's saved machines (scripts/fetch_hwloc_machines.sh prints
#                                  the directory); default ~/.cache/corepilot-hwloc/...
#
# Exits non-zero if any check fails. Checks that need something this machine lacks (a
# library, Go, CMake, a systemd user session, an energy source, at least 4 CPUs) are
# reported as skipped.
set -u
cd "$(dirname "$0")/.."
B=${BUILD:-build}/corepilot
BURN=${COREPILOT_TEST_BURN:-${BUILD:-build}/burn}
PY=${PYTHON:-python3}
export PYTHON=$PY BURN
export COREPILOT_HOME=$(mktemp -d)
# With --pin auto, corepilot does not try pinning while other programs keep the CPUs busy.
# The checks below are about what it does on a quiet machine, whatever else is running
# here, so it is told that nothing is; the section on a busy machine says otherwise.
export COREPILOT_OTHER_LOAD=0
W=$(mktemp -d)   # scratch for job files and logs
trap 'rm -rf "$COREPILOT_HOME" "$W"' EXIT

pass=0; fail=0; skip=0
ok()   { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad()  { fail=$((fail + 1)); printf 'FAIL  %s\n' "$1"; [ -n "${2:-}" ] && printf '%s\n' "$2" | sed 's/^/        /' | head -12; }
skipped() { skip=$((skip + 1)); printf 'skip  %s (%s)\n' "$1" "$2"; }
# has NAME TEXT PATTERN: TEXT must contain the extended regex PATTERN.
has()  { if printf '%s' "$2" | grep -Eq -- "$3"; then ok "$1"; else bad "$1" "wanted /$3/ in:
$2"; fi; }
hasnt() { if printf '%s' "$2" | grep -Eq -- "$3"; then bad "$1" "did not want /$3/ in:
$2"; else ok "$1"; fi; }
is()   { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "got '$2', wanted '$3'"; fi; }

ncpu=$(nproc)
have_libs=0
$PY -c 'import numpy, sklearn, xgboost' 2>/dev/null && have_libs=1
can_import() { "$1" -c "import $2" 2>/dev/null; }
# job_file NAME COMMAND: a two-job file running COMMAND, at $W/NAME.json.
job_file() { printf '{"jobs": [{"cmd": "%s", "repeat": 2}]}\n' "$2" > "$W/$1.json"; }
# How many threads the jobs of these checks get: not as many as there are CPUs, which is
# what a runtime that heeds nothing would use.
T=3; [ "$ncpu" -lt 6 ] && T=2
# reported NAME PIN: what the two jobs of $W/NAME.json print at 2 jobs x $T threads.
reported() {
  rm -rf "$W/logs"
  $B sweep --jobs "$W/$1.json" --mode fixed --workers 2 --threads "$T" --pin "$2" --no-learn --log-dir "$W/logs" >/dev/null 2>&1
  cat "$W"/logs/job-*.log 2>/dev/null
}

# both NAME TEXT WORDS: TEXT must hold a report ("seed=...") of each of two jobs, with WORDS in it.
both() { if [ "$(printf '%s\n' "$2" | grep -c 'seed=')" = 2 ] && [ "$(printf '%s\n' "$2" | grep 'seed=' | grep -cF -- "$3")" = 2 ]
         then ok "$1"; else bad "$1" "wanted two reports with '$3' in:
$2"; fi; }

echo "== machine"
out=$($B info 2>&1); is "info exits 0" $? 0
has "info shows thread budgets" "$out" 'Budgets +[0-9]+ threads at once'
has "info shows candidate shapes" "$out" "Shapes +${ncpu}x1"
if [ "$ncpu" -ge 4 ]; then
  out=$(taskset -c 0-1 $B info 2>&1)
  has "a restricted affinity mask is respected" "$out" 'Usable +CPUs 0-1'
  has "shapes shrink to the allowed CPUs" "$out" 'Shapes +2x1'
else
  skipped "affinity mask" "fewer than 4 CPUs"
fi
if out=$(systemd-run --user --scope -q -p CPUQuota=200% "$PWD/$B" info 2>&1); then
  has "a cgroup CPU quota is read" "$out" 'allows 2\.00 CPUs'
  has "the quota caps the shapes" "$out" 'Shapes +2x1'
else
  skipped "cgroup CPU quota" "cannot start a systemd user scope here"
fi

echo "== detection"
out=$($B detect --jobs examples/omp_sweep.json 2>&1)
has "an OpenMP binary is recognised through sh -c and \${VAR:-default}" "$out" 'burn links libgomp'
out=$($B detect --jobs examples/python_sweep.json 2>&1)
has "plain Python is recognised" "$out" 'Python without a threaded library'
has "plain Python is only searched over job counts" "$out" "compare: ${ncpu}x1( [0-9]+x1)*\$"
out=$($B detect --jobs examples/xgb_sweep.json 2>&1)
has "XGBoost is recognised from the script's imports" "$out" 'xgb_fit.py imports xgboost'
out=$($B detect --jobs examples/sklearn_grid_sweep.json 2>&1)
has "joblib worker pools are recognised" "$out" 'passes a negative n_jobs'
cat > "$W/fixed.py" <<'EOF'
import xgboost
model = xgboost.XGBRegressor(nthread=8)
EOF
out=$($B detect -- $PY "$W/fixed.py" 2>&1)
has "a hard-coded thread count is warned about" "$out" 'warning: fixed.py hard-codes nthread=8'
out=$($B detect --shape 3x9 -- java -jar app.jar 2>&1)
has "JVM jobs get ActiveProcessorCount" "$out" 'JAVA_TOOL_OPTIONS=.*-XX:ActiveProcessorCount=9'
out=$($B detect --shape 2x2 -- $BURN 2>&1)
hasnt "JAVA_TOOL_OPTIONS is not set for other programs" "$out" 'JAVA_TOOL_OPTIONS'
out=$($B sweep --jobs examples/omp_sweep.json --app bogus 2>&1); is "an unknown --app is a usage error" $? 2

echo "== what a job really sees"
# Each job reports its thread variable, waiting policy and how many CPUs it may use.
# (nproc obeys OMP_NUM_THREADS itself, so the variable is removed for that one call.)
cat > "$W/see.json" <<'EOF'
{"name": "see", "jobs": [{"cmd": "echo \"$OMP_NUM_THREADS ${OMP_WAIT_POLICY:-default} $(env -u OMP_NUM_THREADS nproc) $COREPILOT_THREADS\"", "repeat": 8}]}
EOF
see() {  # see WORKERS THREADS PIN -> the distinct lines the jobs printed
  rm -rf "$W/logs"
  $B sweep --jobs "$W/see.json" --mode fixed --workers "$1" --threads "$2" --pin "$3" --no-learn \
     --log-dir "$W/logs" >/dev/null 2>&1
  cat "$W"/logs/job-*.log | sort -u | tr '\n' ';'
}
virt=$($B info | grep -c 'running under a hypervisor')
wait_bare=default; [ "$virt" -gt 0 ] && wait_bare=passive
if [ "$ncpu" -ge 4 ]; then
  is "2 jobs x 2 threads, pinned: 2 threads, confined to 2 CPUs" "$(see 2 2 on)" "2 $wait_bare 2 2;"
  is "pin off: same threads, all CPUs, passive waiting" "$(see 2 2 off)" "2 passive $ncpu 2;"
  is "a fixed sweep measures nothing, so auto does not pin" "$(see 2 2 auto)" "2 passive $ncpu 2;"
  rm -rf "$W/logs"
  out=$($B sweep --jobs "$W/see.json" --app tbb --mode fixed --workers 2 --threads 2 --no-learn --log-dir "$W/logs" 2>&1)
  is "but it does pin jobs that go by their CPUs alone (oneTBB)" "$(cat "$W"/logs/job-*.log | sort -u)" "2 $wait_bare 2 2"
  has "and says why" "$out" '^pinning: these jobs start a thread for every CPU they may use'
  rm -rf "$W/logs"
  $B sweep --jobs "$W/see.json" --app tbb --mode fixed --workers 2 --threads 2 --pin off --no-learn --log-dir "$W/logs" >/dev/null 2>&1
  is "unless told not to" "$(cat "$W"/logs/job-*.log | sort -u)" "2 passive $ncpu 2"
fi
is "oversubscribed: left unpinned, passive waiting" "$(see $ncpu $ncpu auto)" "$ncpu passive $ncpu $ncpu;"
cat > "$W/keep.json" <<'EOF'
{"env": {"OMP_WAIT_POLICY": "active"}, "jobs": [{"cmd": "echo $OMP_WAIT_POLICY", "repeat": 2}]}
EOF
rm -rf "$W/logs"; $B sweep --jobs "$W/keep.json" --mode fixed --workers 2 --threads 64 --no-learn --log-dir "$W/logs" >/dev/null 2>&1
is "a waiting policy from the job file is kept" "$(cat "$W"/logs/job-*.log | sort -u)" "active"
out=$($B run --threads 2 --no-learn --no-perf -- sh -c 'echo "saw $OMP_NUM_THREADS $(env -u OMP_NUM_THREADS nproc)"' 2>&1)
has "run sets the thread count and leaves the command on every CPU" "$out" "saw 2 $ncpu\$"
has "run says so" "$out" 'placement +not pinned: the kernel places the threads'
out=$($B run --threads 2 --pin on --no-learn --no-perf -- sh -c 'echo "saw $OMP_NUM_THREADS $(env -u OMP_NUM_THREADS nproc)"' 2>&1)
has "run --pin on confines it" "$out" 'saw 2 2$'
has "and reports the CPUs" "$out" 'placement +CPUs'

echo "== sweeps"
# At most four at once, so that 48 jobs are enough for a pinning check.
out=$($B sweep --jobs examples/omp_sweep.json --max-workers 4 --no-learn --log-dir none --report "$W/report.json" 2>&1); code=$?
is "adaptive sweep on the OpenMP workload exits 0" $code 0
has "it finishes every job" "$out" 'finished 48 of 48 jobs .*48 ok, 0 failed'
has "it reports the placement of the chosen shape" "$out" '^placement: '
has "it measures the chosen shape unpinned and pinned" "$out" '^pinning check at [0-9]+x[0-9]+: [0-9.]+ jobs/min pinned, [0-9.]+ unpinned: (the rest are pinned|jobs stay unpinned( \(pinned was faster once, but not twice\))?)$'
if printf '%s\n' "$out" | grep -q ': jobs stay unpinned'; then
  has "and when pinned did not win, the rest ran unpinned" "$out" '^placement: not pinned'
else
  hasnt "and when pinned won, the rest ran pinned" "$out" '^placement: not pinned'
fi
if python3 -c "
import json, sys
r = json.load(open('$W/report.json'))
assert r['runtimes'] == ['openmp'], r['runtimes']
assert len(r['jobs']) == 48 and all(j['ok'] for j in r['jobs'])
assert 'placement' in r['selected']
c = r['pin_check']
assert c['kept'] in ('pinned', 'unpinned') and c['jobs_each'] > 0 and c['pinned_jobs_per_s'] > 0, c
assert r['selected']['pinned'] == (c['kept'] == 'pinned'), (r['selected'], c)
assert sum(j['phase'] == 'unpinned' for j in r['jobs']) == c['jobs_each'], c
assert sum(j['phase'] == 'pinned' for j in r['jobs']) == c['jobs_each'], c
" 2>"$W/err"; then ok "the JSON report is valid and complete"; else bad "the JSON report is valid and complete" "$(cat "$W/err")"; fi
out=$($B sweep --jobs examples/omp_sweep.json --no-learn --log-dir none --pin on 2>&1)
hasnt "--pin on is not second-guessed" "$out" 'pinning check'
out=$($B sweep --jobs examples/omp_sweep.json --no-learn --log-dir none --pin off 2>&1)
hasnt "nor is --pin off" "$out" 'pinning check'
out=$($B sweep --jobs examples/omp_sweep.json --no-learn --log-dir none --mode fixed --workers 4 --threads 2 2>&1)
hasnt "a fixed sweep measures nothing" "$out" 'pinning check'
# Jobs whose speed depends on whether they are pinned, so that the right answer is known:
# each takes one time when it may use every CPU and another when it may not.
if [ "$ncpu" -ge 4 ]; then
  steered() {  # steered FREE PINNED: a sweep of jobs that take FREE seconds unpinned and PINNED seconds pinned
    printf '{"jobs": [{"cmd": "if [ $(env -u OMP_NUM_THREADS nproc) = %s ]; then echo free; sleep %s; else echo held; sleep %s; fi", "repeat": 48}]}\n' "$ncpu" "$1" "$2" > "$W/steered.json"
    rm -rf "$W/logs"
    $B sweep --jobs "$W/steered.json" --max-workers 4 --no-learn --log-dir "$W/logs" --report "$W/steered-report.json" 2>&1
  }
  ran_last() {  # how the jobs after the check ran: their phase is "run"
    python3 -c "
import json
r = json.load(open('$W/steered-report.json'))
last = [j['index'] for j in r['jobs'] if j['phase'] == 'run']
assert len(last) >= 8, len(last)
print(*sorted({open('$W/logs/job-%04d.log' % i).read().strip() for i in last}), r['selected']['pinned'], r['pin_check']['kept'])"
  }
  out=$(steered 0.3 0.1)
  has "jobs that are faster pinned: the check finds it" "$out" '^pinning check at .*: the rest are pinned$'
  is "and the rest run pinned" "$(ran_last)" "held True pinned"
  out=$(steered 0.1 0.2)
  has "jobs that are slower pinned: the check finds that too" "$out" '^pinning check at .*: jobs stay unpinned$'
  is "and the rest run unpinned" "$(ran_last)" "free False unpinned"
else
  skipped "what the pinning check decides" "fewer than 4 CPUs"
fi
out=$($B sweep --jobs examples/python_sweep.json --no-learn --log-dir none 2>&1); code=$?
is "plain-Python sweep exits 0" $code 0
hasnt "plain Python is never given more than one thread" "$out" '(explore|run) +.*[0-9]+x([2-9]|[1-9][0-9]) '
out=$($B sweep --jobs examples/cpu_sweep.json --name warm --log-dir none 2>&1)
out=$($B sweep --jobs examples/cpu_sweep.json --name warm --log-dir none 2>&1)
has "a second sweep of the same name starts from stored results" "$out" 'warm start from'
has "profiles lists what was learned" "$($B profiles 2>&1)" "sweep 'warm'"

if [ "$have_libs" = 1 ]; then
  echo "== real libraries"
  out=$($B sweep --jobs examples/xgb_sweep.json --no-learn --log-dir "$W/xgb" 2>&1); code=$?
  is "XGBoost sweep exits 0" $code 0
  has "XGBoost sweep finishes every job" "$out" 'finished 48 of 48 jobs .*48 ok, 0 failed'
  hasnt "every XGBoost job saw a thread count" "$(cat "$W"/xgb/job-*.log)" 'threads=default'
  cat > "$W/nested.py" <<'EOF'
import joblib
from joblib import Parallel, delayed
def info():
    import sklearn.ensemble
    from sklearn.utils._openmp_helpers import _openmp_effective_n_threads
    return _openmp_effective_n_threads()
threads = Parallel(n_jobs=-1)(delayed(info)() for _ in range(8))
print("workers x threads:", joblib.effective_n_jobs(-1), "x", max(threads))
EOF
  printf '{"jobs": [{"cmd": "%s %s", "repeat": 2}]}\n' "$PY" "$W/nested.py" > "$W/nested.json"
  if [ "$ncpu" -ge 8 ]; then
    for pin in on off; do
      rm -rf "$W/logs"
      $B sweep --jobs "$W/nested.json" --mode fixed --workers 2 --threads 4 --pin $pin --no-learn --log-dir "$W/logs" >/dev/null 2>&1
      is "joblib inside a 4-thread job (pin $pin): 4 workers x 1 thread" "$(cat "$W"/logs/job-*.log | sort -u)" "workers x threads: 4 x 1"
    done
  else
    skipped "joblib nesting" "fewer than 8 CPUs"
  fi
else
  skipped "real libraries" "numpy, scikit-learn and xgboost are not importable by $PY"
fi

echo "== more runtimes, each on the real thing"
# Every check runs with --pin off where it can, so the thread count the job reports comes
# from the variable CorePilot set and not from the CPUs it was confined to.
if [ "$ncpu" -lt 4 ]; then
  skipped "more runtimes" "fewer than 4 CPUs"
else
  if can_import "$PY" polars; then
    job_file polars "$PY examples/python/polars_agg.py --rows 200000"
    has "Polars is recognised" "$($B detect --jobs "$W/polars.json" 2>&1)" 'imports polars'
    both "Polars sizes its pool from POLARS_MAX_THREADS" "$(reported polars off)" "threads=$T "
  else skipped "Polars" "not importable by $PY"; fi
  # busy_at_most N: both jobs on stdin must report busy= (cores kept busy), neither above N.
  busy_at_most() { awk -v max="$1" -F'busy=' '/busy=/{n++; split($2, a, " "); if (a[1] > max) bad=1} END{exit !(n == 2 && !bad)}'; }
  if can_import "$PY" lightgbm; then
    job_file lgbm "$PY examples/python/lgbm_fit.py --rows 60000 --rounds 40"
    has "LightGBM is recognised" "$($B detect --jobs "$W/lgbm.json" 2>&1)" 'imports lightgbm'
    out=$(reported lgbm off)
    if printf '%s\n' "$out" | busy_at_most "$T.4"; then ok "LightGBM keeps to OMP_NUM_THREADS"
    else bad "LightGBM keeps to OMP_NUM_THREADS" "$out"; fi
  else skipped "LightGBM" "not importable by $PY"; fi
  if can_import "$PY" numba; then
    job_file numba "$PY examples/python/numba_prange.py --paths 20000"
    has "Numba is recognised" "$($B detect --jobs "$W/numba.json" 2>&1)" 'imports numba'
    both "Numba sizes its pool from NUMBA_NUM_THREADS" "$(reported numba off)" "threads=$T "
  else skipped "Numba" "not importable by $PY"; fi
  if can_import "$PY" duckdb; then
    job_file duckdb "$PY examples/python/duckdb_agg.py --rows 500000"
    has "DuckDB is recognised, with a warning that it reads no variable" "$($B detect --jobs "$W/duckdb.json" 2>&1)" 'DuckDB has no thread variable'
    out=$(reported duckdb off)
    both "a DuckDB script that reads COREPILOT_THREADS gets its thread count" "$out" "threads=$T "
    if printf '%s\n' "$out" | busy_at_most "$T.4"; then ok "and DuckDB keeps to it"
    else bad "and DuckDB keeps to it" "$out"; fi
  else skipped "DuckDB" "not importable by $PY"; fi
  if can_import "$PY" catboost; then
    job_file catboost "$PY examples/python/catboost_fit.py --rows 20000 --rounds 60"
    has "CatBoost is recognised, with a warning that it reads no variable" "$($B detect --jobs "$W/catboost.json" 2>&1)" 'CatBoost sizes its thread pool'
    out=$(reported catboost off)
    both "a CatBoost script that reads COREPILOT_THREADS gets its thread count" "$out" "threads=$T "
    if printf '%s\n' "$out" | busy_at_most "$T.4"; then ok "and CatBoost keeps to it"
    else bad "and CatBoost keeps to it" "$out"; fi
  else skipped "CatBoost" "not importable by $PY"; fi
  if can_import "$PY" torch; then
    job_file torch "$PY examples/python/torch_train.py --steps 2"
    has "PyTorch is recognised" "$($B detect --jobs "$W/torch.json" 2>&1)" 'imports torch'
    both "PyTorch sizes its intra-op pool from OMP_NUM_THREADS" "$(reported torch off)" "threads=$T "
    both "a confined PyTorch job also sizes its inter-op pool to its CPUs" "$(reported torch on)" "interop=$T "
  else skipped "PyTorch" "not importable by $PY"; fi
  PYTF=${PYTHON_TF:-$PY}
  if can_import "$PYTF" tensorflow; then
    job_file tf "$PYTF examples/python/tf_matmul.py --steps 40"
    has "TensorFlow is recognised" "$($B detect --jobs "$W/tf.json" 2>&1)" 'imports tensorflow'
    out=$(reported tf off)
    # The script prints how many cores it kept busy; that cannot pass the threads it was given.
    if printf '%s\n' "$out" | awk -v max="$T.4" -F'busy=' '/busy=/{n++; split($2, a, " "); if (a[1] > max) bad=1} END{exit !(n == 2 && !bad)}'; then
      ok "TensorFlow keeps to TF_NUM_INTRAOP_THREADS"
    else bad "TensorFlow keeps to TF_NUM_INTRAOP_THREADS" "$out"; fi
  else skipped "TensorFlow" "not importable by $PYTF (set PYTHON_TF)"; fi
  if command -v go >/dev/null && go build -o "$W/goprimes" examples/go/primes.go 2>/dev/null; then
    job_file go "$W/goprimes --limit 200000"
    has "a Go binary is recognised" "$($B detect --jobs "$W/go.json" 2>&1)" 'is a Go binary'
    both "Go takes GOMAXPROCS from the variable" "$(reported go off)" "gomaxprocs=$T numcpu=$ncpu"
  else skipped "Go" "no Go toolchain"; fi
  if command -v cmake >/dev/null && cmake -S examples/cmake -B "$W/cb" >/dev/null 2>&1; then
    out=$($B run --threads 4 --no-learn --no-perf -- cmake --build "$W/cb" 2>&1)
    has "a CMake build is recognised" "$out" 'workload: CMake build'
    # Eight one-second steps: about 2 s at four at a time, 8 s one at a time.
    secs=$(printf '%s\n' "$out" | awk '/^elapsed/{sub("s", "", $2); print int($2)}')
    [ "${secs:-99}" -le 4 ] && ok "cmake --build runs 4 steps at a time" || bad "cmake --build runs 4 steps at a time" "$out"
  else skipped "CMake" "cmake is not installed"; fi

  RS=${RSCRIPT:-Rscript}
  if "$RS" -e 'library(data.table)' >/dev/null 2>&1; then
    job_file r "$RS examples/r/dt_agg.R {index} 100000"
    has "R is recognised" "$($B detect --jobs "$W/r.json" 2>&1)" 'Rscript runs R'
    out=$(reported r off)
    both "data.table and the parallel package take the thread count" "$out" "dt_threads=$T mc_cores=$T "
    if printf '%s\n' "$out" | awk -v max="$T.4" -F'blas_busy=' '/blas_busy=/{n++; split($2, a, " "); if (a[1] > max) bad=1} END{exit !(n == 2 && !bad)}'; then
      ok "R's BLAS keeps to the thread count"
    else bad "R's BLAS keeps to the thread count" "$out"; fi
  else skipped "R" "no Rscript with data.table (set RSCRIPT)"; fi
  JL=${JULIA:-julia}
  if "$JL" --version >/dev/null 2>&1; then
    job_file julia "$JL examples/julia/threads.jl {index} 100000"
    has "Julia is recognised" "$($B detect --jobs "$W/julia.json" 2>&1)" 'runs julia'
    both "Julia takes its threads and its BLAS threads from the variables" "$(reported julia off)" "threads=$T blas=$T "
  else skipped "Julia" "no julia (set JULIA)"; fi
  JV=${JAVA:-java}
  if "$JV" -version >/dev/null 2>&1; then
    job_file java "$JV examples/java/Primes.java {index} 100000"
    has "a JVM command is recognised" "$($B detect --jobs "$W/java.json" 2>&1)" 'runs on the JVM'
    # The common pool keeps one processor for the thread that submits work.
    both "the JVM sees as many processors as it has threads" "$(reported java off)" "processors=$T pool=$((T - 1)) "
  else skipped "JVM" "no java (set JAVA)"; fi
  CG=${CARGO:-cargo}
  if "$CG" --version >/dev/null 2>&1 &&
     PATH="$(dirname "$(command -v "$CG")"):$PATH" "$CG" build --release --quiet --manifest-path examples/rust/Cargo.toml --target-dir "$W/rust" 2>/dev/null; then
    job_file rust "$W/rust/release/rayon_demo {index} 100000"
    both "Rayon takes its pool size from RAYON_NUM_THREADS" "$(reported rust off)" "rayon=$T cpus=$ncpu"
    has "a cargo build is recognised and given its job count" "$($B detect --shape "2x$T" -- "$CG" build 2>&1)" "CARGO_BUILD_JOBS=$T"
  else skipped "Rust" "no cargo, or the Rayon example did not build (set CARGO)"; fi
fi

echo "== a machine described by saved files"
R="$W/laptop"
python3 tools/sysroot_from_windows.py tests/machines/core-ultra-7-258v.windows.txt "$R"
out=$(COREPILOT_SYSROOT=$R $B info 2>&1)
has "a hybrid CPU's two kinds of core are told apart" "$out" '4 performance \+ 4 efficiency'
has "efficiency cores without an L3 form their own cache domain" "$out" '2 cache domains'
has "caches that differ between core types are listed apart" "$out" 'L2 +4 MiB x1 +shared by 4 CPUs'
out=$(COREPILOT_SYSROOT=$R $B detect --shape 2x4 -- $BURN 2>&1)
has "two 4-thread jobs: one on the performance cores" "$out" 'job slot 0: CPUs 0-3$'
has "and one on the efficiency cores" "$out" 'job slot 1: CPUs 4-7$'
out=$(COREPILOT_SYSROOT=$R $B detect --shape 4x1 -- $BURN 2>&1)
has "four 1-thread jobs stay on the performance cores" "$out" 'performance cores only'
COREPILOT_SYSROOT=$R $B run -- true >/dev/null 2>&1; is "jobs cannot be run on a described machine" $? 2

echo "== real machines saved by the hwloc project"
HW=${HWLOC_MACHINES:-$HOME/.cache/corepilot-hwloc/repo/tests/hwloc/linux}
if [ -f "$HW/16em64t-4s2c2t.tar.bz2" ]; then
  out=$(python3 -I scripts/check_machines.py "$HW" --corepilot "$B" 2>&1)
  if [ $? -eq 0 ]; then ok "hardware discovery matches hwloc's: $(printf '%s\n' "$out" | tail -1)"
  else bad "hardware discovery matches hwloc's on its saved machines" "$(printf '%s\n' "$out" | grep -v '^ok ')"; fi
  # Unpacks one machine and prints where its sys/ and proc/ are.
  machine() {
    mkdir -p "$W/hw/$1" && tar -xjf "$HW/$1.tar.bz2" -C "$W/hw/$1" --no-same-owner &&
      dirname "$(find "$W/hw/$1" -maxdepth 2 -type d -name sys | head -1)"
  }
  placed() { COREPILOT_SYSROOT=$R $B detect --shape "$1" -- $BURN 2>&1; }

  R=$(machine 32intel64-2p8co2t+8ve)   # two Xeon sockets, 8 cores each, two threads a core
  has "two sockets with SMT: a 16-thread job gets every thread of one socket" "$(placed 2x16)" 'job slot 0: CPUs 0-7,16-23$'
  has "and an 8-thread job one thread on each of its cores" "$(placed 2x8)" 'job slot 1: CPUs 8-15$'
  R=$(machine 16em64t-4s2c2t)          # four old Xeons, CPU numbers interleaved, sets given as masks
  has "interleaved CPU numbers: a 2-thread job gets two cores of one socket" "$(placed 4x2)" 'job slot 0: CPUs 0,4$'
  has "and a 4-thread job that socket's four hardware threads" "$(placed 4x4)" 'job slot 0: CPUs 0,4,8,12$'
  R=$(machine 20em64t-hybrid-1p6c2t+2ca4co1t)   # Core i7-1370P: 6 performance cores with SMT, 8 efficiency
  has "a real hybrid CPU: six jobs stay on the performance cores" "$(placed 6x1)" 'performance cores only'
  out=$(placed 4x4)
  has "cores that must carry two threads are shared out between jobs" "$out" 'job slot 0: CPUs 0-1,4,6$'
  has "and a job on efficiency cores gets one module of four" "$out" 'job slot 2: CPUs 12-15$'
  R=$(machine 256ppc-8n8s4t)           # POWER, 64 cores of four threads, no cache shared between cores
  has "cores that share no cache are grouped by NUMA node" "$(COREPILOT_SYSROOT=$R $B info 2>&1)" 'grouped by NUMA node: 8 groups'
  has "so eight jobs get a node each" "$(placed 8x1)" 'job slot 1: CPUs 32$'
  R=$(machine 64amd64-4s2n4ca2co)      # Opteron 6276: pairs of cores share a floating-point unit
  has "one thread per pair of cores that share a floating-point unit" "$(placed 8x4)" 'job slot 0: CPUs 0,2,4,6$'
  R=$(machine nvidiagpunumanodes)      # POWER9 with GPUs: two nodes with CPUs, six with GPU memory only
  has "nodes without CPUs are counted and left alone" "$(COREPILOT_SYSROOT=$R $B info 2>&1)" '6 more nodes with memory and no CPUs'
  has "a second job goes to the other NUMA node" "$(placed 2x1)" 'job slot 1: CPUs 88$'
  R=$(machine 16amd64-8n2c-cpusets)    # saved from inside a cpuset that leaves out 6 of the 16 CPUs
  has "a saved machine keeps the cpuset it was saved in" "$(COREPILOT_SYSROOT=$R $B info 2>&1)" 'as allowed by cpuset /dummy, with memory from NUMA nodes 1-4$'
  has "and jobs are planned on the CPUs it allows, leftover cores last" "$(placed 5x2)" 'job slot 4: CPUs 5-6$'
  R=$(machine 32amd64-4s2n4c-cgroup2)  # saved from a batch job's cgroup v2: 6 of 32 CPUs
  has "a cpuset of cgroup v2 is read too" "$(COREPILOT_SYSROOT=$R $B info 2>&1)" 'as allowed by cpuset /uid_2008/job_15389/step_0'
  R=$(machine nvidia-dgx-gb10)         # ARM with two kinds of core whose capacities vary within a kind
  has "ARM cores of one kind with slightly different capacities stay one kind" "$(COREPILOT_SYSROOT=$R $B info 2>&1)" 'hybrid: 10 performance . 10 efficiency, detected from cpu_capacity'
else
  skipped "real machines saved by hwloc" "fetch them with scripts/fetch_hwloc_machines.sh"
fi

echo "== energy"
out=$($B info 2>&1)
has "info says whether energy can be measured" "$out" '^Energy +(CPU packages|whole machine|not measured)'
if printf '%s' "$out" | grep -Eq '^Energy +(CPU packages|whole machine)'; then
  # 75 seconds: long enough for a battery gauge that refreshes every half minute.
  printf '{"jobs": [{"cmd": "%s --mode cpu --work 100000", "repeat": 2}]}\n' "$BURN" > "$W/long-burn.json"
  out=$($B sweep --jobs "$W/long-burn.json" --mode fixed --workers 2 --timeout 75 --no-learn --log-dir none --report "$W/energy.json" 2>&1)
  has "a sweep reports the energy it used" "$out" '^energy: [0-9.]+ k?J, [0-9.]+ W average'
  if python3 -c "
import json
e = json.load(open('$W/energy.json'))['energy']
assert e['joules'] > 0 and 1 < e['watts'] < 500, e
" 2>"$W/err"; then ok "the JSON report carries the energy"; else bad "the JSON report carries the energy" "$(cat "$W/err")"; fi
else
  skipped "energy of a sweep" "no readable energy counters, and not running on battery"
fi

echo "== performance counters"
info=$($B info 2>&1)
has "info says whether counters can be read" "$info" '^Perf +hardware counters: (available|unavailable - .+)'
# counted WORK THREADS: the instructions a run of burn is said to take, as a plain number.
counted() { $B run --threads "$2" --no-learn -- "$BURN" --work "$1" 2>&1 | awk '/^instructions /{gsub(",", "", $2); print $2}'; }
# about A B FACTOR: whether B is FACTOR times A, to a tenth.
about() { awk -v a="${1:-0}" -v b="${2:-0}" -v f="$3" 'BEGIN{exit !(a > 0 && b > 0.9 * f * a && b < 1.1 * f * a)}'; }
if printf '%s' "$info" | grep -Eq '^ +software counters: available' &&
   [ "$(cat /proc/sys/kernel/perf_event_paranoid)" -le 1 ]; then
  has "a run counts its moves between CPUs" "$($B run --threads 2 --no-learn -- "$BURN" --work 4 2>&1)" '^cpu migrations +[0-9,]+$'
else
  skipped "software counters of the kernel" "kernel.perf_event_paranoid is above 1, or there are none"
fi
if printf '%s' "$info" | grep -Eq '^Perf +hardware counters: available'; then
  once=$(counted 8 1); twice=$(counted 16 1); shared=$(counted 8 2)
  if about "$once" "$twice" 2; then ok "twice the work takes twice the instructions"
  else bad "twice the work takes twice the instructions" "$once and $twice"; fi
  if about "$once" "$shared" 1; then ok "two threads sharing the work are both counted"
  else bad "two threads sharing the work are both counted" "$once alone, $shared together"; fi
  out=$($B run --threads 1 --no-learn -- "$BURN" --work 8 2>&1)
  if printf '%s\n' "$out" | awk '/^IPC /{seen = $2 > 0.1 && $2 < 10} END{exit !seen}'; then ok "instructions per cycle are plausible"
  else bad "instructions per cycle are plausible" "$out"; fi
  hasnt "--no-perf counts nothing" "$($B run --threads 1 --no-learn --no-perf -- "$BURN" --work 1 2>&1)" '^instructions '
  printf '{"jobs": [{"cmd": "%s --work 4", "repeat": 4}]}\n' "$BURN" > "$W/counted.json"
  has "a sweep shows them too" "$($B sweep --jobs "$W/counted.json" --mode fixed --workers 2 --no-learn --log-dir none 2>&1)" '^ +run .* IPC [0-9.]+'
else
  skipped "hardware counters" "$(printf '%s\n' "$info" | sed -n 's/^Perf *hardware counters: unavailable - //p' | cut -c1-90)"
fi

echo "== shapes that cannot catch up"
if [ "$ncpu" -ge 4 ]; then
  # Nine tenths of each job stay on one thread, so one job alone on every thread is far
  # from fast enough for one job at a time to match many at once, on two cores already.
  printf '{"jobs": [{"cmd": "%s --mode cpu --work 15 --serial 0.9", "repeat": 48}]}\n' "$BURN" > "$W/serial.json"
  out=$($B sweep --jobs "$W/serial.json" --no-learn --log-dir none 2>&1); code=$?
  is "a sweep of mostly serial jobs exits 0" $code 0
  has "a shape that could not catch up is skipped without being measured" "$out" ' 0 jobs .* skipped: at most [0-9.]+ jobs/min'
  has "and the sweep says so" "$out" '^skipped shapes were not measured'
  has "every job still runs" "$out" 'finished 48 of 48 jobs .*48 ok, 0 failed'
  out=$($B sweep --jobs "$W/serial.json" --no-learn --log-dir none --no-predict 2>&1)
  hasnt "--no-predict measures every shape" "$out" 'skipped: at most'
  hasnt "and leaves none unmeasured" "$out" ' 0 jobs '
else
  skipped "shapes that cannot catch up" "fewer than 4 CPUs"
fi

echo "== memory pressure"
# The kernel's pressure files, played by a directory of our own: a loop reports tasks
# stalled on memory three quarters of the time, as too many jobs at once would cause.
P="$W/psi"; mkdir -p "$P"
for f in cpu io memory; do echo "some avg10=0.00 avg60=0.00 avg300=0.00 total=0" > "$P/$f"; done
has "info shows the pressure readings" "$(COREPILOT_PRESSURE_DIR=$P $B info 2>&1)" '^Pressure +in the last 10 s some task waited for a CPU 0\.0% of the time, for memory 0\.0%, for disk 0\.0%'
has "info says so when the kernel has none" "$(COREPILOT_PRESSURE_DIR=$W/absent $B info 2>&1)" '^Pressure +not reported by this kernel'
printf '{"jobs": [{"cmd": "sleep 1.5", "repeat": 16}]}\n' > "$W/slow.json"
pump() {
  t=0
  while :; do
    t=$((t + 150000))
    printf 'some avg10=75.00 avg60=0.00 avg300=0.00 total=%s\n' "$t" > "$P/memory.new" && mv "$P/memory.new" "$P/memory"
    sleep 0.2
  done
}
pump & pump_pid=$!
out=$(COREPILOT_PRESSURE_DIR=$P $B sweep --jobs "$W/slow.json" --mode fixed --workers 4 --threads 1 --no-learn --log-dir none --report "$W/psi.json" 2>&1); code=$?
is "a sweep under memory pressure exits 0" $code 0
has "it runs fewer jobs at once" "$out" '^memory pressure: some task was stalled waiting for memory up to [0-9]+% of the time; jobs at once lowered from 4 to [123], pausing running jobs [0-9]+ times? until there was room '
has "and still finishes every job" "$out" 'finished 16 of 16 jobs .*16 ok, 0 failed'
has "the sweep reports the pressure it saw" "$out" '^pressure: some task waited for a CPU 0% of the time, for memory [0-9]+%, for disk 0%'
if python3 -c "
import json
r = json.load(open('$W/psi.json'))
assert r['pressure']['memory'] > 0.2 and r['pressure']['cpu'] == 0 and r['pressure']['io'] == 0, r['pressure']
" 2>"$W/err"; then ok "and so does the JSON report"; else bad "and so does the JSON report" "$(cat "$W/err")"; fi
out=$(COREPILOT_PRESSURE_DIR=$P $B sweep --jobs "$W/slow.json" --mode fixed --workers 4 --threads 1 --no-learn --log-dir none --no-pressure 2>&1)
hasnt "--no-pressure keeps the jobs at once" "$out" '^memory pressure:'
kill $pump_pid 2>/dev/null; wait $pump_pid 2>/dev/null
out=$(COREPILOT_PRESSURE_DIR=$P $B sweep --jobs "$W/slow.json" --mode fixed --workers 4 --threads 1 --no-learn --log-dir none 2>&1)
hasnt "without stalls nothing is lowered" "$out" '^memory pressure:'

echo "== jobs that would not all fit in memory"
# A systemd scope with a soft memory limit of 400 MB, of which jobs of 150 MB fit two at
# a time. Only that scope could run short, and with two at a time it does not.
if out=$(systemd-run --user --scope -q -p MemoryHigh=400M -p MemoryMax=2G "$PWD/$B" info 2>&1); then
  has "a soft cgroup memory limit is read" "$out" 'limits memory to 400 MiB, [0-9.]+ MiB of it free'
  printf '{"name": "big-jobs", "jobs": [{"cmd": "%s --mode mem --work 2 --mem-mb 150", "repeat": 48}]}\n' "$PWD/$BURN" > "$W/big.json"
  out=$(systemd-run --user --scope -q -p MemoryHigh=400M -p MemoryMax=2G "$PWD/$B" sweep --jobs "$W/big.json" --log-dir none 2>&1); code=$?
  is "a sweep of jobs too big to run eight at once exits 0" $code 0
  if [ "$ncpu" -ge 4 ]; then
    has "shapes that would not fit are dropped once a job's size is known" "$out" 'dropped: needs more than 85% of the [0-9.]+ MiB that was free, at [0-9.]+ MiB per job'
    has "and a shape that fits is chosen" "$out" '^selected [12]x[0-9]+:'
  fi
  hasnt "so nothing is stalled waiting for memory" "$out" '^memory pressure:'
  has "and every job runs" "$out" 'finished 48 of 48 jobs .*48 ok, 0 failed'
  if [ "$ncpu" -ge 4 ]; then
    # The very first job, on which the size of all is judged at first, is the only big one.
    printf '{"jobs": [{"cmd": "%s --mode mem --work 2 --mem-mb 300"}, {"cmd": "%s --work 6 --serial 0.6", "repeat": 63}]}\n' "$PWD/$BURN" "$PWD/$BURN" > "$W/bigfirst.json"
    out=$(systemd-run --user --scope -q -p MemoryHigh=400M -p MemoryMax=2G "$PWD/$B" sweep --jobs "$W/bigfirst.json" --no-learn --log-dir none 2>&1)
    has "shapes dropped because of a big first job come back" "$out" '^memory: a typical job now used [0-9.]+ MiB: shapes with up to [0-9]+ jobs at once are back in the running'
    has "and one that runs several at once is chosen" "$out" '^selected ([2-9]|[1-9][0-9]+)x[0-9]+:'
    has "and every job of it runs" "$out" 'finished 64 of 64 jobs .*64 ok, 0 failed'
  fi
  # The same sweep again, told to run eight at once: it remembers how big its jobs were.
  out=$(systemd-run --user --scope -q -p MemoryHigh=400M -p MemoryMax=2G "$PWD/$B" sweep --jobs "$W/big.json" --mode fixed --workers 8 --threads 1 --no-learn --log-dir none 2>&1)
  has "a sweep that comes back remembers the size of its jobs" "$out" "^memory: a typical job of this sweep used [0-9.]+ MiB the last time and [0-9.]+ MiB is free: 2 jobs at once would fit"
  has "and starts no more at once than fit" "$out" '^memory: a typical job used [0-9.]+ MiB, .* as few as 2 jobs at once'
  hasnt "so it is not stalled either" "$out" '^memory pressure:'
  has "and runs every job" "$out" 'finished 48 of 48 jobs .*48 ok, 0 failed'
  # One job of 300 MB among small ones: it does not set how many of them run at once, and
  # what is remembered is the size of the many.
  printf '{"name": "one-huge", "jobs": [{"cmd": "%s --mode mem --work 2 --mem-mb 20", "repeat": 4}, {"cmd": "%s --mode mem --work 2 --mem-mb 300"}, {"cmd": "%s --mode mem --work 2 --mem-mb 20", "repeat": 19}]}\n' "$PWD/$BURN" "$PWD/$BURN" "$PWD/$BURN" > "$W/onehuge.json"
  for time in first second; do
    out=$(systemd-run --user --scope -q -p MemoryHigh=400M -p MemoryMax=2G "$PWD/$B" sweep --jobs "$W/onehuge.json" --mode fixed --workers 8 --threads 1 --log-dir none 2>&1)
    has "one huge job among small ones, $time time: every job runs" "$out" 'finished 24 of 24 jobs .*24 ok, 0 failed'
    hasnt "and it does not set how many fit" "$out" '^memory: .*jobs? at once would fit'
  done
else
  skipped "jobs that would not all fit in memory" "cannot start a systemd user scope here"
fi

echo "== a machine busy with other work"
if [ "$ncpu" -ge 4 ]; then
  half=$((ncpu / 2))
  everywhere=$(grep Cpus_allowed_list /proc/self/status | cut -f2)
  # The jobs stay a moment, so that both run at the same time and each has a place of its
  # own: where a job's memory is measured, the second starts once the first has shown its
  # size, and a job that was over at once would be gone by then.
  job_file where 'grep Cpus_allowed_list /proc/self/status | cut -f2; sleep 1.5'
  where() {  # where LOAD [OPTIONS]: a 2-job sweep told that LOAD CPUs are in use by others
    rm -rf "$W/logs"
    COREPILOT_OTHER_LOAD=$1 $B sweep --jobs "$W/where.json" --mode fixed --workers 2 --threads 1 --no-learn \
      --log-dir "$W/logs" "${@:2}" 2>&1
  }
  # Enough quick jobs for a pinning check.
  printf '{"jobs": [{"cmd": "grep Cpus_allowed_list /proc/self/status | cut -f2; sleep 0.1", "repeat": 48}]}\n' > "$W/many.json"
  many() {  # many LOAD: an adaptive sweep of them, told the same
    rm -rf "$W/logs"
    COREPILOT_OTHER_LOAD=$1 $B sweep --jobs "$W/many.json" --max-workers 4 --no-learn --log-dir "$W/logs" 2>&1
  }
  out=$(many $half)
  has "with half the CPUs in use by others, auto does not pin" "$out" "^not pinning: other programs are using about $half\.0 of $ncpu CPUs"
  hasnt "nor try it" "$out" 'pinning check'
  is "and the jobs may run on any CPU" "$(sort -u "$W"/logs/job-*.log)" "$everywhere"
  out=$(where $half --pin on)
  hasnt "--pin on pins anyway" "$out" 'not pinning'
  is "each job to a CPU of its own" "$(sort -u "$W"/logs/job-*.log | wc -l)" 2
  out=$(many 0.3)
  hasnt "a little background use does not stop pinning" "$out" 'not pinning'
  has "from being tried" "$out" '^pinning check at '
  out=$(where $half --app tbb)
  has "jobs that go by their CPUs alone are left unpinned there too" "$out" '^not pinning: other programs are using about'
  is "and may run on any CPU" "$(sort -u "$W"/logs/job-*.log)" "$everywhere"
  out=$(COREPILOT_OTHER_LOAD=$half $B sweep --jobs "$W/where.json" --dry-run 2>&1)
  has "a dry run says so without changing the plan" "$out" '^note: other programs are using about .* would not pin its jobs'
  out=$(COREPILOT_OTHER_LOAD=$half $B run --threads 2 --app tbb --no-learn -- grep Cpus_allowed_list /proc/self/status 2>&1)
  has "run leaves such a command unpinned too" "$out" 'not pinned: other programs are using about'
  has "and it may run on any CPU" "$out" "Cpus_allowed_list:[[:space:]]+$everywhere\$"
  # Measured, not told: busy loops on half the CPUs.
  OMP_NUM_THREADS=$half $BURN --mode cpu --work 100000000 >/dev/null 2>&1 &
  busy=$!
  sleep 1
  out=$(env -u COREPILOT_OTHER_LOAD $B info 2>&1)
  swept=$(rm -rf "$W/logs"; env -u COREPILOT_OTHER_LOAD $B sweep --jobs "$W/where.json" --max-workers 2 --no-learn --log-dir "$W/logs" 2>&1)
  kill $busy 2>/dev/null; wait $busy 2>/dev/null
  has "info measures what other programs are using" "$out" '^Load +other programs are using about [0-9.]+ of [0-9]+ CPUs: with --pin auto, jobs are not tried pinned'
  used=$(printf '%s\n' "$out" | sed -n 's/^Load  *other programs are using about \([0-9]*\)\..*/\1/p')
  if [ "${used:-0}" -ge $((half - 1)) ]; then ok "and finds the $half busy loops (about $used CPUs in use)"
  else bad "and finds the $half busy loops" "$(printf '%s\n' "$out" | grep '^Load')"; fi
  has "a sweep started beside them does not pin" "$swept" '^not pinning: other programs are using about'
else
  skipped "busy machine" "fewer than 4 CPUs"
fi

echo "== failures, timeouts, interrupts"
# A folder that cannot be made, for root either: its parent is a file.
touch "$W/a-file"
out=$(COREPILOT_HOME=$W/a-file/x $B sweep --jobs examples/omp_sweep.json --log-dir none 2>&1); is "a sweep that cannot keep what it learns exits 0" $? 0
has "and runs every job" "$out" '^finished 48 of 48 jobs .*\(48 ok, 0 failed\)'
is "and says so once" "$(printf '%s\n' "$out" | grep -c 'cannot write profile store')" 1
out=$(COREPILOT_HOME=$W/a-file/x $B run --threads 1 -- sh -c 'exit 0' 2>&1); is "a command run that way keeps its own exit code" $? 0
printf '{"jobs": [{"cmd": "exit 3", "repeat": 40}]}\n' > "$W/broken.json"
out=$($B sweep --jobs "$W/broken.json" --no-learn --log-dir none 2>&1); code=$?
is "a sweep whose jobs all fail exits 1" $code 1
has "and stops instead of running all 40" "$out" 'no job has succeeded'
printf '{"jobs": ["true", "exit 7", "true", "true"]}\n' > "$W/mixed.json"
out=$($B sweep --jobs "$W/mixed.json" --mode fixed --workers 2 --no-learn --log-dir none 2>&1); code=$?
is "one failing job among good ones: exit 1" $code 1
has "and the failed job is named" "$out" 'failed jobs: 1'
printf '{"jobs": [{"cmd": "sleep 30", "repeat": 2}]}\n' > "$W/slow.json"
start=$(date +%s)
out=$($B sweep --jobs "$W/slow.json" --mode fixed --workers 2 --timeout 1 --no-learn --log-dir none 2>&1); code=$?
is "jobs over --timeout are killed and counted as failed" $code 1
[ $(( $(date +%s) - start )) -le 8 ] && ok "the timeout takes effect within seconds" || bad "the timeout takes effect within seconds"
printf '{"jobs": [{"cmd": "sleep 0.5; sleep 300 & wait", "repeat": 16}]}\n' > "$W/long.json"
$B sweep --jobs "$W/long.json" --mode fixed --workers 4 --no-learn --log-dir none >/dev/null 2>&1 &
pid=$!; sleep 2; kill -INT $pid; wait $pid; code=$?
is "Ctrl-C ends the sweep with exit code 130" $code 130
sleep 0.5
is "no job process survives the interrupt" "$(pgrep -fc 'sleep 300')" 0
out=$($B sweep --jobs /nonexistent.json 2>&1); is "a missing job file is a usage error" $? 2
out=$($B run --threads 1 --no-learn --no-perf -- sh -c 'exit 5' 2>&1); is "run passes the command's exit code through" $? 5

echo "== control groups of the sweep's own"
if systemd-run --user --scope -q -p Delegate=yes true 2>/dev/null; then
  printf '{"jobs": [{"cmd": "true", "repeat": 4}]}\n' > "$W/quick.json"
  # A sweep moves itself into a scope only from a login session. Started from anything else,
  # such as a service, it stays where it was put; the checks below then start it in one.
  own=
  out=$($B sweep --jobs "$W/quick.json" --mode fixed --workers 2 --no-learn --log-dir none 2>&1); code=$?
  if $B info 2>&1 | grep -q '^Cgroups *not used by sweeps here'; then
    hasnt "a sweep that is not in a login session stays where it is" "$out" '^control groups:'
    skipped "a sweep that moves itself into a scope" "these tests were not started from a login session of a user who lingers"
    own="systemd-run --user --scope -q -p Delegate=yes"
  else
    is "a sweep that moves itself into a scope still exits 0" $code 0
    has "and gives its jobs control groups of their own" "$out" '^control groups: each job runs in a group of its own'
    has "info says what a sweep would do" "$($B info 2>&1)" '^Cgroups +a sweep (starts itself inside a systemd scope and )?gives each job a control group of its own'
  fi
  out=$($B sweep --jobs "$W/quick.json" --mode fixed --workers 2 --no-learn --log-dir none --no-cgroup 2>&1)
  hasnt "--no-cgroup keeps things as they were" "$out" '^control groups:'
  out=$($B sweep --jobs "$W/quick.json" --mode fixed --workers 2 --dry-run 2>&1)
  hasnt "a dry run starts no scope" "$out" '^control groups:'
  # In a group someone set limits on, and did not hand over, it stays put.
  out=$(systemd-run --user --scope -q -p CPUQuota=200% "$PWD/$B" sweep --jobs "$W/quick.json" --no-learn --log-dir none 2>&1)
  hasnt "it does not leave a group that has limits set on it" "$out" '^control groups:'
  [ "$ncpu" -ge 4 ] && has "so the limits still hold" "$out" 'cgroup quota: 2\.00 CPUs'
  # In a group that was handed over, limits and all, it divides that one.
  out=$(systemd-run --user --scope -q -p Delegate=yes -p CPUQuota=200% "$PWD/$B" sweep --jobs "$W/quick.json" --no-learn --log-dir none 2>&1)
  has "in a delegated group with limits it makes its groups inside" "$out" '^control groups:'
  [ "$ncpu" -ge 4 ] && has "and the limits hold there too" "$out" 'cgroup quota: 2\.00 CPUs'

  # A job that starts a process outside its process group, then outstays its timeout.
  printf '{"jobs": ["setsid sleep 31415 & sleep 31415"]}\n' > "$W/escape.json"
  $own $B sweep --jobs "$W/escape.json" --mode fixed --workers 1 --timeout 1 --no-learn --log-dir none >/dev/null 2>&1
  sleep 0.5
  is "a timed-out job takes along what had left its process group" "$(pgrep -fc 'sleep 31415')" 0
  $B sweep --jobs "$W/escape.json" --mode fixed --workers 1 --timeout 1 --no-learn --log-dir none --no-cgroup >/dev/null 2>&1
  sleep 0.5
  left=$(pgrep -f 'sleep 31415')
  if [ -n "$left" ]; then ok "which signals alone do not reach (--no-cgroup)"; kill $left 2>/dev/null
  else bad "which signals alone do not reach (--no-cgroup)" "nothing was left behind"; fi

  # corepilot itself killed outright, with no chance to clean up.
  printf '{"jobs": [{"cmd": "setsid sleep 27182 & sleep 27182", "repeat": 2}]}\n' > "$W/orphan.json"
  $own $B sweep --jobs "$W/orphan.json" --mode fixed --workers 2 --no-learn --log-dir none >/dev/null 2>&1 &
  pid=$!; sleep 2; kill -KILL $pid; wait $pid 2>/dev/null
  sleep 1
  is "if corepilot is killed outright, nothing its jobs started survives" "$(pgrep -fc 'sleep 27182')" 0
  left=$(pgrep -f 'sleep 27182'); [ -n "$left" ] && kill $left 2>/dev/null

  # A limit on each job's memory: the job that needs more is stopped, the others run.
  printf '{"jobs": ["%s --mode mem --work 2 --mem-mb 200", "true", "true", "true"]}\n' "$BURN" > "$W/greedy.json"
  out=$($own $B sweep --jobs "$W/greedy.json" --mode fixed --workers 2 --job-memory 64M --no-learn --log-dir none --report "$W/greedy-report.json" 2>&1); code=$?
  is "a job that needs more than --job-memory fails the sweep" $code 1
  has "the limit is announced" "$out" '^memory limit: a job that needs more than 64(\.0)? MiB is stopped'
  has "the job is named, with the reason" "$out" '1 of them needed more than the 64(\.0)? MiB a job may use \(--job-memory\) and was stopped: 0$'
  has "and the other jobs run" "$out" 'finished 4 of 4 jobs .*3 ok, 1 failed'
  if python3 -c "
import json
jobs = {j['index']: j for j in json.load(open('$W/greedy-report.json'))['jobs']}
assert jobs[0].get('over_memory') is True and not jobs[0]['ok'], jobs[0]
assert all(jobs[i]['ok'] and 'over_memory' not in jobs[i] for i in (1, 2, 3)), jobs
" 2>"$W/err"; then ok "the JSON report marks it"; else bad "the JSON report marks it" "$(cat "$W/err")"; fi
  out=$($own $B sweep --jobs "$W/greedy.json" --mode fixed --workers 2 --job-memory 1G --no-learn --log-dir none 2>&1); code=$?
  is "under a limit that is high enough every job runs" $code 0
  out=$($B sweep --jobs "$W/greedy.json" --job-memory 64M --no-cgroup --no-learn --log-dir none 2>&1); code=$?
  is "--job-memory with --no-cgroup is a usage error" $code 2
  has "which says why" "$out" 'cannot be used with --no-cgroup'
  out=$($B sweep --jobs "$W/greedy.json" --job-memory lots --no-learn --log-dir none 2>&1); code=$?
  is "a size without a number is a usage error" $code 2

  # A first-time sweep at a fixed shape, short of memory: one job is started and measured
  # before the rest, so no more run at once than fit and nothing is pushed out to swap.
  printf '{"name": "blind-jobs-%s", "jobs": [{"cmd": "%s --mode mem --work 2 --mem-mb 150", "repeat": 16}]}\n' "$$" "$BURN" > "$W/blind.json"
  out=$(systemd-run --user --scope -q -p Delegate=yes -p MemoryHigh=400M -p MemoryMax=2G "$PWD/$B" sweep --jobs "$W/blind.json" --mode fixed --workers 8 --threads 1 --no-learn --log-dir none 2>&1); code=$?
  is "a first-time sweep of jobs too big to run eight at once exits 0" $code 0
  has "one job is measured before the rest, and no more run at once than fit" "$out" '^memory: a typical job used [0-9.]+ MiB, the largest [0-9.]+ MiB, and [0-9.]+ MiB was free when the sweep started: as few as 2 jobs at once'
  hasnt "so the kernel never reports them short of memory" "$out" '^memory pressure:'
  has "and every job runs" "$out" 'finished 16 of 16 jobs .*16 ok, 0 failed'
  # The same where the jobs have no groups: their memory is read from /proc.
  out=$(systemd-run --user --scope -q -p MemoryHigh=400M -p MemoryMax=2G "$PWD/$B" sweep --jobs "$W/blind.json" --mode fixed --workers 8 --threads 1 --no-learn --log-dir none 2>&1); code=$?
  is "without control groups it exits 0 too" $code 0
  hasnt "really without them" "$out" '^control groups:'
  has "there too one job is measured before the rest" "$out" '^memory: a typical job used [0-9.]+ MiB, .* as few as 2 jobs at once'
  hasnt "and the kernel never reports them short of memory" "$out" '^memory pressure:'
  has "and there too every job runs" "$out" 'finished 16 of 16 jobs .*16 ok, 0 failed'

  out=$(systemd-run --user --scope -q -p Delegate=yes "$PWD/${BUILD:-build}/unit_tests" cgroup 2>&1)
  has "the unit tests of this pass inside a delegated group" "$out" '[0-9]+ tests, [0-9]+ checks, 0 failed'
  hasnt "and really ran there" "$out" 'nothing checked'
else
  skipped "control groups" "cannot start a delegated systemd user scope here"
fi

echo
echo "$pass passed, $fail failed, $skip skipped"
[ "$fail" -eq 0 ]
