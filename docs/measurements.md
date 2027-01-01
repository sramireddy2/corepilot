# Measurements

What CorePilot was measured to do, and what was tried and left out. The [README](../README.md#measured) has the short version.

The development machine is WSL2 on an Intel Core Ultra 7 258V, which Linux sees as 8
identical virtual CPUs. A VM makes spin-waiting cost more than it does on bare metal,
because the host can take a virtual CPU away while a thread spins on it. Expect the same
direction on a dedicated Linux machine, and a smaller size.

- [Whole sweeps](#whole-sweeps)
- [Single effects](#single-effects)
- [More runtimes](#more-runtimes)
- [Energy](#energy)
- [The processor behind the VM](#the-processor-behind-the-vm)
- [Other people's machines](#other-peoples-machines)
- [Placements on the laptop's real cores](#placements-on-the-laptops-real-cores)
- [Skipping shapes that cannot catch up](#skipping-shapes-that-cannot-catch-up)
- [Running short of memory](#running-short-of-memory)
- [Control groups](#control-groups)
- [Measuring a job while it runs](#measuring-a-job-while-it-runs)
- [Jobs of uneven size](#jobs-of-uneven-size)
- [A huge job first](#a-huge-job-first)
- [Jobs that grow slowly](#jobs-that-grow-slowly)
- [One job too many](#one-job-too-many)
- [A simulation with its own pool](#a-simulation-with-its-own-pool)

## Whole sweeps

Whole sweeps of the scripts in `examples/python` (NumPy 2.5, scikit-learn 1.10,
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

## Single effects

Single effects, each measured on its own:

| Effect | Without | With |
|---|---|---|
| OpenMP spin-waiting, 2 jobs x 4 threads, 24 jobs (`burn --mode omp`) | 46.7 s and 9.6 s in two runs | 5.1 s and 5.1 s (`OMP_WAIT_POLICY=passive`) |
| Same, 8 jobs x 8 threads on 8 CPUs, 12 jobs | 2 min 59 s | 2.2 s and 2.7 s |
| OpenBLAS spin-waiting, one NumPy job at 8 threads | 0.85 to 1.9 s, 4 to 13 s of CPU time | 0.47 to 0.56 s, 0.9 s of CPU time (`OPENBLAS_THREAD_TIMEOUT=4`) |
| joblib inside a job given 4 threads | 4 workers x 4 threads when the thread variables are exported | 4 workers x 1 thread |
| Confining jobs to CPUs, 16 interleaved pairs (XGBoost and NumPy, two shapes each) | 7.7 to 40.7 s unpinned | 7.8 to 38.1 s pinned: no measurable difference on this VM |

The last row was once the reason to confine jobs by default: it cost nothing measurable on
this VM. On the laptop's real cores it did cost something, and jobs are now confined only
where a sweep has measured that it helps (see
[Placements on the laptop's real cores](#placements-on-the-laptops-real-cores)).

## More runtimes

Each was run on the real thing. First, what a job reported about itself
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

## Energy

Energy, from the battery (whole machine), 64 CPU-bound jobs of `burn --mode cpu`:

| Shape | Time | Energy | Average power | Per job |
|---|---|---|---|---|
| 8 jobs at once | 3 min 07 s | 5.09 kJ | 27.2 W | 80 J |
| 4 jobs at once | 4 min 19 s | 7.55 kJ | 29.1 W | 118 J |

On battery this laptop draws about the same whether four or eight cores are busy, so the
shape that finishes first is also the one that uses least energy. The scaled reading
matched what Windows reports for the same battery (29.06 W here, 29.061 W there).

## The processor behind the VM

Windows reports four performance cores (2.5 MB of L2
each, one 12 MB L3 between them) and four efficiency cores that share a single 4 MB L2 and
have no L3. That description is kept in `tests/machines/`. Planning against it found a
bug: the efficiency cores were being grouped under the performance cores' L3. They are now
a group of their own, so two 4-thread jobs get CPUs 0-3 and 4-7, and four single-threaded
jobs stay on the performance cores. Jobs could not be run that way, only planned: under
WSL2 the virtual CPUs are not tied to physical cores.

## Other people's machines

The hwloc project keeps copies of `/sys` and `/proc` from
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
[Testing](../README.md#testing)), which shows the kernel confining each job as planned and nothing
about speed.

## Placements on the laptop's real cores

WSL2 cannot place a job on a real core, so
`tools/windows_placement_compare.ps1` does it from Windows: it runs batches of equal
jobs with each job's threads confined to the CPUs CorePilot plans for this processor,
then the same batch left to the Windows scheduler, then on a deliberately poor choice of
CPUs. It has been done four times, the last on a nearly idle machine. The first two runs went
twice through the batches. First on battery at 19% with Windows' energy saver on and other
programs using about half the CPUs. Seconds for the batch, both passes:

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

Confining the jobs lost to the Windows scheduler in every batch of these two runs, getting 10
to 60 percent fewer jobs done a second, and CorePilot's choice of CPUs was not reliably
better than the poor one.
Two things are visible in the per-job times. A job confined to a CPU that another
program is using cannot move away from it, and the scheduler can move the unconfined
ones: in the second run the jobs on CPUs 0 and 1 took 0.65 to 1.5 s and those on CPUs 2
and 3, which nothing else was using, 0.35 to 0.40 s. And on this processor a
performance core with nothing else on it was no faster at this work than an efficiency
core (0.35 to 0.40 s a job against 0.30 to 0.38 s), so keeping jobs on the performance
cores bought nothing.

The third run was the quietest, and the most careful: plugged in, eight rounds, the batches
in a fresh random order each round. Other programs were using 19 to 33 percent of the CPUs,
most of it one long-running program with a single busy thread: before the rounds CPU 1 was
busy 61 to 78 percent of the time, CPU 2 39 to 63 percent and the others mostly under 25.
Median seconds for the batch, and the median over the rounds of pinned against unpinned in
the same round:

| Batch | CorePilot's CPUs | Left to Windows | Poor choice | Pinned against unpinned |
|---|---|---|---|---|
| 16 jobs, 4 at once, 1 thread | 1.06 | 0.89 | 0.91 (efficiency cores) | 21% longer, in 8 of 8 rounds |
| 8 jobs, 2 at once, 4 threads | 1.33 | 1.13 | 1.24 (each job on both kinds) | 16% longer, 8 of 8 |
| 12 jobs, 4 at once, 2 threads | 0.94 | 0.89 | 0.97 (each job on both kinds) | 8% longer, 6 of 8 |
| 16 jobs, 8 at once, 1 thread | 0.70 | 0.59 | | 17% longer, 8 of 8 |
| 12 memory-bound jobs, 4 at once | 1.11 | 1.10 | 1.25 (efficiency cores) | 3% longer, 5 of 8 |

One CPU's worth of other work was enough. The compute jobs whose CPUs included CPU 1 took 15 to
35 percent longer than unpinned ones, and the batch waits for them. Pinned jobs clear of both
CPUs took between 8% less and 5% more time than unpinned ones, which had to share all the CPUs
with that program.

The fourth run is the one the placements are planned for: that program gone, file syncing
off, plugged in, and the CPUs 11 to 14 percent busy when it started. Before each of its twelve
rounds they were 12 to 28 percent busy, with no program that stood out. Medians again:

| Batch | CorePilot's CPUs | Left to Windows | Poor choice | Pinned against unpinned |
|---|---|---|---|---|
| 16 jobs, 4 at once, 1 thread | 0.96 | 0.90 | 0.84 (efficiency cores) | 8% longer, in 9 of 12 rounds |
| 8 jobs, 2 at once, 4 threads | 1.14 | 0.98 | 1.10 (each job on both kinds) | 21% longer, 11 of 12 |
| 12 jobs, 4 at once, 2 threads | 0.90 | 0.76 | 0.85 (each job on both kinds) | 20% longer, 12 of 12 |
| 16 jobs, 8 at once, 1 thread | 0.56 | 0.48 | | 18% longer, 11 of 12 |
| 12 memory-bound jobs, 4 at once | 1.08 | 1.02 | 1.15 (efficiency cores) | 4% longer, 7 of 12: could be chance |

What was left of other work does not explain it: in the quieter half of the rounds pinned jobs
still took 3 to 20 percent longer. Nor was CorePilot's choice of CPUs the best there is. Four
single-threaded jobs were 9% faster on the efficiency cores than left to Windows, and 8%
slower on the performance cores that CorePilot picks for them.

So on this laptop confinement is a cost, busy or idle. These are synthetic jobs under the
Windows scheduler; the Linux one on real cores, and machines with several sockets or NUMA
nodes, have not been measured. Since this run `--pin auto` leaves jobs to the kernel unless a
sweep measures that confining them is faster (see
[How the hardware is used](../README.md#how-the-hardware-is-used)).

One comparison is not enough for that. Under WSL2, where a virtual CPU is not tied to a core
and pinning should make no difference, the two batches of the check differed by up to 15%
either way. Asked once, pinned jobs were more than 5% faster in 6 of 18 sweeps; asked in 30
more, in 12. Done again the other way round, none of those 12 held, so the check asks twice.

## Skipping shapes that cannot catch up

Skipping shapes that cannot catch up saved nothing that could be measured here. Sweeps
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

## Running short of memory

Running short of memory, with real jobs: 24 jobs that each stream over 300 MB, inside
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

## Control groups

Two questions, each measured with real jobs.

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

## Measuring a job while it runs

The same 24 jobs of 300 MB under the 800 MB limit, a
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

## Jobs of uneven size

How many fit used to be judged by the largest job ever seen, so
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

## A huge job first

An adaptive sweep used to drop the shapes that would not fit its first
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

## Jobs that grow slowly

Python jobs that take four seconds to come to 320 MB, eight of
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

## One job too many

A first-time sweep sometimes starts one to three jobs more than fit and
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

## A simulation with its own pool

Someone's real work instead of an example: a Python simulation that makes up many data sets
and fits scikit-learn logistic regressions to each, in a `multiprocessing` pool of 6. Its
workers left the libraries at their defaults, 8 threads each on 8 CPUs.

One data set alone, under WSL2:

| Library threads | Time | CPU time |
|---|---|---|
| 1 | 6.2 s | 7.5 s |
| 2 | 6.8 s | 14.4 s |
| 8, the default | 22.7 s | 145.6 s |

Then 24 of them, under WSL2 on battery:

| How they were run | Time |
|---|---|
| The script as it was, pool of 6 | not finished when stopped at 445 s |
| The same with `OMP_NUM_THREADS=1` | 58.2 s |
| Pool of 8 with `OMP_NUM_THREADS=1` | 60.3 s |
| `corepilot sweep`, each data set a job of its own, two runs | 56.6 s and 65 s |

Both sweeps used `8x1` without a search, because 24 jobs are too few for one. The second
also made the pinning check, which had pinned jobs 15% slower.

So all of the gain comes from one thread for each worker, and the script can see to that
itself: `threadpool_limits(1)` in the pool's initializer. Six runs covering every kind of
simulation in the script gave 821 values, all exactly equal with the limit and without.

On Windows itself, without WSL2, the same change to the script gains much less. The same 24
data sets, pool of 6, old and new in turns, plugged in, with other programs using about a
quarter of the CPUs when it began:

| Round | As it was | One thread each |
|---|---|---|
| 1 | 137 s | 104 s |
| 2 | 122 s | 105 s |
| 3 | 118 s | 99 s |
| Mean | 126 s | 103 s |

That is 18% less time. Why Windows suffers so much less was not looked into. Threads
spinning on virtual CPUs that the host takes away, described at the top, is a likely part of
it; the libraries are probably built differently there as well. The times of the two systems
should not be compared with each other: the power supply and the load differed.
