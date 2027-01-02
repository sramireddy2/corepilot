# CorePilot

A hardware-aware workload runner for Linux. Give it one command or a list of independent
jobs; it measures how they behave on this machine and settles on how many to run at once
and how many threads each should get.

```bash
corepilot info                                   # what the machine looks like
corepilot run -- python backtest.py              # one command, measured, thread count learned
corepilot sweep --jobs experiments.json          # many jobs, at the best measured shape
corepilot detect --jobs experiments.json         # what the jobs are, and what would be set for them
corepilot profiles                               # what has been learned so far
```

## Why

Run 16 experiments at once on a 16-CPU machine, let each start its default 16 threads, and
256 threads fight over 16 CPUs. Libraries built on OpenMP or BLAS make it worse than it
sounds, because threads waiting at a barrier spin instead of sleeping. The right shape
(how many jobs at once, how many threads each) depends on the workload and the machine,
so CorePilot measures it on the real jobs instead of guessing.

## Quick start

You need Linux, or WSL2 on Windows.

**Without building it:** on an ordinary 64-bit PC (x86-64), download the archive from
[the latest release](https://github.com/sramireddy2/corepilot/releases/latest), then:

```bash
tar -xzf corepilot-*-linux-x86_64.tar.gz
cd corepilot-*-linux-x86_64
./corepilot sweep --jobs try.json                          # 48 small jobs that come with it
mkdir -p ~/.local/bin && cp corepilot ~/.local/bin/        # to call it from anywhere
```

It is one file that needs Linux 5.3 or newer and no other package. Go on with step 3; if
`corepilot` is not found there, open a new terminal or log in again.

**1. Or build it.** You need g++ 13 or newer and make; on Ubuntu 24.04:
`sudo apt install git g++ make`. This takes about a minute.

```bash
git clone https://github.com/sramireddy2/corepilot.git
cd corepilot
make -j"$(nproc)"
```

**2. Try it** on 48 small jobs that come with it:

```bash
build/corepilot sweep --jobs examples/omp_sweep.json
```

It tries a few shapes on the first jobs, then runs the rest at the fastest. A shape is
written `jobs at once x threads each`. Shortened, from a laptop with 8 CPUs:

```
  explore r1     1x8     1 jobs     1.08s      55.5 jobs/min
  explore r1     8x1     8 jobs     1.20s     399.5 jobs/min
  ...
selected 8x1: 8 concurrent jobs, 1 thread each
finished 48 of 48 jobs in 8.74s (48 ok, 0 failed)
```

**3. Describe your own jobs** in a file, say `jobs.json`. This one runs `train.py` 40 times;
`{index}` becomes 0, 1, 2 and so on:

```json
{
  "name": "my-training",
  "jobs": [{"cmd": "python3 train.py --seed {index}", "repeat": 40}]
}
```

If the jobs differ in other ways, list the commands: `"jobs": ["python3 train.py --lr 0.1",
"python3 train.py --lr 0.2"]`.

**4. Check, then run.** The first line is for those who built it: given in the `corepilot`
folder, it lets you call it from anywhere for as long as this terminal is open. Then go to
the folder your commands expect to run in:

```bash
export PATH="$PWD/build:$PATH"
cd /path/to/your/project
corepilot detect --jobs jobs.json     # runs nothing: what your jobs are, what would be set
corepilot sweep --jobs jobs.json      # runs them all
```

Each job's output is in `corepilot-logs/`, one file per job. The next sweep with the same
`name` starts from what this one learned.

**Good to know**

- The jobs must not depend on each other: they run in any number at once.
- It pays off with many jobs that use several threads each, such as NumPy, XGBoost or
  scikit-learn. For a handful of jobs, or jobs that only wait, there is little to gain.
- It sets the thread count through environment variables. If your program takes it as an
  argument instead, write `{threads}` in the command: `--nthread {threads}`.
- If you know the shape you want, `--mode fixed --workers 8 --threads 1` skips the search.
- For a single command, `corepilot run -- python3 train.py` finds a good thread count over
  the first few runs and remembers it.
- If you can edit the script and it already runs its jobs in parallel, you may not need
  CorePilot: see [When you do not need it](#when-you-do-not-need-it).

## When you do not need it

A Python script that starts its own pool of workers, about one for each CPU, usually needs
one thing: a single library thread in each worker. That is a small change, made once:

```python
from multiprocessing import Pool
from threadpoolctl import threadpool_limits    # comes with scikit-learn

def one_thread():
    threadpool_limits(1)

if __name__ == "__main__":
    with Pool(8, initializer=one_thread) as pool:
        ...
```

Import NumPy, scikit-learn and the like at the top of the script: the limit only reaches
libraries that are loaded when it is set.

If you would rather not edit it, `OMP_NUM_THREADS=1 python3 simulate.py` does the same for
most libraries built on OpenMP or OpenBLAS.

On a real simulation (24 data sets, scikit-learn models fitted to each, a pool of 6), one
thread each took 58 s under WSL2, where the script as it was had not finished after 445 s.
CorePilot, running the same 24 as separate jobs, took 57 and 65 s: no better than the small
change. On Windows itself the change saved much less, 103 s against 126 s. The results were
the same to the last digit ([details](docs/measurements.md#a-simulation-with-its-own-pool)).

CorePilot is for the rest: programs you cannot or do not want to change, jobs that are
separate commands, jobs that may not all fit in memory, and cases where one thread each is
not clearly right, such as a few large jobs on many cores.

## Build

Linux only. Needs g++ 13 or newer (C++20) and make. No other dependencies.

```bash
make            # builds build/corepilot, build/burn (synthetic workload), build/unit_tests
make check      # runs the unit tests
make demo       # a small adaptive sweep with the synthetic workload
```

`make release` builds the archive of a release in `dist/`, with programs linked statically, so
that they do not depend on the distribution's libraries; see the top of `scripts/release.sh` for how to test
those. It needs Debian's or Ubuntu's licence files, which go into the archive.

On Windows, build and run inside WSL2. If the source folder is synced (OneDrive, Dropbox),
keep build output out of it: `make BUILD=$HOME/.cache/corepilot-build`.

## Commands

### `corepilot info`

Prints the CPU model, physical and logical core counts, SMT, performance and efficiency
cores when they can be told apart, the cache hierarchy and what shares it, cache domains
and NUMA nodes when there is more than one, memory, cgroup CPU and memory limits, whether
hardware counters work, whether energy can be measured and from what, the kernel's
pressure readings, whether a sweep would get control groups of its own, the thread budgets
the topology suggests, and the shapes a sweep would try. `corepilot info --json` prints
the discovered hardware alone, for scripts.

### `corepilot detect --jobs FILE` (or `detect -- COMMAND`)

Runs nothing. Prints what the jobs were recognised as and why, anything in them CorePilot
cannot steer from outside, the shapes a sweep would compare, and for one shape
(`--shape 4x2`) the CPUs each job would get if pinned and every variable that would be
set. Use it to check a workload before spending time on it.

### `corepilot run -- COMMAND`

Runs one command and reports elapsed time, CPU time, energy (see [Energy](#energy)), peak
memory, context switches, page faults, and (where the hardware allows) cycles,
instructions, IPC, cache misses per 1000 instructions and branch miss rate.

It sets the thread-count variables of every runtime it knows (see
[Application integrations](#application-integrations)). With `--pin on` it also confines the
command to the best CPUs for its thread count: performance cores first, one thread per
physical core.
With `--threads auto` (the default) each run of the same command tries the next untried
thread count; once all candidates have been measured it uses the fastest. A command
recognised as single-threaded Python gets one thread without any trials. `--threads N`
fixes the count and `--threads keep` leaves the command alone.

### `corepilot sweep --jobs FILE`

Runs a list of independent jobs. A job file:

```json
{
  "name": "xgb-sweep",
  "env": {"PYTHONUNBUFFERED": "1"},
  "thread_env": ["MY_APP_THREADS"],
  "jobs": [
    "python backtest.py --alpha 0.1",
    ["python", "backtest.py", "--alpha", "0.2"],
    {"cmd": "python fit.py --nthread {threads} --seed {index}", "repeat": 20}
  ]
}
```

A string runs through `/bin/sh -c`; an array runs directly. `{threads}` becomes the thread
count CorePilot chose (for programs that take it as an argument, not from the environment)
and `{index}` the job's position. A bare array of jobs also works. `name` keys the stored
profile, so give recurring sweeps a stable name.

Each job's output goes to `corepilot-logs/job-NNNN.log` (`--log-dir` changes that).
`--report FILE` writes per-job results as JSON. Where energy can be measured, the summary
ends with the energy the sweep used, its average power and the energy per job, and the
report carries the same. Ctrl-C, SIGTERM or a closed terminal
passes the signal to every running job's process group, waits three seconds, then kills
what is left: everything the job started where the sweep has control groups (below), the
job's process group where it has none. If corepilot itself is killed with SIGKILL, each
job's main process dies with it; with control groups so does everything else the jobs
started, without them processes a job had forked can survive.

**Fitting in memory.** Before any job runs, CorePilot notes how much memory is free: what
the kernel reports as available, or less if a cgroup's limit (`memory.max`, or the soft
`memory.high`) leaves less once the group's own anonymous memory is taken off. Another job
is started only if what the running ones hold and a job of the usual size fit together in
85% of what was free:

```
memory: a typical job used 304.1 MiB, the largest 304.1 MiB, and 799.8 MiB was free when the sweep started: as few as 2 jobs at once, so that they fit (--no-pressure starts them all)
```

The usual size is one that three quarters of the last eight finished jobs and of those now
running did not exceed. So one huge job among many small ones holds the others back only
while it runs, and in a sweep written in order of size the estimate keeps up. A running
job counts for the most it has held; one that has outgrown the usual size and is still
growing counts for twice that. Where the largest job seen would not fit several times
over, jobs are started a tenth of a second apart, so that a second huge one is noticed
while it is alone.

The usual size is stored with the sweep's measurements, so a sweep that comes back (same
`name`) starts from it, even in fixed mode:

```
memory: a typical job of this sweep used 304.1 MiB the last time and 799.8 MiB is free: 2 jobs at once would fit
```

An adaptive sweep learns it from its first trial, which is a single job, and drops the
shapes that would not fit before trying them. Should that first job have been a huge one
among small ones, the shapes return once the usual size shows that they fit, and are
measured then, each at most once:

```
memory: a typical job now used 53.5 MiB: shapes with up to 12 jobs at once are back in the running
```

What is left blind is the first wave of a sweep seen for the first time that explores
nothing (fixed mode, or too few jobs to compare shapes).

That wave is not blind either, because a job's memory is read while it runs, every tenth
of a second:

- A sweep whose jobs' size is not known starts one job and lets the others wait for it.
  They start once it has stopped growing for a fifth of a second, or once there is room
  for all of them even if each came to twice what the first holds, or to what it would
  hold after another second of growing at its present rate; after three seconds they
  start whatever it does. With memory to spare the wait is a few hundredths of a second,
  once in a sweep; a first job that does nothing at first (it sleeps, or waits for a
  disk) holds the others for about a second, because until then holding little says
  nothing about its size.
- What running jobs hold counts, so the number that fit is known before any has finished.
- If the running jobs together come to hold more than 85% of what was free, because they
  grew later, the newest are paused until there is room, before the kernel has to swap:

  ```
  memory: the running jobs came to hold more than 85% of the 799.7 MiB that was free; the newest were paused 6 times until there was room (--no-pressure keeps them)
  ```

- A job made of several processes is measured whole, not by its largest process (which is
  all the kernel reports of a child that has exited).

Where each job has a control group (below) the reading comes from there, and elsewhere
from `/proc`: the job's first process, its process group and all their descendants.
Memory that processes share after a fork is counted once. What `/proc` cannot give: a
process that left the group and whose parent is gone is missed; reading takes longer the
more processes the machine runs, so it is done less often where it takes long, to keep it
under a fiftieth of one CPU; and paused jobs are stopped with `SIGSTOP`.

**A limit for each job.** `--job-memory SIZE` (`500M`, `2G`, ...) sets a hard limit on
what one job may use, swap not included. A job that needs more is killed by the kernel,
alone and whole, and counts as failed; the others are not disturbed:

```
memory limit: a job that needs more than 64 MiB is stopped and counts as failed (--job-memory)
...
failed jobs: 0
  1 of them needed more than the 64 MiB a job may use (--job-memory) and was stopped: 0
```

The report marks such a job with `"over_memory": true`. The limit needs the control
groups below, and a sweep that cannot have them refuses the flag rather than run without
the limit. CorePilot sets no limit by itself.

**Running short of memory.** Jobs that do not fit in memory together get next to nothing
done: the kernel spends its time moving their pages to swap and back. While a wave runs,
CorePilot reads the kernel's pressure files (`/proc/pressure`, Linux 4.20 and newer; those
of the jobs' own control group where the sweep has one) every
two seconds. When some task was stalled waiting for memory a fifth of the time or more
(time stalled on the disk counts too while pages are going out to swap and coming back),
it halves the number of jobs that may be active:

```
memory pressure: some task was stalled waiting for memory up to 86% of the time; jobs at once lowered from 8 to 1, pausing running jobs 8 times until there was room (--no-pressure keeps them)
```

Running jobs beyond the limit are paused (by freezing their control group, or with
`SIGSTOP` where the sweep has none; the newest first) and continued
as the others finish, and no new job starts while one is paused. After three
calm readings the limit goes up by one; a raise that brings the stalls straight back is
undone, and the next one waits twice as long. The limit carries over to the sweep's later
waves, and shapes with more jobs at once are dropped from the search. Nothing is killed
and no job runs twice, and time spent paused does not count towards `--timeout`. A job
that must not stand still (one holding a connection that times out, say) is a reason for
`--no-pressure`. Pressure on the CPUs and the disk is not acted on; the summary and the
report (`pressure`) say how much of the sweep some task spent waiting for each, and
`corepilot info` shows the current readings.

**Control groups.** Where systemd lets a user have them, a sweep gives each job a control
group (cgroup v2) of its own, and says so:

```
control groups: each job runs in a group of its own, so it is paused and stopped whole, and pressure is read for the jobs alone (--no-cgroup turns this off)
```

Besides the limit on a job's memory (above), three things follow. Pressure is read for the sweep's jobs alone, so another program
swapping on the same machine does not make the sweep run fewer jobs (it did: see
[the measurements](docs/measurements.md)). A job is paused by freezing its
group, which catches every process it started and which the job can neither see nor
ignore. And a job that is stopped (timeout, Ctrl-C, an abandoned trial) is stopped whole:
a process it started cannot get away by leaving the job's process group, and if corepilot
itself is killed, a small watchdog process kills all the jobs' groups. A job that ends
normally and leaves a process running is left alone, as before.

None of this needs root. It needs a group that is the user's to divide, which systemd
calls delegated:

- Started inside one (`systemd-run --user --scope -p Delegate=yes corepilot sweep ...`, or
  a service with `Delegate=yes`), the sweep makes its groups there. Limits set on that
  scope or service keep applying to the whole sweep.
- Started from a plain login shell, the sweep starts itself again inside such a scope of
  the user's systemd (`systemd-run --user --scope`), which takes a few hundredths of a
  second. It does this only where a sweep left running after logout (`nohup`, tmux,
  screen) would still survive: under WSL, or where the user's systemd outlives the login
  (`loginctl enable-linger`). Elsewhere `corepilot info` says what is missing.
- Anywhere else (a group someone set limits on without delegating it, a batch scheduler's
  job, a container, a system without systemd) it stays where it is and works as before,
  with signals and the whole machine's pressure. It never moves out of a group that has
  limits on it.

`--no-cgroup` turns all of it off; a `--dry-run` never starts a scope.

Modes:

| Mode | What it does |
|---|---|
| `adaptive` (default) | Measures candidate shapes on the first jobs, then runs the rest at the best one and keeps checking it |
| `grid` | Measures every candidate once, then runs the rest at the best |
| `fixed` | Runs at `--workers N --threads M` |

## How adaptive mode decides

A *shape* is written `WxT`: W jobs at once, T threads each.

1. **Candidates.** Taken from the topology (see [How the hardware is used](#how-the-hardware-is-used)):
   shapes that use every hardware thread, one thread per physical core, the performance
   cores alone, or half the cores, from many single-threaded jobs to one wide job. On a
   plain 8-CPU machine: `8x1 4x2 2x4 1x8 4x1 2x2 1x4`. Jobs recognised as unable to use a
   second thread are only compared on how many run at once (`8x1 4x1`).
2. **Successive halving.** Each candidate runs one wave of real jobs, the slower half is
   dropped, the survivors run twice as many, until one is left or 35% of the jobs have
   been used (`--max-explore`). The first trial is a single job with the machine to
   itself, on as many threads as any candidate gives a job, so memory per job is known
   before many jobs run at once; shapes that would not fit in 85% of the memory that was
   free (see *Fitting in memory* above) are dropped, and return if the jobs turn out to be
   smaller than the first ones were.
3. **Skipping shapes that cannot catch up.** That first job also sets a ceiling for the
   other shapes: jobs run several at once will not each be faster than one was alone, so
   `W` jobs at a time finish at most `W` jobs in the time that one took. The most
   promising shape is measured second, and any shape whose ceiling is more than 25% below
   the best rate measured is dropped without spending jobs on it:

   ```
   8x1     8 jobs     0.57s     841.6 jobs/min  selected
   2x4     0 jobs     0.00s       0.0 jobs/min  skipped: at most 493.9 jobs/min (2 at a time, none faster than the 0.24s a job took alone), against 841.6 measured at 8x1
   ```

   The ceiling is not trusted for a shape that gives a job more threads than the first
   job had, nor when the first job turned out slower than the jobs of the next wave
   (threads were hurting it). `--no-predict` measures every shape.
4. **Abandoning hopeless trials.** A trial that has taken three times as long as the best
   shape would need for the same jobs is killed and its jobs go back in the queue
   (`--patience`). This bounds the cost of trying a shape that turns out to be terrible.
5. **Ties go to fewer threads.** Shapes within 3% of the best are treated as equal and
   the one keeping fewer threads busy wins: same speed, less heat.
6. **Pinned or not.** Whether confining jobs to chosen CPUs pays is measured as well. At
   the chosen shape, two waves of jobs run left to the kernel, then two waves confined
   (one each when fewer than twelve waves of jobs are left, none when fewer than six).
   If the confined ones were more than 5% faster, both are done again the other way round,
   and only if they win again are the rest confined. Once is not enough: two batches of the
   same jobs easily differ by a tenth.

   ```
   pinning check at 8x1: 155.6 jobs/min pinned, 155.8 unpinned: jobs stay unpinned
   ```

   `--pin on` and `--pin off` skip this, as does `--mode fixed`, which measures nothing,
   and a machine already found busy with other work. All but `--pin on` leave the jobs to
   the kernel.
7. **Self-correction.** The remaining jobs run at the chosen shape. Once three waves have
   finished, their rate is compared with the runner-up's; if the chosen shape is clearly
   behind, CorePilot stops starting jobs at that shape and moves the rest to the rival.
8. **Memory.** Every measurement is appended to a profile store. The next sweep with the
   same name on the same machine re-checks only the three best shapes it has seen, and
   starts from the memory its jobs used. The pinning check is not remembered; it is made
   again each time.

Jobs finished while exploring are real results. The cost of exploring is the time spent
at slower shapes, plus any trial that was abandoned and re-run.

**Abandoned jobs are killed and started again from scratch**, so a job must be safe to
run twice (it should overwrite its outputs, not append to them). If yours are not, pass
`--patience 0`: no job is ever killed, at the price of sitting through slow trials.

**Assumption:** the jobs in a sweep are similar in size. If the first few are much lighter
or heavier than the rest, trials are not comparable. Shuffle the job list if it is sorted
by size.

## How the hardware is used

`corepilot info` shows what was found; this is what is done with it.

| What is read | Where from | How it changes the run |
|---|---|---|
| Physical cores vs hardware threads | `topology/core_cpus` (`thread_siblings` on older kernels) | Two thread budgets: every hardware thread, and one thread per physical core. A second thread on a busy core adds roughly 15-30% for compute-bound code and nothing, or less than nothing, for memory-bound code [1][2], so both are measured |
| SMT siblings | same | A core gets a second thread only after every core has one. When it does, both go to the same job if that job has two threads, and the cores that carry two are shared out evenly between jobs |
| Packages (sockets) | `topology/package_cpus` (`core_siblings` on older kernels) | Told apart by the CPUs they hold. `physical_package_id` is not used: it is -1 on POWER and s390, and some firmware gives every package the same one |
| Performance and efficiency cores | per-type PMUs, `cpu_capacity`, max frequency | A third budget: performance cores only. Performance cores are filled first, and a job's threads stay on one kind of core, so a parallel loop is not held back by its slowest thread |
| Cache sizes and sharing | `cache/index*/{level,size,shared_cpu_map}` | Cores are grouped by the largest cache they share with another core, and by L2. That level differs within some CPUs: the efficiency cores of Intel's Lunar Lake share an L2 and have no L3, so they form a group of their own. Where no cache is shared between cores at all (POWER8, older Opterons and Itaniums), cores are grouped by NUMA node instead. A job's threads are kept under one L2 if possible, else one such group; separate jobs are spread across the groups. A fourth budget, half the cores, is there for jobs limited by memory bandwidth or cache, which stop scaling well before the cores run out [3] |
| NUMA nodes | `/sys/devices/system/node` | A job's threads stay on one node, so the memory it touches first is local to it [4], and separate jobs prefer the emptier node. Nodes that hold memory and no CPUs (persistent memory, GPU memory) are counted and otherwise left alone; nodes that overlap, which some firmware reports, are ignored |
| CPU affinity | `sched_getaffinity` | Only CPUs this process may use are counted or assigned |
| cgroup v2 limits | `cpu.max`, `memory.max` of this group and its parents | A CPU quota caps the thread budgets (a container limited to 2 CPUs on a 64-CPU host gets shapes for 2 threads, not 64). The memory limit replaces physical RAM when deciding how many jobs fit |

The CPUs planned this way are used only if that pays. With `--pin auto` (the default) jobs
are left to the kernel, and an adaptive or grid sweep with enough jobs tries the chosen shape
both ways and keeps the faster (see [How adaptive mode decides](#how-adaptive-mode-decides)).
A single command, a fixed sweep and a sweep of few jobs measure nothing and confine nothing.
Jobs used to be confined unless that proved slower; that was turned round after confined jobs
lost to the scheduler in every measurement on real cores, the last on a nearly idle laptop
(see [the measurements](docs/measurements.md#placements-on-the-laptops-real-cores)). The
kernel already prefers idle cores over SMT siblings and performance over efficiency cores
when it places a waking thread [5].

`--pin on` confines every job from the start. Besides the placement itself, runtimes that
size themselves from the affinity mask (OpenMP, OpenBLAS, joblib, Go, Rust, the JVM, Python
3.13) then see exactly their share. CorePilot tells the ones it knows their share in other
ways too, with one exception: oneTBB has no variable for its thread count, so `--pin auto`
does confine jobs that use it. For a program CorePilot does not know that starts a thread for
every CPU it may use, `--pin on` does the same. `--pin off` never confines and never tries.

Pinning is not tried when the machine is busy with other work, because a job
tied to a CPU another program is using cannot move, and neither can the kernel move it.
Before starting anything, a sweep that could try it reads `/proc/stat` twice, 0.2 s apart,
and adds up how much of the usable CPUs was in use. If that is at least a tenth of them (and
at least half a CPU), `--pin auto` does not confine, and says so:

```
not pinning: other programs are using about 3.4 of 8 CPUs, and pinned jobs cannot move out of their way (--pin on pins them anyway)
```

`corepilot info` shows the figure and what would be done; `detect` and `sweep --dry-run`
show the CPUs jobs would get if pinned and add a note. The reading is taken once and holds
for the whole sweep, so work that starts later is not seen, and it is only as good as
`/proc/stat`: inside a virtual machine such as WSL2 it shows what runs in that machine,
not what the host is doing beside it. `COREPILOT_OTHER_LOAD=N` gives the figure instead of
measuring it. The tenth is a judgement, not a measurement: the cost of confining on a busy
machine was measured (see [the measurements](docs/measurements.md)), where the line falls was
not.

What decides between the candidate shapes is always the measured job rate, not a model.
The topology decides which shapes are worth measuring and how each is laid out, and an
adaptive or grid sweep with enough jobs then measures whether that layout beats leaving
the jobs to the kernel (see [How adaptive mode decides](#how-adaptive-mode-decides)).

[1] Marr et al., "Hyper-Threading Technology Architecture and Microarchitecture", Intel
Technology Journal, 2002 (16-30% on server benchmarks). [2] NERSC's Hyper-Threading study
on HPC codes, CUG 2013, paper 106 (gains of 6-15% on some codes, slowdowns on others).
[3] arXiv:1509.03118 (streaming kernels on a 14-core Haswell-EP saturate at 7-8 cores);
Drepper, "What Every Programmer Should Know About Memory". [4] Linux kernel documentation,
"NUMA Memory Policy". [5] `select_idle_core` in `kernel/sched/fair.c`; the kernel's ABI
documentation for sysfs CPU topology and cacheinfo, and the cgroup v2 guide.

## Application integrations

CorePilot looks at each job's command without running it: through `sh -c`, `env`,
`taskset`, `uv run` and similar wrappers, into the imports of Python scripts and of the
local modules they import, at shebang lines, and at the shared libraries of native
binaries. `corepilot detect` shows the result; `--app NAMES` overrides it and
`--app none` turns it off.

| Workload | How its thread count is set | Notes |
|---|---|---|
| OpenMP programs | `OMP_NUM_THREADS` | Recognised from `libgomp`, `libomp`, `libiomp5` |
| NumPy, SciPy, pandas (BLAS) | `OPENBLAS_NUM_THREADS`, `MKL_NUM_THREADS`, `BLIS_NUM_THREADS`, `NUMEXPR_NUM_THREADS` | |
| XGBoost | `OMP_NUM_THREADS` | XGBoost never uses more than that; an `nthread` in the script can only lower it |
| LightGBM | `OMP_NUM_THREADS`, `LOKY_MAX_CPU_COUNT` | The library hurt most by being left alone on this machine: see [the measurements](docs/measurements.md) |
| scikit-learn, joblib | `LOKY_MAX_CPU_COUNT` caps `n_jobs=-1` | See nested parallelism below |
| PyTorch | `OMP_NUM_THREADS`, `MKL_NUM_THREADS` | Sizes the intra-op pool. The inter-op pool has no variable: it follows the job's CPUs when the job is confined, and otherwise needs `torch.set_num_interop_threads` |
| TensorFlow | `TF_NUM_INTRAOP_THREADS`, `TF_NUM_INTEROP_THREADS` | |
| Polars, Numba | `POLARS_MAX_THREADS`, `NUMBA_NUM_THREADS` | |
| Python process pools | `PYTHON_CPU_COUNT` | Obeyed by Python 3.13 and newer; a warning is printed for `cpu_count()` in older code |
| Plain Python | nothing | Recognised when every import is standard library or a scanned local module; only the job count is then searched |
| Julia, Go, Rust (Rayon) | `JULIA_NUM_THREADS`, `GOMAXPROCS`, `RAYON_NUM_THREADS` | |
| R | OpenMP and BLAS variables, `R_DATATABLE_NUM_THREADS`, `MC_CORES` | |
| JVM | `JAVA_TOOL_OPTIONS=-XX:ActiveProcessorCount=N` | Only when a JVM command is detected |
| make, CMake, Cargo | `MAKEFLAGS=-jN`, `CMAKE_BUILD_PARALLEL_LEVEL`, `CARGO_BUILD_JOBS` | Only when detected |
| CatBoost, DuckDB | not steerable from outside | A warning says what to pass; `COREPILOT_THREADS` and `{threads}` carry the count. Neither looks at the CPUs it is confined to: on 3 allowed CPUs of 8, DuckDB reported 8 threads and CatBoost started 8 |
| oneTBB | the CPUs the job is confined to | It has no variable, so its jobs are pinned without measuring, unless other programs are busy or `--pin off` says not to |
| MPI, Dask, Ray | not steered | They bring their own placement; a warning says so |

Variables that only their own runtime reads are set for every job, recognised or not, so a
missed detection does not cause oversubscription. `COREPILOT_THREADS` is always set for
your own code to read.

Three things are handled beyond thread counts:

- **Spin-waiting.** Idle OpenMP and OpenBLAS threads spin for a while before sleeping.
  That is the faster choice only while every thread owns a CPU. When a spinning thread can
  be in another thread's way (more threads than CPUs, jobs not confined to their own CPUs,
  or virtual CPUs the host can take away), CorePilot sets `OMP_WAIT_POLICY=passive`,
  `KMP_BLOCKTIME=0` and `OPENBLAS_THREAD_TIMEOUT=4`. A value you set yourself is kept.
- **Nested parallelism.** A script that asks joblib for worker processes (`n_jobs=-1`)
  and also uses native threads can run threads x threads. joblib gives each worker its
  share of native threads, but only if the thread variables are not already exported. So
  for such jobs CorePilot leaves them unset when the job is confined to its CPUs (joblib
  then divides those among its workers) and sets them to 1 when it is not.
- **Thread counts fixed in the script.** `nthread=8`, `set_num_threads(8)` or a pool sized
  from `cpu_count()` cannot be changed from outside. `detect` and `sweep` print a warning
  naming the file and what to read instead.

Detection is static and conservative: a package it does not know is treated as possibly
threaded, and anything behind a command substitution or a generated script is not seen.

## Energy

`run` and `sweep` report the energy used when the machine offers a way to measure it.

| Source | What it counts | Good for | Needs |
|---|---|---|---|
| RAPL: `/sys/class/powercap/intel-rapl:N/energy_uj` | The CPU packages | Any duration | Read access, which most kernels give only to root: `sudo chmod a+r /sys/class/powercap/intel-rapl:*/energy_uj` |
| Battery: `/sys/class/power_supply/*/energy_now` | The whole machine, screen included | Stretches of a minute or more | The charger unplugged |

RAPL is used when it can be read. The battery is the fallback, and a blunt one: its gauge
refreshes its numbers only every few seconds to half a minute. CorePilot takes the energy
that left the battery between the first and the last refresh inside a stretch of time and
scales it to the stretch's length. A stretch without two refreshes at least 25 seconds
apart gets no number rather than a wrong one. A long enough sweep gets a total, its average
power and the energy per job; long enough waves get energy per job next to their job rate,
so `--mode fixed` runs of different shapes can be compared by energy as well as by time.

Inside WSL2 the battery is Hyper-V's stand-in for the real one, with every value rescaled
as if the pack held 5 Wh. CorePilot asks Windows for the real capacity (through PowerShell,
at most once a week) and scales the readings back. `COREPILOT_BATTERY_WH` overrides that.

Energy is reported, not optimized: shapes are still chosen by job rate.

## Measured

Whole sweeps on one laptop (Intel Core Ultra 7 258V, 8 CPUs, under WSL2), one run each. The
first column is what a plain parallel runner does: eight jobs at once, every library left
at its defaults.

| Workload | `xargs -P 8`, nothing set | `corepilot sweep` | Best fixed shape, `8x1` |
|---|---|---|---|
| XGBoost fits, 48 jobs | 8 jobs done when stopped at 310 s | 40.7 s | 33.8 s |
| NumPy linear algebra, 48 jobs | 281.5 s | 7.8 s | 6.6 s |
| scikit-learn grid search with `n_jobs=-1`, 24 jobs | 292.9 s | 28.2 s | 22.0 s |
| Plain Python backtest, 48 jobs | 11.0 s | 10.2 s | 9.3 s |

So the gain is in not letting the threads of many jobs collide. Someone who already knows
the right shape does a little better without the search, and jobs that use one thread
anyway gain nothing. Choosing particular cores for the jobs was slower than leaving them to
the scheduler wherever it was measured on real cores, so CorePilot does that only when a
sweep has measured that it helps.

[docs/measurements.md](docs/measurements.md) has the rest: what each part contributes, other
runtimes, memory limits, control groups, energy, and what was tried and left out.

## Testing

```bash
make check                                   # unit tests: fake machines, placement, detection, executor
PYTHON=/path/to/python scripts/e2e.sh        # end to end, on real jobs
```

`scripts/e2e.sh` runs the real binary and checks what happened: what a job actually sees
for its thread variables and CPU set, a restricted affinity mask, a cgroup CPU quota (in a
systemd user scope), the JSON report, warm starts, joblib nesting, each runtime it can find
(Polars, PyTorch, TensorFlow, R, Julia, a JVM, Go, Rust, CMake) reporting the thread count
it was given, the energy of a sweep, that jobs are pinned when that is faster and not
when it is slower, that pinning is not tried beside busy loops on half the CPUs, that a
shape which cannot catch up is skipped, that a sweep runs fewer jobs at once and
pauses running ones while a stand-in for the kernel's pressure files reports stalls on memory,
that inside a memory-limited systemd scope shapes too big to fit are
dropped and a sweep that comes back starts no more jobs at once than fit, failures,
timeouts, that Ctrl-C leaves no process
behind, and what control groups add: that a sweep moves itself into a scope but never out
of a group with limits on it, that a timed-out job takes along a process that had left
its process group (and that without groups it does not), that nothing the jobs
started survives corepilot being killed with SIGKILL, that a job over `--job-memory` is
stopped alone and named, and that a first-time sweep of jobs too big to run eight at once
measures one before starting the rest, with control groups and without. Checks that need something the machine lacks are reported as skipped. `PYTHON_TF`
names a Python that can import TensorFlow, which usually needs an environment of its own;
`RSCRIPT`, `JULIA`, `JAVA` and `CARGO` say where those are when they are not on `PATH`.

To check hardware discovery against hwloc's saved machines (a 2 MB download from the
hwloc repository on GitHub; the files are read, nothing in them is run):

```bash
scripts/check_machines.py "$(scripts/fetch_hwloc_machines.sh)"
```

It runs all 51 of hwloc's tests on them and says, for each, what agrees and which
differences are meant. Once the machines are there, `scripts/e2e.sh` also checks what is
found and planned on nine of them.

`.github/workflows/tests.yml` runs all of the above on GitHub's Linux machines at every
push that changes more than documentation. Those are small virtual machines: checks that
need more CPUs, hardware counters or an energy source are skipped there. Of the Python
libraries, NumPy, scikit-learn and XGBoost are installed for them; R, Julia, a JVM, Go, Rust
and CMake are all there.

`.github/workflows/weekly.yml` looks every Monday for what can break without a change here. It
runs the same tests with every Python library, each in its newest version, and runs the
latest release, as published, in containers of Ubuntu 20.04, Debian 11 and 13, Fedora,
AlmaLinux 8, Rocky Linux 9, Amazon Linux 2023, openSUSE Leap, Arch and Alpine, one of them
with a limit on CPU time and one as a user without a name or a home folder. To do that with
an archive of your own, where Docker is installed:

```bash
scripts/distro_test.sh dist/corepilot-*-linux-x86_64.tar.gz                 # all of them
scripts/distro_test.sh dist/corepilot-*-linux-x86_64.tar.gz debian:12       # or the ones named
```

Containers share the machine's kernel, so this shows that the program needs nothing from a
distribution's own libraries, not how it does on that distribution's kernel.

To run the real binary on kinds of machine this one is not, `scripts/vm_test.sh` boots
three emulated ones in QEMU: two sockets of four cores with two threads a core and a NUMA
node per socket, one such socket, and four sockets of two cores. Each is a Linux kernel
with a small memory-only system holding `build/corepilot`, `build/burn` and a shell.
Inside, `corepilot` plans and runs jobs, pinned, in several shapes; each job reports the CPUs
the kernel confines it to, and the script compares them with the plan. Being root in there,
it also puts itself in a cgroup with a cpuset and a CPU quota and checks that both are
found and kept to, which outside needs a systemd user scope. Last, it starts busy loops
on half the CPUs and checks that a sweep started beside them is not pinned.

```bash
scripts/vm_test.sh              # all three; or name them: smt2s smt1s four
```

It needs `qemu-system-x86_64` and a kernel image with a serial console built in (under
WSL2, WSL's own kernel is used). No KVM is needed, so the CPUs are emulated in software:
a machine takes two to ten minutes, and nothing about speed can be read from it. The
emulation is not dependable with one host thread per CPU: in five of the fourteen such
boots made here it crashed the guest kernel, at the moment CorePilot first opened
performance counters and the kernel patched its scheduler while other emulated CPUs were
inside it, and once QEMU crashed itself. The script notices either and boots that machine
again with all CPUs emulated on one thread, where neither has happened.

To try CorePilot's placements on the real cores of a Windows machine running WSL2 (see
[the measurements](docs/measurements.md); plug it in and leave it idle):

```powershell
powershell -File tools\windows_placement_compare.ps1
```

`COREPILOT_SYSROOT=DIR` makes `info`, `detect` and `sweep --dry-run` plan for another
machine, described by a copy of its `/sys` and `/proc` under `DIR`. Inside WSL2 that is
the way to see what would be planned on the laptop itself, which Linux there cannot see:

```bash
powershell.exe -File tools/windows_topology.ps1 > laptop.txt     # the processor as Windows sees it
tools/sysroot_from_windows.py laptop.txt /tmp/laptop             # laid out the way Linux would
COREPILOT_SYSROOT=/tmp/laptop build/corepilot detect --shape 2x4 -- ./my-job
```

## What works where

| Feature | Status |
|---|---|
| CPU topology, SMT, caches, NUMA, affinity, cgroup v2 limits | Works; tested against synthetic sysfs trees (flat VM, hybrid with SMT, two sockets, shared-L2 modules, container quotas), against the development laptop's real layout as Windows reports it, and against the 42 real machines saved by the hwloc project, where it finds what hwloc's own tool finds in all 51 of hwloc's tests (x86 from 2 to 96 CPUs, ARM, POWER, Itanium, s390, PA-RISC; processes confined by cpusets of each kind) |
| P-core / E-core detection | From per-type PMUs, `cpu_capacity`, or max frequency; agrees with hwloc on the saved Intel and ARM hybrids. Not visible inside a VM |
| Topology-aware placement | Planned for the machines above, and checked by hand and in the end-to-end suite on real SMT, hybrid, multi-socket and many-node layouts. **Slower than the scheduler in every measurement on real cores**, all four on the development laptop from Windows: confined jobs got 10 to 60 percent less done a second with half or more of the CPUs in use by other programs, 3 to 18 percent less with a fifth to a third in use, and 4 to 17 percent less on a nearly idle machine (see [the measurements](docs/measurements.md#placements-on-the-laptops-real-cores)). So `--pin auto` confines jobs only where a sweep has measured twice that it is faster; that decision is checked in the end-to-end suite with jobs made to be faster, or slower, when confined. **Not measured:** the Linux scheduler on real cores, and machines with several sockets or NUMA nodes, where placement matters most. The `corepilot` binary itself has placed jobs on SMT and multi-socket machines only in emulation: `scripts/vm_test.sh` boots a kernel on two sockets with SMT, one socket with SMT and four sockets, and with `--pin on` every job there is confined by the kernel to the CPUs planned for it. That shows the placement working, not how fast it is. While other programs are using a tenth or more of the CPUs pinning is not tried at all; that is checked with real busy loops in the end-to-end suite and in the emulated machines |
| Application detection and environment | Works; checked on the real thing for XGBoost, scikit-learn, NumPy, Polars, PyTorch, TensorFlow, R with data.table, Julia, the JVM, Go, Rust with Rayon, LightGBM, Numba, CMake, make and plain Python: each job reported the thread count it was given, or kept that many cores busy; and for CatBoost and DuckDB, which read no variable, with a script that passes on `COREPILOT_THREADS`. **Not run:** MPI, and a Cargo build obeying `CARGO_BUILD_JOBS` (the variable is set; its effect was not observed) |
| Time, CPU time, memory, context switches, page faults | Works everywhere (wait4 rusage) |
| Hardware counters (cycles, instructions, cache and branch misses) | Implemented, including one event per PMU on hybrid CPUs. **Cannot be run under WSL2:** the hypervisor hides the counters (the CPU itself reports none through CPUID), and nothing inside the VM changes that. Checked by the end-to-end tests on a virtual machine of GitHub's with an Intel Xeon that shows its counters (others of theirs do not): twice the work takes twice the instructions, and two threads sharing it are both counted. **Not tested:** hybrid CPUs. The software events, which use the same machinery, are tested |
| Energy | RAPL counters and the battery gauge. The battery path is measured for real on the development laptop and agrees with Windows' own reading; **the RAPL path is tested only against a synthetic counter tree**, since WSL2 has no RAPL |
| Process control | fork/exec, process groups, pidfd + epoll, signalfd, timerfd, affinity, timeouts |
| A control group for each job | Works where systemd runs a user's units and the kernel has cgroup v2 with `cgroup.kill` (Linux 5.14); tested under WSL2 with systemd 255, in the suites and with real jobs, and in the suites from a login session of a native Ubuntu 24.04 on a virtual machine of GitHub's (there only if the user lingers); see [the measurements](docs/measurements.md). **Not tested:** a `Delegate=yes` system service, older systemd. Without any of these a sweep works as before |
| Adaptive sweep, grid, fixed | Works |
| Skipping shapes that cannot catch up | Works, and saves little here: see [the measurements](docs/measurements.md) |
| No more jobs at once than fit in free memory | Works from the first finished job on, and from the start for a sweep that has run before or that explores; tested with real jobs inside a memory-limited systemd scope. A first-time sweep at a fixed shape measures its first job before starting the rest |
| Measuring a job's memory while it runs | Works, from the job's control group or from `/proc`; tested both ways with real jobs and in the suites. The first job is measured before the rest start; a job that takes more than a second or so to show its size is not caught that way, only by the pausing that follows. Jobs that take seconds to load their data cost a first-time sweep up to half as much time again (measured). **Not tested:** the whole machine short of memory |
| `--job-memory` | Works where each job has a control group and the user's groups may account for memory; refused elsewhere |
| Fewer jobs at once under memory pressure | Works on a kernel with pressure stall information; tested with real jobs made to swap inside a memory-limited systemd scope (see [the measurements](docs/measurements.md)), and in the suites against stand-in pressure files. **Not tested** with the whole machine short of memory, nor with jobs that react badly to being paused |
| Per-command thread learning (`run`) | Works |
| Profile store | Tab-separated log in `~/.local/share/corepilot/profiles.tsv` |

Not built yet: choosing shapes by energy (it is measured and reported only), a CPU limit
for each job, a memory limit for each job where it has no control group, the
terminal dashboard, SQLite as the
store, a CMake build, and reacting to hardware counters (they are reported, not yet used
to choose shapes).

### WSL2

WSL2 is a virtual machine, and it hides what this project is most interested in:

- No hardware performance counters, so IPC and cache-miss numbers are unavailable. The
  hypervisor hides them from the guest; `corepilot info` says so.
- No RAPL. The battery is visible, so whole-machine energy can be measured while the
  charger is unplugged (see [Energy](#energy)).
- All CPUs look identical, with a made-up cache layout: performance and efficiency cores
  cannot be told apart, and virtual CPUs are not fixed to physical cores, so which CPU a
  job is confined to means little. `COREPILOT_SYSROOT` (see [Testing](#testing)) shows what
  would be planned on the real processor.

Timing-based optimization works there, but measurements are noisier than on bare metal.
For hardware counters, CPU-only energy and real placement, boot Linux natively.

## Measuring whether it helps

`scripts/compare.sh` runs several strategies on the same job file, repeated, in a fresh
random order each round:

```bash
scripts/compare.sh examples/omp_sweep.json 3 adaptive 8x1 4x2 8x8
```

`build/burn` is the synthetic workload behind the examples:

| Mode | Behaviour |
|---|---|
| `cpu` | Independent threads doing arithmetic; `--serial` sets the non-parallel share |
| `omp` | Thousands of short OpenMP parallel loops, like tree boosting or BLAS |
| `mem` | Streams over arrays much larger than the caches; bound by memory bandwidth |

## Layout

```
src/topology.*       hardware discovery from sysfs, procfs and cgroupfs
src/placement.*      which CPUs each job of a shape gets
src/apps.*           application detection and per-runtime environment
src/perf.*           perf_event_open counters for a process tree
src/energy.*         energy from RAPL counters or the battery gauge
src/process.*        fork/exec with affinity, environment, pidfd, counters
src/load.*           what other programs are using of the CPUs, from /proc/stat
src/pressure.*       the kernel's pressure readings, and the limit on jobs at once they set
src/cgroup.*         a control group for the sweep and one for each job; the watchdog
src/jobtree.*        what a running job holds, from /proc, where it has no control group
src/executor.*       epoll loop that runs waves of jobs
src/optimizer.*      candidate shapes and successive halving
src/profile_store.*  stored measurements
src/jobs.*, json.*   job files
src/main.cpp         the command line
tools/burn.cpp       synthetic workload
tools/windows_topology.ps1, sysroot_from_windows.py
                     describe the real processor of a WSL2 machine to CorePilot
tools/windows_placement_test.ps1, windows_placement_compare.ps1
                     run jobs confined to chosen real cores from Windows, and compare
                     CorePilot's placements with the Windows scheduler's
examples/python/     real workloads: XGBoost, LightGBM, CatBoost, scikit-learn grid search,
                     NumPy, Polars, DuckDB, Numba, PyTorch, TensorFlow, plain Python
examples/r/, julia/, java/, rust/, go/, cmake/
                     one small job for each of those runtimes
docs/measurements.md what was measured, and what was tried and left out
tests/unit_tests.cpp unit tests
tests/machines/      processors described from real hardware
scripts/compare.sh   strategy comparison
scripts/e2e.sh       end-to-end checks on real jobs
scripts/fetch_hwloc_machines.sh, check_machines.py
                     compare hardware discovery with hwloc on its saved real machines
scripts/release.sh   build the archive of a release
scripts/distro_test.sh, tests/distro.sh
                     run it in containers of other distributions
scripts/vm_test.sh   run the real binary on emulated SMT and multi-socket machines
tests/vm/            what goes into those machines: init, the test script, the packer
```

## Licence

MIT: see [LICENSE](LICENSE).
