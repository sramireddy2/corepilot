#!/bin/bash
# Runs inside the emulated test machine, as root, with the real corepilot binary (see
# scripts/vm_test.sh, which reads what this prints). The kernel command line names the
# shapes to try: cp.shapes=2x8,4x2
shapes=$(tr ' ' '\n' < /proc/cmdline | sed -n 's/^cp.shapes=//p' | tr ',' ' ')
# With --pin auto corepilot does not try pinning while other programs keep the CPUs busy.
# The sections below are about a quiet machine, so it is told this one is; "quiet" and
# "busy" further down let it measure.
export COREPILOT_OTHER_LOAD=0

# A job that says where the kernel lets it run and where its threads really are.
cat > /tmp/where.sh <<'EOF'
expand() {  # 0-2,8 -> 0 1 2 8
  local out= part i
  IFS=, read -ra parts <<< "$1"
  for part in "${parts[@]}"; do
    if [[ $part == *-* ]]; then for ((i = ${part%-*}; i <= ${part#*-}; i++)); do out+="$i "; done
    else out+="$part "; fi
  done
  echo $out
}
burn --mode cpu --work "$1" & pid=$!
sleep "$2"
allowed=$(grep Cpus_allowed_list /proc/$pid/status | cut -f2)
threads=$(ls /proc/$pid/task | wc -l)
on=$(for t in /proc/$pid/task/*; do sed 's/.*) //' $t/stat | cut -d' ' -f37; done | sort -n | uniq)
outside=0
for c in $on; do case " $(expand "$allowed") " in *" $c "*) ;; *) outside=$((outside + 1)) ;; esac; done
echo "job allowed=$allowed omp=$OMP_NUM_THREADS threads=$threads on=$(echo $on | tr ' ' ',') distinct=$(echo $on | wc -w) outside=$outside"
wait $pid
EOF

fixed() {  # fixed WORKERSxTHREADS [extra corepilot options]: plan it, run it pinned, compare
  local shape=$1 workers=${1%x*} threads=${1#*x}
  shift
  echo "{\"name\": \"vm\", \"jobs\": [{\"cmd\": \"sh /tmp/where.sh 6 1\", \"repeat\": $((workers * 2))}]}" > /tmp/jobs.json
  rm -rf /tmp/logs
  corepilot detect --shape "$shape" --jobs /tmp/jobs.json | grep -E 'placement|job slot' | sed 's/^ *//'
  corepilot sweep --jobs /tmp/jobs.json --mode fixed --workers "$workers" --threads "$threads" --pin on --no-learn --log-dir /tmp/logs "$@" > /tmp/sweep.out 2>&1
  echo "sweep exit $?"
  grep -hE '^job ' /tmp/logs/*.log | sort | uniq -c | sed 's/^ *//'
  planned=$(corepilot detect --shape "$shape" --jobs /tmp/jobs.json | sed -n 's/.*job slot [0-9]*: CPUs //p' | sort | tr '\n' ' ')
  actual=$(sed -n 's/^job allowed=\([^ ]*\) .*/\1/p' /tmp/logs/*.log | sort -u | tr '\n' ' ')
  if [ -n "$planned" ] && [ "$planned" = "$actual" ]; then echo "PINNED-AS-PLANNED $shape: $actual"
  else echo "PIN-MISMATCH $shape: planned [$planned] actual [$actual]"; tail -5 /tmp/sweep.out; fi
}

echo "=== info"
corepilot info
echo "=== json"
corepilot info --json
for shape in $shapes; do
  echo "=== shape $shape"
  fixed "$shape"
done

echo "=== adaptive"
echo '{"name": "vm-adaptive", "jobs": [{"cmd": "burn --mode omp --work 2", "repeat": 32}]}' > /tmp/adaptive.json
corepilot sweep --jobs /tmp/adaptive.json --no-learn --log-dir none 2>&1 | tail -12
echo "adaptive exit ${PIPESTATUS[0]}"

echo "=== run"
corepilot run --threads 2 --pin on --no-learn -- sh -c 'echo "run allowed=$(grep Cpus_allowed_list /proc/self/status | cut -f2) omp=$OMP_NUM_THREADS"' 2>&1 | grep -E "^run allowed"
corepilot run --threads 2 --no-learn -- sh -c 'echo "run-auto allowed=$(grep Cpus_allowed_list /proc/self/status | cut -f2) omp=$OMP_NUM_THREADS"' 2>&1 | grep -E "^run-auto allowed"

echo "=== affinity"
taskset -c 2-5 corepilot info | grep -E '^Usable'

# A cpuset and a CPU quota made by the kernel itself, which needs root: CPUs 2-5, and
# the CPU time of two CPUs.
echo "=== cgroup"
echo "+cpuset +cpu" > /sys/fs/cgroup/cgroup.subtree_control
mkdir /sys/fs/cgroup/box
echo 2-5 > /sys/fs/cgroup/box/cpuset.cpus
echo "200000 100000" > /sys/fs/cgroup/box/cpu.max
(
  echo $BASHPID > /sys/fs/cgroup/box/cgroup.procs
  corepilot info | grep -iE '^Usable|quota|cgroup|^Budgets|threads at once'
  fixed 2x2
  fixed 2x1
)

# What corepilot measures of other programs' use of the CPUs: nothing running, then busy
# loops on half the CPUs.
echo "=== quiet"
sleep 3
(unset COREPILOT_OTHER_LOAD; corepilot info | grep -E '^Load' | sed 's/^/quiet /')
echo "=== busy"
half=$(($(grep -c '^processor' /proc/cpuinfo) / 2))
OMP_NUM_THREADS=$half burn --mode cpu --work 100000000 > /dev/null 2>&1 &
busy=$!
sleep 3
echo '{"name": "vm-busy", "jobs": [{"cmd": "echo busy-job allowed=$(grep Cpus_allowed_list /proc/self/status | cut -f2)", "repeat": 4}]}' > /tmp/busy.json
(
  unset COREPILOT_OTHER_LOAD
  corepilot info | grep -E '^Load' | sed 's/^/busy /'
  corepilot sweep --jobs /tmp/busy.json --max-workers 2 --no-learn --log-dir /tmp/busy-auto 2>&1 | grep -E '^not pinning|^placement'
  sort /tmp/busy-auto/*.log | uniq -c | sed 's/^ *[0-9]* /auto /'
  corepilot sweep --jobs /tmp/busy.json --mode fixed --workers 2 --threads 1 --no-learn --pin on --log-dir /tmp/busy-on 2>&1 | grep -E '^not pinning|^placement' | sed 's/^/pin-on /'
  sort /tmp/busy-on/*.log | uniq -c | sed 's/^ *[0-9]* /pin-on /'
)
kill $busy; wait $busy 2> /dev/null
echo "=== done"
