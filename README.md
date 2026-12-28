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

## Build

Linux only. Needs g++ 13 or newer (C++20) and make. No other dependencies.

```bash
make            # builds build/corepilot, build/burn (synthetic workload), build/unit_tests
make check      # runs the unit tests
make demo       # a small adaptive sweep with the synthetic workload
```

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
(`--shape 4x2`) the CPUs each job would be confined to and every variable that would be
set. Use it to check a workload before spending time on it.

### `corepilot run -- COMMAND`

Runs one command and reports elapsed time, CPU time, energy (see [Energy](#energy)), peak
memory, context switches, page faults, and (where the hardware allows) cycles,
instructions, IPC, cache misses per 1000 instructions and branch miss rate.

It sets the thread-count variables of every runtime it knows (see
[Application integrations](#application-integrations)) and confines the command to the
best CPUs for its thread count: performance cores first, one thread per physical core.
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
[Measured on this machine](#measured-on-this-machine)). A job is paused by freezing its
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
   (one each when fewer than six waves of jobs are left, none when fewer than three).
   Jobs stay confined unless leaving them free was more than 5% faster:

   ```
   pinning check at 8x1: 155.6 jobs/min pinned, 155.8 unpinned: jobs stay pinned
   ```

   `--pin on` and `--pin off` skip this, as does `--mode fixed`, which measures nothing,
   and a machine already found busy with other work, where jobs are not confined anyway.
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

With `--pin auto` (the default) each job is confined to its own set of CPUs whenever every
thread can have one. The kernel already prefers idle cores over SMT siblings and
performance over efficiency cores when it places a waking thread [5]; confinement adds
that jobs stop migrating into each other's caches, that the same shape is laid out the
same way every time, and that runtimes which size themselves from the affinity mask
(OpenMP, OpenBLAS, joblib, Go, Rust, the JVM, Python 3.13) see exactly their share.
Shapes with more threads than CPUs are left to the kernel.

Jobs are also left unconfined when the machine is busy with other work, because a job
tied to a CPU another program is using cannot move, and neither can the kernel move it.
Before starting anything, `run` and `sweep` read `/proc/stat` twice, 0.2 s apart, and add
up how much of the usable CPUs was in use. If that is at least a tenth of them (and at
least half a CPU), `--pin auto` does not confine, and says so:

```
not pinning: other programs are using about 3.4 of 8 CPUs, and pinned jobs cannot move out of their way (--pin on pins them anyway)
```

`corepilot info` shows the figure and what would be done; `detect` and `sweep --dry-run`
keep showing the planned CPUs and add a note. The reading is taken once and holds for the
whole sweep, so work that starts later is not seen, and it is only as good as
`/proc/stat`: inside a virtual machine such as WSL2 it shows what runs in that machine,
not what the host is doing beside it. `--pin on` confines regardless, `--pin off` never
does, and `COREPILOT_OTHER_LOAD=N` gives the figure instead of measuring it. The tenth is
a judgement, not a measurement: the cost of confining on a busy machine was measured
(see [Measured on this machine](#measured-on-this-machine)), where the line falls was not.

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
| LightGBM | `OMP_NUM_THREADS`, `LOKY_MAX_CPU_COUNT` | The library hurt most by being left alone on this machine: see [Measured on this machine](#measured-on-this-machine) |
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

## Measured on this machine

The development machine is WSL2 on an Intel Core Ultra 7 258V, which Linux sees as 8
identical virtual CPUs. A VM makes spin-waiting cost more than it does on bare metal,
because the host can take a virtual CPU away while a thread spins on it. Expect the same
direction on a dedicated Linux machine, and a smaller size.

**Whole sweeps** of the scripts in `examples/python` (NumPy 2.5, scikit-learn 1.10,
XGBoost 3.4), one run each. The first column is what a plain parallel runner does: eight
jobs at once, every library left at its defaults.

| Workload | `xargs -P 8`, nothing set | `corepilot sweep` | fixed `8x1` | fixed `2x4` |
|---|---|---|---|---|
| XGBoost fits, 48 jobs | 8 jobs done when stopped at 310 s | 40.7 s | 33.8 s | 66 s |
| NumPy linear algebra, 48 jobs | 281.5 s | 7.8 s | 6.6 s | 14.6 s |
| scikit-learn grid search with `n_jobs=-1`, 24 jobs | 292.9 s | 28.2 s | 22.0 s | 69 s |
| Plain Python backtest, 48 jobs | 11.0 s | 10.2 s | 9.3 s | 26.0 s |

The adaptive sweep chose `8x1` every time. Its distance from fixed `8x1` is what it costs
to find out that the other shapes are slower, plus run-to-run noise of a few seconds.
Plain Python has no thread pools to collide, so there is nothing to win there, and
CorePilot does not pretend otherwise: it only compares job counts for it.

**Single effects**, each measured on its own:

| Effect | Without | With |
|---|---|---|
| OpenMP spin-waiting, 2 jobs x 4 threads, 24 jobs (`burn --mode omp`) | 46.7 s and 9.6 s in two runs | 5.1 s and 5.1 s (`OMP_WAIT_POLICY=passive`) |
| Same, 8 jobs x 8 threads on 8 CPUs, 12 jobs | 2 min 59 s | 2.2 s and 2.7 s |
| OpenBLAS spin-waiting, one NumPy job at 8 threads | 0.85 to 1.9 s, 4 to 13 s of CPU time | 0.47 to 0.56 s, 0.9 s of CPU time (`OPENBLAS_THREAD_TIMEOUT=4`) |
| joblib inside a job given 4 threads | 4 workers x 4 threads when the thread variables are exported | 4 workers x 1 thread |
| Confining jobs to CPUs, 16 interleaved pairs (XGBoost and NumPy, two shapes each) | 7.7 to 40.7 s unpinned | 7.8 to 38.1 s pinned: no measurable difference on this VM |

The last row is why `--pin auto` confines jobs even under a hypervisor: it costs nothing
measurable here, and it is what lets joblib and affinity-aware runtimes see their share.
Whether it helps on bare metal, where it should (stable placement, cache and NUMA
locality), has not been measured.

**More runtimes.** Each was run on the real thing. First, what a job reported about itself
when left alone and when CorePilot gave it 3 threads without confining it (`--pin off`, so
the number comes from the variable and not from the CPUs):

| Runtime | Left alone, 8 CPUs | Given 3 threads |
|---|---|---|
| Polars 2.2 | pool of 8 | pool of 3 |
| PyTorch 2.16 | 8 intra-op threads | 3 (and 3 inter-op when confined; 8 when not) |
| TensorFlow 2.22 | 3.6 cores busy in one job | 2.1 to 2.5 cores busy |
| Go 1.22 | `GOMAXPROCS` 8 | 3 |
| R 4.6 with data.table | data.table 4, `mc.cores` unset, BLAS keeping 8 cores busy | 3, 3, and 2.5 cores busy |
| Julia 1.13 | 1 thread, 4 BLAS threads | 3 and 3 |
| JVM (OpenJDK 27) | 8 processors, common pool of 7 | 3 processors, common pool of 2 |
| Rust with Rayon | pool of 8 | pool of 3 |
| LightGBM 4.7 | 8.3 cores busy, and 102 s for one small fit | 1.5 cores busy, 1.7 s for the same fit |
| Numba 0.68 (OpenMP threading layer) | pool of 8 | pool of 3 |
| DuckDB 2.0, script reading `COREPILOT_THREADS` | 8 threads | 3 threads, 2.7 cores busy |
| CatBoost 1.2, script reading `COREPILOT_THREADS` | 6.8 cores busy | 2.8 cores busy |
| `cmake --build`, 8 one-second steps | | 8.4 s at 1 thread, 2.2 s at 4, 1.1 s at 8 |

Then whole sweeps, one run each, on battery:

| Workload | `xargs -P 8`, nothing set | `corepilot sweep` |
|---|---|---|
| PyTorch training, 24 jobs | 78.3 s | 42.1 s |
| R: data.table and matrix products, 24 jobs | 71.0 s | 53.4 s |
| TensorFlow linear algebra, 24 jobs | 46.7 s | 34.2 s |
| Polars group-by, 48 jobs | 44.4 s | 35.7 s |
| JVM parallel stream, 24 jobs | 29.4 s | 25.3 s |
| Julia threaded loop, 24 jobs | 18.2 s | 14.5 s |
| Go, one goroutine per processor, 24 jobs | 11.9 s | 11.1 s |
| Rust with Rayon, 24 jobs | 9.5 s | 9.7 s |

The gain follows how badly a runtime takes being overcommitted. Go's and Rayon's idle
threads go to sleep, so 64 threads on 8 CPUs cost them almost nothing and there is nothing
to win. Runtimes built on OpenMP or BLAS are where it pays.

Four more libraries, 24 jobs each, one run each, plugged in:

| Workload | `xargs -P 8`, nothing set | `corepilot sweep` |
|---|---|---|
| LightGBM fits | no job done when stopped at 310 s | 43.8 s |
| CatBoost fits | 71.9 s | 30.2 s |
| DuckDB aggregation | 53.2 s | 46.8 s |
| Numba parallel loop | 47.6 s | 42.2 s |

LightGBM is the spin-waiting case at its worst: one job alone with 8 threads took 132 s
over a fit that takes 2.6 s on one thread, because its idle OpenMP threads spin on virtual
CPUs. The CatBoost and DuckDB scripts read `COREPILOT_THREADS`; in the first column
nothing sets it and each job starts 8 threads. Much of a Numba job is compiling its loop,
on one thread, which no setting changes. With 24 jobs CorePilot does not compare shapes
and ran all four at `8x1`. A job took about three times as long among eight as alone (a
LightGBM fit 7 s, not 2.6 s): these 8 virtual CPUs do not deliver eight cores' worth.

The DuckDB sweep is the one time so far the pinning check went the other way: 29.5
jobs/min pinned, 32.9 unpinned, and the rest of the jobs ran unpinned. In the others the
two were within 3%, or the check was skipped because CorePilot found other programs using
about one or two CPUs and left the jobs unpinned from the start. It did not repeat: in the
48-job DuckDB sweep below the check read 29.2 pinned and 29.8 unpinned.

DuckDB and Numba both spread one job over several threads, so they were run again with 48
jobs, enough for the shapes to be compared (one run each, on battery):

| | DuckDB | Numba |
|---|---|---|
| `8x1`, measured while exploring | 30.6 jobs/min | 38.9 jobs/min |
| `4x2` | 27.0 | 35.8 |
| `2x4` | 22.3 | 27.0 |
| `1x8` | 13.4 | 15.9 |
| `1x4` | 9.0 | 12.3 |
| Whole sweep, `corepilot sweep` (chose `8x1`) | 108 s | 70 s |
| Whole sweep, fixed `8x1` | 94 s | 52 s |
| Whole sweep, `xargs -P 8`, nothing set | 125 s | 69 s |

Fewer, wider jobs lose for both: much of each job (starting Python, building the table,
compiling the loop) runs on one thread whatever the shape. The adaptive sweep found `8x1`
both times, and what it spent finding out is the gap to the fixed `8x1` row: 14 s for
DuckDB, 18 s for Numba. For Numba that was the whole gain, and the adaptive sweep ended
level with setting nothing at all. Once the answer is stored, a later sweep of the same
name re-checks only the best shapes and pays less.

**Energy**, from the battery (whole machine), 64 CPU-bound jobs of `burn --mode cpu`:

| Shape | Time | Energy | Average power | Per job |
|---|---|---|---|---|
| 8 jobs at once | 3 min 07 s | 5.09 kJ | 27.2 W | 80 J |
| 4 jobs at once | 4 min 19 s | 7.55 kJ | 29.1 W | 118 J |

On battery this laptop draws about the same whether four or eight cores are busy, so the
shape that finishes first is also the one that uses least energy. The scaled reading
matched what Windows reports for the same battery (29.06 W here, 29.061 W there).

**The processor behind the VM.** Windows reports four performance cores (2.5 MB of L2
each, one 12 MB L3 between them) and four efficiency cores that share a single 4 MB L2 and
have no L3. That description is kept in `tests/machines/`. Planning against it found a
bug: the efficiency cores were being grouped under the performance cores' L3. They are now
a group of their own, so two 4-thread jobs get CPUs 0-3 and 4-7, and four single-threaded
jobs stay on the performance cores. Jobs could not be run that way, only planned: under
WSL2 the virtual CPUs are not tied to physical cores.

**Other people's machines.** The hwloc project keeps copies of `/sys` and `/proc` from
real hardware in its repository, with what its own tool `lstopo` finds on each: two- and
four-socket Xeons and Opterons with and without SMT, a hybrid Core i7-1370P, a 128-core
ARM server, a 256-thread POWER machine with four threads a core, Itaniums, an s390
mainframe partition, machines with CPUs offline, with memory-only NUMA nodes, with
firmware that describes NUMA wrongly. `scripts/check_machines.py` has CorePilot read each
one and compares the counts of hardware threads, cores, packages, NUMA nodes and caches,
and the split into performance and efficiency cores. The first run, on the 28 tests that
use lstopo's plain output, agreed on 10. What the others showed:

- Old kernels (of the 2.6 era) publish CPU sets only as bit masks (`thread_siblings`,
  `shared_cpu_map`, `cpumap`), not as lists. CorePilot read only the lists, so on those
  machines every hardware thread was a core and no cache or NUMA node was found.
- A CPU taken offline keeps its directory; it was being counted.
- `physical_package_id` is -1 on POWER and s390 and identical across packages on one
  Itanium, so sixteen or sixty-four packages were reported as one.
- Some sysfs files end in a NUL byte, which made their contents unreadable.
- One machine's firmware puts every CPU in every NUMA node; another kernel publishes an
  empty sharing mask for the L3.
- On the POWER machine and the older Opterons no cache is shared between cores, so each
  core was a "cache domain" of its own and jobs were spread over the first few cores of
  one NUMA node instead of over the nodes.

All 28 then agreed, three of them with a difference that is meant: on an Opteron 6276 the
kernel reports the two halves of a module as hardware threads of one core (they share a
floating-point unit and an L2), and CorePilot places one thread per module where lstopo
counts two cores; and CorePilot counts NUMA nodes that have CPUs separately from those
that have only memory. Planning on these layouts also changed placement in two ways: on
the i7-1370P four 4-thread jobs used to give one job two cores and the next job four,
and now give each three; and on a POWER9 with two cache domains per NUMA node a second
job now goes to the other node.

hwloc has 51 tests on its 42 saved machines. The other 23 give lstopo options, read its
XML output, or come from a process that was confined by a cpuset when the machine was
saved, and the script now runs those too. They showed two more things:

- A saved machine records the cpuset its process was in (`/proc/self/cpuset`, with the
  cpuset's files under the old cpuset filesystem, cgroup v1 or cgroup v2). On a live
  machine the kernel applies it; for a saved one CorePilot now reads it, so a machine
  saved inside a batch job is planned on the 6 CPUs that job had, not on all 32.
- On an ARM machine with two kinds of core (NVIDIA's GB10) the big cores report
  capacities from 997 to 1024 and the little ones from 718 to 731. CorePilot called only
  the cores at exactly the highest value performance cores: 5 of 10. Cores within a
  tenth of the highest are now one kind.

All 51 agree, five of them with a difference that is meant: the Opteron's modules and the
GPU memory nodes above, and three new ones. A socket whose memory a confined process may
use and whose CPUs it may not is listed by lstopo and not counted by CorePilot; a machine
made up with overlapping NUMA nodes is treated by CorePilot as having one node; and on a
machine whose files were edited to contradict each other, lstopo drops the fourth socket
and CorePilot reports what the files say.

This checks what CorePilot finds and plans on those machines. It does not run jobs on
them. Jobs have been run on emulated machines of three of these kinds (see
[Testing](#testing)), which shows the kernel confining each job as planned and nothing
about speed.

**Placements on the laptop's real cores.** WSL2 cannot place a job on a real core, so
`tools/windows_placement_compare.ps1` does it from Windows: it runs batches of equal
jobs with each job's threads confined to the CPUs CorePilot plans for this processor,
then the same batch left to the Windows scheduler, then on a deliberately poor choice of
CPUs. It has been run twice, each time twice through, and neither time on an idle
machine. First on battery at 19% with Windows' energy saver on and other programs using
about half the CPUs. Seconds for the batch, both passes:

| Batch | CorePilot's CPUs | Left to Windows | Poor choice |
|---|---|---|---|
| 16 jobs, 4 at once, 1 thread | 1.99, 2.17 | 1.50, 1.34 | 2.04, 1.65 (efficiency cores) |
| 8 jobs, 2 at once, 4 threads | 3.31, 2.88 | 2.14, 2.01 | 2.82, 3.76 (each job on both kinds) |
| 12 jobs, 4 at once, 2 threads | 2.15, 2.79 | 1.45, 1.58 | 2.44, 1.89 (each job on both kinds) |
| 16 jobs, 8 at once, 1 thread | 1.18, 1.17 | 0.94, 1.00 | |
| 12 memory-bound jobs, 4 at once | 2.74, 3.30 | 1.76, 1.59 | 2.27, 2.20 (efficiency cores) |

Then plugged in with energy saver off, and other programs using 64 to 91 percent of the
CPUs:

| Batch | CorePilot's CPUs | Left to Windows | Poor choice |
|---|---|---|---|
| 16 jobs, 4 at once, 1 thread | 2.67, 3.07 | 1.25, 1.26 | 1.53, 1.38 (efficiency cores) |
| 8 jobs, 2 at once, 4 threads | 2.91, 2.75 | 1.74, 1.66 | 2.96, 2.45 (each job on both kinds) |
| 12 jobs, 4 at once, 2 threads | 1.68, 1.58 | 1.28, 1.23 | 2.79, 2.34 (each job on both kinds) |
| 16 jobs, 8 at once, 1 thread | 1.23, 1.33 | 1.09, 0.88 | |
| 12 memory-bound jobs, 4 at once | 2.13, 1.87 | 1.55, 1.39 | 1.80, 1.64 (efficiency cores) |

Confining the jobs lost to the Windows scheduler in every batch of both runs, getting 10
to 60 percent fewer jobs done a second, and CorePilot's choice of CPUs was not reliably
better than the poor one.
Two things are visible in the per-job times. A job confined to a CPU that another
program is using cannot move away from it, and the scheduler can move the unconfined
ones: in the second run the jobs on CPUs 0 and 1 took 0.65 to 1.5 s and those on CPUs 2
and 3, which nothing else was using, 0.35 to 0.40 s. And on this processor a
performance core with nothing else on it was no faster at this work than an efficiency
core (0.35 to 0.40 s a job against 0.30 to 0.38 s), so keeping jobs on the performance
cores bought nothing. What neither run shows is how the placements do on an idle
machine, which is the case they are planned for; that run is still to be done. What
they do show is that on a machine busy with other work confinement is a cost: use
`--pin off` there. Since then `--pin auto` checks what else is running and does that by
itself (see [How the hardware is used](#how-the-hardware-is-used)). Note that under WSL2
it cannot see Windows programs such as the ones in these two runs, only what runs inside
WSL.

**Skipping shapes that cannot catch up** saved nothing that could be measured here. Sweeps
of 48 jobs, run in pairs with and without `--no-predict`, plugged in:

| Workload | skipping (default) | `--no-predict` |
|---|---|---|
| Synthetic OpenMP jobs | 7.2 s | 7.8 s |
| DuckDB aggregations | 104 s, 89 s | 89 s, 85 s |
| Numba parallel loops | 61 s, 50 s | 48 s, 48 s |

Each sweep skipped one shape, `1x4`, whose trial is a single job; the differences are
within what two runs of the same sweep differ by. With five candidate shapes and trials
this short there is little to save. A machine with more shapes to compare may gain more;
none was measured. A first version went further, fitting from the first job's CPU time
how much of a job runs on one thread, and skipped three shapes of five. It predicted
DuckDB at `2x4` to do 24 to 27 jobs a minute where it measured 32 to 39, and in one full
search `2x4` came out fastest, so it was taken out in favour of the ceiling, which
cannot be wrong in that way and rules out less.

**Running short of memory**, with real jobs: 24 jobs that each stream over 300 MB, inside
a systemd scope limited to 800 MB (`MemoryHigh`), so that two fit and three do not, and
only that scope swaps.

| | Time for 24 jobs |
|---|---|
| No limit, 8 at once | 7.1 s |
| Limit, 2 at once (what fits) | 12.4 s |
| Limit, 8 at once, `--no-pressure` | none finished when stopped after 90 s (nor after 10 minutes in an earlier run) |
| Limit, 8 at once | 61 s, 43 s |
| Limit, adaptive (too few jobs to compare shapes, so `8x1`) | 45 s |

The same jobs once CorePilot also went by the size of a finished job, 48 or 24 of them:

| | Time |
|---|---|
| Limit, adaptive, 48 jobs: learns the size from its first job, drops `8x1` and `4x2` untried, runs `2x4` | 16.9 s, nothing stalled |
| Limit, fixed 2 at once, 48 jobs | 34.3 s |
| Limit, fixed 8 at once, 48 jobs, first time (starts blind, recovers, then two at once) | 70 s |
| Limit, fixed 8 at once, 24 jobs, first time | 66 s |
| The same sweep again (it remembers the size and starts two at once) | 28.4 s, nothing stalled |
| Limit, fixed 2 at once, 24 jobs | 21.0 s |

So the cost of starting too many is avoided wherever a job's size is known before many
start: in any sweep that explores, and in any sweep that has run before. It is still paid
once by a first-time sweep at a fixed shape. (It was, when these were measured. Since
running jobs are measured it is not: see "Measuring a job while it runs" below.) The rest
of this section is about that case.

Left alone, the eight jobs keep each other from finishing. With the limit lowered and the
running jobs paused, everything finishes, at three to five times the cost of having
known the right number: within the first second the eight jobs push 1.4 GB out to swap,
and all of it has to be read back as the paused jobs are continued. That is paid once in
a sweep, since the limit carries over to later waves. Two things were learnt on the way.
Holding back new jobs without pausing running ones did nothing (none of the eight had
finished after ten minutes). And the kernel's memory reading alone understates this: while
nothing was getting done it showed tasks stalled on memory 3 to 13% of the time and on
the disk 70 to 90%, which is why disk stalls count while pages move both ways.

**Control groups.** Two questions, each measured with real jobs.

Does reading the jobs' own pressure keep another program's swapping from being taken for
theirs? 32 CPU-bound jobs that need almost no memory, 8 at once, while three processes in
a memory-limited scope of their own swap without pause beside them (the machine as a whole
then reports tasks stalled on memory 5 to 6% of the time and on the disk about 40%):

| | Time for 32 jobs |
|---|---|
| Nothing beside them, with groups and with `--no-cgroup` | 7.0 s, 7.0 s and 7.1 s |
| Beside the swapping program, each job in a group | 12.9 s, 13.2 s; jobs at once never lowered, own memory and disk stalls 0% |
| Beside the swapping program, `--no-cgroup` | 42.6 s, 42.8 s; jobs at once lowered from 8 to 1, 7 jobs paused |

Without groups the sweep took the other program's stalls for its own and ran one job at
a time for no reason, three times slower. (The 13 s against 7 s is the other program's
real cost: it and the kernel's swapping use the CPUs too.)

Does it change anything when the sweep's own jobs are short of memory? The 24 jobs of
300 MB under the 800 MB limit again, 8 at once, first time: 56.6 s and 62 s with signals
and the machine's readings, 59.6 s and 56.1 s with groups, the freezer and the jobs' own
readings. No difference: the group's readings set off the same response, and the cost is
still the pages pushed out in the first second. What does make a difference there is not
starting the eight together:

**Measuring a job while it runs.** The same 24 jobs of 300 MB under the 800 MB limit, a
sweep seen for the first time, told to run 8 at once:

| | Time for 24 jobs |
|---|---|
| Each job in a group: one is started and measured, then two at a time | 11.2 s, 12.8 s, 12.6 s, 12.3 s, 13.0 s, 13.2 s; nothing stalled, nothing paused |
| No groups: the same, read from `/proc` (another day) | 10.5 s, 10.5 s, 11.7 s, 11.6 s, 11.8 s; nothing stalled, nothing paused. With groups the same day: 11.7 s |
| Jobs not measured: all eight start, then pressure control | 46.1 s, 47.6 s |
| Told to run 2 at once, which is what fits | 12.7 s, 13.0 s |

So the first wave of a first-time sweep now costs what it would have cost had the right
number been given. Three things were learnt on the way. Pausing cannot do this alone: one
of these jobs holds 276 MB 78 ms after it starts, so eight started together are past the
limit before the first reading. A job read too soon says nothing: in one run the first
job was read 20 and 40 ms after a cold start, held next to nothing yet, the other seven
were let go, and the sweep took 33.9 s; since then a job's size is believed only once it
has used a twentieth of a second of CPU time or is a second old. (At first that was not
asked of a job that seemed to have stopped growing. Sixteen jobs of 150 MB under a 400 MB
limit that slept for half a second before they started were then all let go, stalled, and
took 11.8 to 14.0 s; now none stalls and they take 6.5 to 6.7 s.) And moving a new process
into its group cost about 20 ms each time jobs were started (the kernel waits for every
CPU to pass a quiet point); jobs are now born in their group instead. Later, for `/proc`:
adding up what each process says it holds is wrong for programs that fork. One process
holding 400 MB with four forked workers adds up to 2020 MB; the kernel's figures that
split shared memory add up to 406 MB. They take about 1 ms to read for a process of that
size, against 0.02 ms, and are read only where a job has more than one sizeable process.

**Jobs of uneven size.** How many fit used to be judged by the largest job ever seen, so
one huge job slowed the whole rest of its sweep. Both rules under the 800 MB limit, told to
run 8 at once, each job in a group (same night, two to four runs each except where one
is given):

| Sweep | By the largest job | By what is running and the usual size |
|---|---|---|
| 47 jobs of 50 MB, one of 600 MB | 37.5 s | 12.2 s, 13.0 s |
| 36 jobs of 50 MB, four of 500 MB, three of those in a row | 24.0 s, 23.6 s, 24.3 s | 18.0 s, 21.9 s, 18.7 s, 21.0 s |
| 21 jobs, each larger than the last, 40 to 340 MB | 4.0 s, 4.4 s, 3.7 s | 4.4 s, 3.7 s, 3.6 s, 4.4 s |
| 32 jobs of 100 MB | 6.6 s, 6.4 s, 7.4 s | 7.5 s, 6.9 s, 6.5 s, 6.4 s |

The price is that a huge job is a surprise again each time: several in a row still stalled
on memory for a moment, which the old rule avoided by running everything one at a time. A
first version took the usual size from the last 32 jobs and started them all together; it
needed 9.8 s for the jobs of growing size, because the estimate lagged behind them.

**A huge job first.** An adaptive sweep used to drop the shapes that would not fit its first
job for good. Old and new in turns, first-time sweeps under the 800 MB limit, mean and range
of four runs each (eight in the first row); the small jobs are three fifths serial where
nothing else is said:

| Sweep | Dropped for good | Coming back |
|---|---|---|
| One job of 600 MB, then 47 small ones | 23.7 s (21.7 to 26.2) | 13.4 s (11.5 to 17.4) |
| The same with 119 small ones | 55.4 s (53.9 to 57.7) | 24.4 s (21.8 to 26.9) |
| Eight times one of 300 MB and five small ones | 15.2 s (14.8 to 15.7) | 10.9 s (8.7 to 12.0) |
| Sixteen times one of 300 MB and two small ones | 18.8 s (14.7 to 21.8) | 19.4 s (17.0 to 21.0) |
| Six Python jobs of 500 MB, then 42 of 50 MB | 12.0 s (11.6 to 12.6) | 12.1 s (11.9 to 12.6) |
| One job of 600 MB, then 47 that stream over 50 MB | 7.9 s (6.6 to 9.3) | 9.2 s (8.2 to 11.0) |
| 48 jobs of 300 MB | 6.9 s (6.5 to 7.3) | 6.6 s (6.1 to 7.2) |

Where one job at a time is as good as any other shape, as with the jobs that stream over
memory, measuring the others is time lost: the price every sweep without a huge job pays.

**Jobs that grow slowly.** Python jobs that take four seconds to come to 320 MB, eight of
them, 800 MB limit. Some load their data steadily; others work for a second and a half on
30 MB first:

| | Steadily | After a quiet start |
|---|---|---|
| Told to run 2 at once, which is what fits | 18.0 s | 18.0 s |
| First time, told to run 8 at once | 19.6 s, 22.8 s, 24.5 s | 21.0 s, 20.2 s, 27.2 s |
| Again, when the usual size is known | 18.1 s | 20.1 s, 21.5 s, 11.7 s, 16.4 s |

The first job's size says little here: while Python loads its libraries it holds next to
nothing and hardly grows. The others are let go, outgrow the memory, stall, and are paused;
every job finishes, in up to half as much time again. Two remedies were tried and left out.
Looking ten seconds ahead of a growing job instead of one made no difference (21.4 to
27.9 s). Setting aside the usual size for a job that has stopped growing early ended the
stalls of a sweep that comes back, but not its cost: 17.4 s on average for eight jobs either
way, and 8.6 s against 7.5 s for four, because quiet starts can well overlap with other jobs.

**One job too many.** A first-time sweep sometimes starts one to three jobs more than fit and
pauses them a moment later. Traced, this has two causes: the growth of the first job is taken
from its last two readings, a fiftieth of a second apart, in which a job that grows in steps
often does not grow at all; and a job counts as grown up when it gains less than 5% and 4 MB
in a fifth of a second, which for a small one is still nearly 20 MB a second. Measuring growth
over a fifth of a second and allowing 1% and 1 MB cut the short sweeps with a pause, on a busy
machine, from 29 to 7 of 32. It was left out all the same, because it holds jobs back longer.
First-time sweeps told to run 8 at once, 800 MB limit, mean and worst:

| | As it is | With both changed |
|---|---|---|
| Python jobs that come to 300 MB in steps, two fit, 23 runs each | 7.6 s, 14.3 s | 7.4 s, 8.1 s |
| The same with 100 MB, six fit, 10 runs each | 6.2 s, 6.6 s | 6.7 s, 6.9 s |
| The same with 500 MB, one fits, 6 runs each | 9.9 s, 10.6 s | 10.1 s, 11.0 s |

So the rare slow run (4 of the 23 took over 10 s) goes away, and most others take half a
second to a second longer. Changing only the first of the two did no better, and letting one
second job start early made jobs that fill their memory at once slower (6.2 s against 3.5 s).

What it costs where memory is plentiful: nothing that could be measured for jobs that
start working at once (400 jobs that do nothing: 0.25 to 1.07 s with groups, 0.29 to
0.90 s without, run in turns). A sweep whose first job does nothing at first waits for it,
for a second at most: 64 jobs of `sleep 0.2`, 8 at once, took 1.86 to 1.88 s with groups
and 1.65 s without, the first of them running alone.

`--job-memory 64M` on four jobs, one of which needs 200 MB: that one was stopped by the
kernel and named, the other three ran, in 0.1 s all told.

To repeat the sweeps (any Python with the three libraries will do):

```bash
PYTHON=/path/to/venv/bin/python build/corepilot sweep --jobs examples/xgb_sweep.json
```

## Testing

```bash
make check                                   # unit tests: fake machines, placement, detection, executor
PYTHON=/path/to/python scripts/e2e.sh        # end to end, on real jobs
```

`scripts/e2e.sh` runs the real binary and checks what happened: what a job actually sees
for its thread variables and CPU set, a restricted affinity mask, a cgroup CPU quota (in a
systemd user scope), the JSON report, warm starts, joblib nesting, each runtime it can find
(Polars, PyTorch, TensorFlow, R, Julia, a JVM, Go, Rust, CMake) reporting the thread count
it was given, the energy of a sweep, that jobs are left unpinned beside busy loops on half
the CPUs, that a shape which cannot catch up is skipped, that a sweep runs fewer jobs at
once and pauses running ones while a stand-in for the kernel's pressure files reports
stalls on memory, that inside a memory-limited systemd scope shapes too big to fit are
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

To run the real binary on kinds of machine this one is not, `scripts/vm_test.sh` boots
three emulated ones in QEMU: two sockets of four cores with two threads a core and a NUMA
node per socket, one such socket, and four sockets of two cores. Each is a Linux kernel
with a small memory-only system holding `build/corepilot`, `build/burn` and a shell.
Inside, `corepilot` plans and runs jobs in several shapes; each job reports the CPUs the
kernel confines it to, and the script compares them with the plan. Being root in there,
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
[Measured on this machine](#measured-on-this-machine); plug it in and leave it idle):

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
| Topology-aware placement | Planned for the machines above, and checked by hand and in the end-to-end suite on real SMT, hybrid, multi-socket and many-node layouts. **Not shown to be faster on real cores.** The two measurements there are, on the development laptop from Windows with other programs using half or more of the CPUs, had confined jobs getting 10 to 60 percent less done a second than jobs left to the scheduler (see [Measured on this machine](#measured-on-this-machine)); an idle machine has not been measured. The `corepilot` binary itself has placed jobs on SMT and multi-socket machines only in emulation: `scripts/vm_test.sh` boots a kernel on two sockets with SMT, one socket with SMT and four sockets, and every job there is confined by the kernel to the CPUs planned for it. That shows the placement working, not how fast it is. Following those measurements, `--pin auto` leaves jobs unpinned while other programs are using a tenth or more of the CPUs; that is checked with real busy loops in the end-to-end suite and in the emulated machines, and its effect on speed is not measured. An adaptive or grid sweep now also measures the chosen shape pinned and unpinned and keeps what is faster, so pinning no longer rests on the assumption; on this machine's virtual CPUs the two came out within 3% in three sweeps and 11% in favour of unpinned in one |
| Application detection and environment | Works; checked on the real thing for XGBoost, scikit-learn, NumPy, Polars, PyTorch, TensorFlow, R with data.table, Julia, the JVM, Go, Rust with Rayon, LightGBM, Numba, CMake, make and plain Python: each job reported the thread count it was given, or kept that many cores busy; and for CatBoost and DuckDB, which read no variable, with a script that passes on `COREPILOT_THREADS`. **Not run:** MPI, and a Cargo build obeying `CARGO_BUILD_JOBS` (the variable is set; its effect was not observed) |
| Time, CPU time, memory, context switches, page faults | Works everywhere (wait4 rusage) |
| Hardware counters (cycles, instructions, cache and branch misses) | Implemented, including one event per PMU on hybrid CPUs. **Cannot be run under WSL2:** the hypervisor hides the counters (the CPU itself reports none through CPUID), and nothing inside the VM changes that. Checked by the end-to-end tests on a virtual machine of GitHub's with an Intel Xeon that shows its counters (others of theirs do not): twice the work takes twice the instructions, and two threads sharing it are both counted. **Not tested:** hybrid CPUs. The software events, which use the same machinery, are tested |
| Energy | RAPL counters and the battery gauge. The battery path is measured for real on the development laptop and agrees with Windows' own reading; **the RAPL path is tested only against a synthetic counter tree**, since WSL2 has no RAPL |
| Process control | fork/exec, process groups, pidfd + epoll, signalfd, timerfd, affinity, timeouts |
| A control group for each job | Works where systemd runs a user's units and the kernel has cgroup v2 with `cgroup.kill` (Linux 5.14); tested under WSL2 with systemd 255, in the suites and with real jobs, and in the suites from a login session of a native Ubuntu 24.04 on a virtual machine of GitHub's (there only if the user lingers); see [Measured on this machine](#measured-on-this-machine). **Not tested:** a `Delegate=yes` system service, older systemd. Without any of these a sweep works as before |
| Adaptive sweep, grid, fixed | Works |
| Skipping shapes that cannot catch up | Works, and saves little here: see [Measured on this machine](#measured-on-this-machine) |
| No more jobs at once than fit in free memory | Works from the first finished job on, and from the start for a sweep that has run before or that explores; tested with real jobs inside a memory-limited systemd scope. A first-time sweep at a fixed shape measures its first job before starting the rest |
| Measuring a job's memory while it runs | Works, from the job's control group or from `/proc`; tested both ways with real jobs and in the suites. The first job is measured before the rest start; a job that takes more than a second or so to show its size is not caught that way, only by the pausing that follows. Jobs that take seconds to load their data cost a first-time sweep up to half as much time again (measured). **Not tested:** the whole machine short of memory |
| `--job-memory` | Works where each job has a control group and the user's groups may account for memory; refused elsewhere |
| Fewer jobs at once under memory pressure | Works on a kernel with pressure stall information; tested with real jobs made to swap inside a memory-limited systemd scope (see [Measured on this machine](#measured-on-this-machine)), and in the suites against stand-in pressure files. **Not tested** with the whole machine short of memory, nor with jobs that react badly to being paused |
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
  job is confined to means little. Confinement still tells each runtime how many CPUs it
  has. `COREPILOT_SYSROOT` (see [Testing](#testing)) shows what would be planned on the
  real processor.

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
tests/unit_tests.cpp unit tests
tests/machines/      processors described from real hardware
scripts/compare.sh   strategy comparison
scripts/e2e.sh       end-to-end checks on real jobs
scripts/fetch_hwloc_machines.sh, check_machines.py
                     compare hardware discovery with hwloc on its saved real machines
scripts/vm_test.sh   run the real binary on emulated SMT and multi-socket machines
tests/vm/            what goes into those machines: init, the test script, the packer
```
