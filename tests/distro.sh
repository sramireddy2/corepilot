#!/bin/sh
# Runs inside a container of some Linux distribution: does the release work there as it is?
# /release is the unpacked archive, read-only. Only sh, cat, cp, grep and nproc are used, which
# even the smallest of them have. scripts/distro_test.sh starts it.
set -u
failed=0
check() {  # check NAME TEXT PATTERN
  if printf '%s\n' "$2" | grep -qE -- "$3"; then echo "ok    $1"
  else echo "FAIL  $1: wanted /$3/ in:"; printf '%s\n' "$2"; failed=1; fi
}

cp -r /release /tmp/release && cd /tmp/release || exit 1
out=$(./corepilot --version 2>&1);                 check "it starts" "$out" '^corepilot [0-9]'
out=$(./corepilot info 2>&1; echo "exit $?");      check "info works" "$out" '^exit 0$'
check "info finds the CPUs" "$out" '^Usable +CPUs [0-9]'
[ -z "${QUOTA:-}" ] || check "info reads the container's CPU quota" "$out" "allows $QUOTA"

out=$(./corepilot sweep --jobs try.json 2>&1; echo "exit $?")
check "the example sweep finishes" "$out" '^finished 48 of 48 jobs .*\(48 ok, 0 failed\)'
check "and exits 0" "$out" '^exit 0$'
if [ -w "${HOME:-/}" ]; then
  out=$(./corepilot profiles 2>&1);                check "what it learned is kept" "$out" '[0-9]x[0-9]'
else
  check "it says that what it learned is not kept" "$out" 'cannot write profile store'
fi

./corepilot sweep --jobs try.json --mode fixed --workers 2 --threads 2 --no-learn --log-dir /tmp/logs > /tmp/fixed 2>&1
out=$(cat /tmp/logs/job-*.log 2>&1)
if [ "$(printf '%s\n' "$out" | grep -c 'threads=2 ')" = 48 ]; then echo "ok    each job gets the threads it was given"
else echo "FAIL  each job gets the threads it was given:"; cat /tmp/fixed; printf '%s\n' "$out"; failed=1; fi

out=$(./corepilot run --no-learn -- ./burn --mode cpu --work 1 2>&1; echo "exit $?")
check "a single command runs" "$out" '^exit 0$'
exit $failed
