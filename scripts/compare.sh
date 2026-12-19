#!/usr/bin/env bash
# Compare sweep strategies on one job file, fairly: every strategy runs REPS times, in a
# fresh random order each round, so thermal drift and background load hit them all alike.
#
#   scripts/compare.sh JOBS.json REPS STRATEGY...
#
# A strategy is "adaptive" (cold start every time), "grid", or a fixed shape such as 8x1
# (8 concurrent jobs, 1 thread each). Example:
#
#   scripts/compare.sh examples/omp_sweep.json 3 adaptive 8x1 8x8
#
# Nothing is written to your profile store.
set -euo pipefail

if [ $# -lt 3 ]; then
  sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'
  exit 2
fi

jobs=$1
reps=$2
shift 2
strategies=("$@")
corepilot=${COREPILOT:-build/corepilot}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export COREPILOT_HOME=$work/store

for rep in $(seq 1 "$reps"); do
  for s in $(printf '%s\n' "${strategies[@]}" | shuf); do
    case $s in
      adaptive | grid) args=(--mode "$s" --explore) ;;
      *x*) args=(--mode fixed --workers "${s%x*}" --threads "${s#*x}") ;;
      *) echo "unknown strategy '$s'" >&2; exit 2 ;;
    esac
    report=$work/report.json
    "$corepilot" sweep --jobs "$jobs" "${args[@]}" --no-learn --log-dir none --report "$report" >"$work/out.txt" 2>&1 || {
      cat "$work/out.txt" >&2
      exit 1
    }
    python3 - "$report" "$s" "$rep" >>"$work/results.tsv" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
ok = sum(1 for j in r["jobs"] if j["ok"])
sel = r["selected"]
print(f'{sys.argv[2]}\t{sys.argv[3]}\t{r["wall_s"]:.3f}\t{ok}\t{sel["workers"]}x{sel["threads"]}')
PY
    tail -n 1 "$work/results.tsv" | awk -F'\t' '{printf "round %s  %-9s %8.2fs  %s jobs ok  ran at %s\n", $2, $1, $3, $4, $5}'
  done
done

echo
python3 - "$work/results.tsv" <<'PY'
import statistics, sys
rows = [l.rstrip("\n").split("\t") for l in open(sys.argv[1])]
names = []
for r in rows:
    if r[0] not in names:
        names.append(r[0])
best = min(statistics.median(float(r[2]) for r in rows if r[0] == n) for n in names)
print(f'{"strategy":<10} {"median":>9} {"min":>9} {"max":>9}   vs fastest   shapes chosen')
for n in names:
    walls = [float(r[2]) for r in rows if r[0] == n]
    med = statistics.median(walls)
    chosen = sorted({r[4] for r in rows if r[0] == n})
    print(f'{n:<10} {med:>8.2f}s {min(walls):>8.2f}s {max(walls):>8.2f}s   {med / best:>9.2f}x   {" ".join(chosen)}')
PY
