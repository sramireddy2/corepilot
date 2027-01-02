#!/bin/bash
# Runs the real corepilot binary on emulated machines with hardware this one may not have:
# two sockets with SMT and two NUMA nodes, one socket with SMT, four sockets.
#
#   scripts/vm_test.sh [-v] [MACHINE...]        machines: smt2s smt1s four
#
# Each machine is a Linux kernel booted in QEMU with a small memory-only system holding
# build/corepilot, build/burn and a shell. Inside it, tests/vm/guest.sh has corepilot plan
# and run jobs; each job reports the CPUs the kernel confines it to and the CPUs its
# threads are on, and this script checks them against the plan. It also checks a cpuset
# and a CPU quota set up in the guest's own cgroups, which needs root and so cannot be
# done outside it.
#
# This shows that placement works on such layouts with a live kernel. It says nothing
# about speed: the CPUs are emulated in software. A machine takes two to ten minutes.
#
#   QEMU=...     qemu-system-x86_64 (default: on PATH, else the copy unpacked in
#                ~/.cache/corepilot-qemu/root)
#   KERNEL=...   a bzImage with a serial console and initramfs support built in
#                (default: WSL's own kernel where there is one, else /boot/vmlinuz-$(uname -r))
#   VM_TCG_THREADS=multi|single
#                how QEMU emulates the CPUs (default: multi, then single if the guest
#                kernel crashes; see boot below)
#   -v           print everything the guest prints
cd "$(dirname "$0")/.." || exit 1
verbose=0
[ "$1" = "-v" ] && { verbose=1; shift; }
machines=${*:-smt2s smt1s four}

Q=$HOME/.cache/corepilot-qemu
libs=
if [ -z "$QEMU" ]; then
  QEMU=$(command -v qemu-system-x86_64)
  if [ -z "$QEMU" ] && [ -x "$Q/root/usr/bin/qemu-system-x86_64" ]; then
    QEMU=$Q/root/usr/bin/qemu-system-x86_64
    libs=$Q/root/usr/lib/x86_64-linux-gnu
    export QEMU_MODULE_DIR=$libs/qemu   # this build loads its emulator as a module
    data="-L $Q/root/usr/share/qemu -L $Q/root/usr/share/seabios"
  fi
fi
[ -n "$QEMU" ] || { echo "no qemu-system-x86_64 found; set QEMU"; exit 2; }
if [ -z "$KERNEL" ]; then
  for k in "/mnt/c/Program Files/WSL/tools/kernel" "/boot/vmlinuz-$(uname -r)"; do
    [ -r "$k" ] && { KERNEL=$k; break; }
  done
fi
[ -r "$KERNEL" ] || { echo "no readable kernel image found; set KERNEL"; exit 2; }
B=${BUILD:-build}
[ -x "$B/corepilot" ] && [ -x "$B/burn" ] || { echo "build first: make"; exit 2; }

W=$(mktemp -d) || exit 2
trap 'rm -rf "$W"' EXIT
cp "$KERNEL" "$W/kernel"

# The guest's files: the binaries, the shared libraries they load, and the test script.
S=$W/root
mkdir -p "$S"/{bin,proc,sys,tmp,dev}
put() {  # put PROGRAM [NAME]: copy it to /bin with what it links
  local source=$1 name=${2:-$(basename "$1")}
  cp -L "$source" "$S/bin/$name" || exit 2
  ldd "$source" 2>/dev/null | awk '$3 ~ /^\// {print $3} $1 ~ /^\// {print $1}' | while read -r lib; do
    mkdir -p "$S$(dirname "$lib")"
    [ -e "$S$lib" ] || cp -L "$lib" "$S$lib"
  done
}
put "$B/corepilot"
put "$B/burn"
put "$(command -v bash)"
ln -s bash "$S/bin/sh"
for tool in cat grep cut sort uniq sleep head tail tr sed ls wc mkdir rm taskset; do put "$(command -v $tool)"; done
cp tests/vm/guest.sh "$S/guest.sh"
gcc -static -O2 -Wall -o "$S/init" tests/vm/init.c || exit 2
python3 -I tests/vm/mkcpio.py "$S" "$W/initramfs.gz" || exit 2

failed=0
ok() { echo "ok    $1"; }
bad() { echo "FAIL  $1"; failed=$((failed + 1)); }
has() { if grep -qE -- "$2" "$out"; then ok "$1"; else bad "$1 (wanted /$2/)"; fi; }
hasnt() { if grep -qE -- "$2" "$out"; then bad "$1 (found /$2/)"; else ok "$1"; fi; }

boot() {  # boot NAME SHAPES QEMU-OPTIONS...: leaves the guest's output in $out
  local name=$1 shapes=$2
  shift 2
  out=$W/$name.out
  local status threads
  # QEMU emulates the CPUs in software, one host thread per CPU. A guest kernel that
  # patches its own code while other CPUs run it (it does when performance counters are
  # first opened) can crash under that, and now and then QEMU crashes itself; both are
  # the emulator's doing. Such a machine is booted again with all CPUs emulated on one
  # thread, which is several times slower.
  for threads in ${VM_TCG_THREADS:-multi single}; do
    LD_LIBRARY_PATH=$libs timeout 1500 "$QEMU" $data -machine pc -accel tcg,thread=$threads -cpu Haswell-noTSX -m 1024 "$@" \
      -kernel "$W/kernel" -initrd "$W/initramfs.gz" -append "console=ttyS0 panic=-1 loglevel=3 cp.shapes=$shapes" \
      -nodefaults -display none -serial stdio -no-reboot < /dev/null > "$out" 2> "$W/$name.err"
    status=$?
    tr -d '\r' < "$out" > "$out.clean" && mv "$out.clean" "$out"
    if grep -q 'Kernel panic' "$out"; then
      echo "      the guest kernel crashed under $threads-threaded emulation: $(grep -m1 -oE '(int3|BUG|Oops|general protection)[^[]*' "$out")"
    elif [ $status -eq 134 ] || [ $status -eq 139 ]; then
      echo "      QEMU itself crashed under $threads-threaded emulation (exit $status)"
    else
      break
    fi
  done
  [ $verbose = 1 ] && { cat "$W/$name.err"; sed 's/^/    /' "$out"; }
  if grep -q '^=== done' "$out"; then ok "$name: booted, and the guest's tests ran to the end"
  else
    bad "$name: the guest did not finish (qemu exit $status)"
    tail -15 "$out" | sed 's/^/        /'; tail -5 "$W/$name.err" | sed 's/^/        /'
    return 1
  fi
  for shape in ${shapes//,/ }; do has "$name: $shape jobs are confined to the CPUs planned for them" "^PINNED-AS-PLANNED $shape: "; done
}

common() {  # checks that hold on every machine
  hasnt "$1: every sweep ran its jobs" '^sweep exit [1-9]'
  hasnt "$1: no job was confined to other CPUs than planned" '^PIN-MISMATCH'
  hasnt "$1: no thread ran outside its job's CPUs" 'outside=[1-9]'
  has "$1: the adaptive sweep finishes" '^adaptive exit 0$'
  has "$1: run --pin on confines a 2-thread command to 2 CPUs and tells it so" '^run allowed=[0-9]+[-,][0-9]+ omp=2$'
  has "$1: run alone leaves it on every CPU" '^run-auto allowed=0-(7|15) omp=2$'
  has "$1: a restricted affinity mask is respected" '^Usable +CPUs 2-5$'
  has "$1: a CPU quota set in the guest's cgroup is found" '^ +cgroup /box allows 2.00 CPUs of time'
  has "$1: a quiet machine is measured as quiet" '^quiet Load +other programs are using about 0\.[0-9] of [0-9]+ CPUs: with --pin auto, jobs are also tried pinned'
  has "$1: busy loops on half the CPUs are measured" '^busy Load +other programs are using about [0-9.]+ of [0-9]+ CPUs: with --pin auto, jobs are not tried pinned'
  has "$1: a sweep started beside them does not pin its jobs" '^not pinning: other programs are using about'
  has "$1: which may then run on every CPU" '^auto busy-job allowed=0-(7|15)$'
  hasnt "$1: none of them confined" '^auto busy-job allowed=[0-9]+$'
  has "$1: --pin on still pins each to a CPU" '^pin-on busy-job allowed=[0-9]+$'
  has "$1: inside a cpuset, jobs are placed on its CPUs" '^PINNED-AS-PLANNED 2x1: [2-5] [2-5] $'
}

for machine in $machines; do
  echo "== $machine"
  case $machine in
    smt2s)  # two sockets, four cores each, two threads a core, a NUMA node per socket
      boot smt2s 2x8,2x4,4x2,8x1 -smp 16,sockets=2,cores=4,threads=2 \
        -object memory-backend-ram,id=m0,size=512M -object memory-backend-ram,id=m1,size=512M \
        -numa node,nodeid=0,cpus=0-7,memdev=m0 -numa node,nodeid=1,cpus=8-15,memdev=m1 && {
        has "smt2s: 8 cores with two threads each are found" '^Cores +8 physical, 16 logical \(SMT on\)'
        has "smt2s: in two packages" '"packages": 2,'
        has "smt2s: each with an L3 of its own" 'L3 +16 MiB x2 +shared by 8 CPUs'
        has "smt2s: and a NUMA node of its own" '^NUMA +node 0: CPUs 0-7 .*; node 1: CPUs 8-15 '
        has "smt2s: an 8-thread job gets every thread of one socket" '^PINNED-AS-PLANNED 2x8: 0-7 8-15 $'
        has "smt2s: a 4-thread job one thread on each core of a socket" '^PINNED-AS-PLANNED 2x4: 0,2,4,6 8,10,12,14 $'
        common smt2s
      }
      ;;
    smt1s)  # one socket, four cores, two threads a core
      boot smt1s 4x1,2x4,4x2,2x2 -smp 8,sockets=1,cores=4,threads=2 && {
        has "smt1s: 4 cores with two threads each are found" '^Cores +4 physical, 8 logical \(SMT on\)'
        has "smt1s: four 1-thread jobs get a core each" '^PINNED-AS-PLANNED 4x1: 0 2 4 6 $'
        has "smt1s: two 2-thread jobs get two cores each, not one core's two threads" '^PINNED-AS-PLANNED 2x2: 0,2 4,6 $'
        common smt1s
      }
      ;;
    four)   # four sockets of two cores, a NUMA node each
      boot four 4x2,2x4,4x1,8x1 -smp 8,sockets=4,cores=2,threads=1 \
        -object memory-backend-ram,id=m0,size=256M -object memory-backend-ram,id=m1,size=256M \
        -object memory-backend-ram,id=m2,size=256M -object memory-backend-ram,id=m3,size=256M \
        -numa node,nodeid=0,cpus=0-1,memdev=m0 -numa node,nodeid=1,cpus=2-3,memdev=m1 \
        -numa node,nodeid=2,cpus=4-5,memdev=m2 -numa node,nodeid=3,cpus=6-7,memdev=m3 && {
        has "four: 8 cores without SMT are found" '^Cores +8 physical, 8 logical \(SMT off\)'
        has "four: in four packages" '"packages": 4,'
        has "four: 2-thread jobs get a socket each" '^PINNED-AS-PLANNED 4x2: 0-1 2-3 4-5 6-7 $'
        has "four: four 1-thread jobs go to four sockets" '^PINNED-AS-PLANNED 4x1: 0 2 4 6 $'
        common four
      }
      ;;
    *) echo "unknown machine '$machine' (smt2s, smt1s, four)"; exit 2 ;;
  esac
done
echo
echo "$failed failed"
[ "$failed" -eq 0 ]
