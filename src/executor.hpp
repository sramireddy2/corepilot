#pragma once
// Runs batches of jobs at a given configuration: a single-threaded epoll loop over
// pidfds (job exits), a signalfd (Ctrl-C, SIGTERM, SIGHUP) and a timerfd (timeouts, progress).

#include <cstddef>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <signal.h>

#include "apps.hpp"
#include "cgroup.hpp"
#include "config.hpp"
#include "energy.hpp"
#include "jobs.hpp"
#include "placement.hpp"
#include "pressure.hpp"
#include "process.hpp"
#include "topology.hpp"

namespace corepilot {

enum class PinMode {
  Auto,  // leave jobs to the kernel scheduler until confining them was measured to be faster
  On,    // confine each job to its own CPUs, also when oversubscribed
  Off,   // leave everything to the kernel scheduler, and do not measure
};

// The CPU sets jobs of this shape would be confined to, after applying the pin mode.
Placement resolve_placement(const Topology& topo, ExecConfig cfg, PinMode pin);

// How many jobs of this size fit in `free_kb` of memory at once, with 15% kept back
// because the next job may be larger. At least one; 0 if either is unknown.
int jobs_that_fit(uint64_t free_kb, long job_kb);

// The size to expect of the next job, given those of others: three quarters of them were
// no larger. So a few huge jobs among many small ones do not set it, and in a sweep where
// large ones are common it is that of a large one. 0 if there are none.
long typical_job_size(std::vector<long> sizes_kb);

// The environment a job runs with: the job file's own variables, then the thread counts
// and runtime policies for this shape.
std::vector<std::pair<std::string, std::string>> job_environment(const JobSet& jobs, const AppReport& apps,
                                                                 const EnvContext& ctx);

struct ExecOptions {
  PinMode pin = PinMode::Auto;
  AppReport apps;         // what the jobs were detected to be; steers their environment
  double timeout_s = 0;   // per job; 0 means no limit
  std::string log_dir;    // job output goes to <log_dir>/job-NNNN.log; empty discards it
  bool perf = true;
  bool progress = true;   // live status line when stderr is a terminal
  EnergyMeter* energy = nullptr;  // sampled while jobs run, if given
  // Run fewer jobs at once while the kernel reports tasks stalled on memory (see
  // pressure.hpp). The readings come from `pressure_dir`, or the usual place if empty.
  bool heed_memory_pressure = true;
  std::string pressure_dir;
  MemoryGovernor::Params pressure;
  // Memory the jobs can have without swapping (Topology::memory_headroom_bytes, read
  // before any job runs); 0 if unknown. Once a job has finished and its size is known, no
  // more jobs are started at once than fit, unless `fit_to_memory` is off. Jobs already
  // running are left alone: only real pressure pauses a job.
  uint64_t memory_free_kb = 0;
  bool fit_to_memory = true;
  // What a job of this sweep used the last time it ran, if that is remembered: stands in
  // for a job's size until one has finished here.
  long expected_job_kb = 0;
  // The sweep's control groups, if it has them (see cgroup.hpp): each job then runs in a
  // group of its own, is paused by freezing it and stopped by killing it, and pressure is
  // read for the jobs alone.
  SweepCgroup* cgroup = nullptr;
  // If positive, no job may use more memory than this: one that needs more is killed by
  // the kernel, alone, and counts as failed. Needs `cgroup`, with memory accounting.
  uint64_t job_memory_limit_kb = 0;
};

struct JobResult {
  size_t job = 0;
  ExecConfig cfg;
  std::string phase;
  ExitStatus status;
  bool timed_out = false;
  bool over_memory = false;  // killed for needing more than the limit on a job's memory
  std::string error;  // set when the job could not be started at all

  bool ok() const { return error.empty() && !timed_out && status.ok(); }
};

struct WaveStats {
  ExecConfig cfg;
  size_t launched = 0;
  size_t succeeded = 0;
  size_t failed = 0;
  double wall_s = 0;
  double cpu_s = 0;
  long max_rss_kb = 0;  // largest single job
  bool pinned = false;
  bool abandoned = false;           // the wave ran past its time limit and was cut short
  bool stopped_early = false;       // the caller asked to stop starting new jobs
  std::vector<size_t> unfinished;   // jobs that were cut short or never started; run them again
  PerfSample perf;
  double energy_j = -1;             // energy used during the wave; negative if not measured
  int fewest_at_once = 0;           // lowest limit on jobs at once set for memory pressure; 0 if never lowered
  int paused = 0;                   // times a running job was paused to get down to that limit
  int memory_fit = 0;               // if memory held this wave back, the fewest jobs at once it did so at; else 0
  double memory_stall = 0;          // largest share of an interval with tasks stalled on memory
  int paused_for_use = 0;           // times a running job was paused because the jobs' measured memory outgrew what was free
  size_t over_memory = 0;           // jobs killed for needing more than the limit on a job's memory

  size_t completed() const { return succeeded + failed; }
  double throughput() const { return wall_s > 0 ? static_cast<double>(succeeded) / wall_s : 0.0; }
};

struct WaveOptions {
  // If positive and the wave is still running after this long, its running jobs are
  // killed and reported in `unfinished` instead of as results.
  double give_up_after_s = 0;

  // Called after each job finishes with the wave's stats so far and its elapsed time.
  // Returning true stops new jobs from starting; running ones finish normally and the
  // rest are reported in `unfinished`.
  std::function<bool(const WaveStats&, double)> stop_early;
};

class Executor {
 public:
  Executor(const Topology& topo, const JobSet& jobs, ExecOptions options);
  ~Executor();
  Executor(const Executor&) = delete;
  Executor& operator=(const Executor&) = delete;

  // Runs the given jobs with at most cfg.workers at a time and returns when all are done.
  // After an interrupt, jobs not yet started are skipped.
  WaveStats run_wave(ExecConfig cfg, std::span<const size_t> job_ids, std::string_view phase,
                     const WaveOptions& wave = {});

  // How later waves place their jobs.
  void set_pin(PinMode pin) { opts_.pin = pin; }

  // The most memory any job so far has used or, still running, been seen to hold.
  long largest_job_kb() const { return largest_job_kb_; }
  // The size to expect of a job, going by the last ones that finished (or, before any has,
  // by an earlier sweep), and how many such jobs fit at once; 0 while unknown.
  long typical_job_kb() const {
    return finished_kb_.empty() ? opts_.expected_job_kb
                                : typical_job_size({finished_kb_.begin(), finished_kb_.end()});
  }
  int memory_fit() const { return jobs_that_fit(opts_.memory_free_kb, typical_job_kb()); }

  // Where pressure is read: the stand-in directory if one is set, else the jobs' control
  // group if there is one, else the whole machine.
  PressureSource pressure_source() const;

  bool interrupted() const { return interrupted_; }
  const std::vector<JobResult>& results() const { return results_; }

  void set_total(size_t total) { total_ = total; }
  void clear_status();  // erase the live status line before printing something else

 private:
  struct Running {
    Child child;
    size_t job = 0;
    double kill_at = 0;  // when to escalate to SIGKILL; 0 if not scheduled
    bool timed_out = false;
    bool abandoned = false;  // killed because its wave was given up on
    bool paused = false;     // stopped (SIGSTOP) until memory pressure eases
    double paused_at = 0;
    double paused_s = 0;     // time spent paused so far; does not count towards a timeout
    std::string cgroup_dir;  // its control group; empty if it has none
    bool frozen = false;     // paused by freezing that group, not by SIGSTOP
    long use_kb = -1;        // memory it holds, as last read; negative if never read
    long peak_kb = 0;        // the most it was seen to hold
    double read_s = 0;       // when it was last read
    int readings = 0;        // times it was read while running
    long long cpu_usec = 0;  // CPU time it had used when last read (read only while the others wait for it)
    double rate_kb_s = 0;    // how fast it grew between the last two readings
    long steady_from_kb = -1;  // what it held when it last grew noticeably,
    double steady_since = 0;   // and when that was
    bool settled = false;      // it has shown its size and stopped growing
  };

  // Whether the memory of running jobs is read as they run.
  bool measures_jobs() const { return opts_.fit_to_memory && opts_.memory_free_kb > 0; }
  // Whether this one's is read from its control group; if not, from /proc.
  bool measured_by_group(const Running& r) const {
    return !r.cgroup_dir.empty() && opts_.cgroup && opts_.cgroup->accounts_memory();
  }

  void pause_job(Running& r);
  void resume_job(Running& r);
  void kill_job(Running& r);  // the whole job: its process group, and its control group if it has one

  Running launch(size_t job, ExecConfig cfg, const std::vector<int>* cpus,
                 const std::vector<std::pair<std::string, std::string>>& env);
  void on_signal(std::vector<std::optional<Running>>& slots);
  void on_tick(std::vector<std::optional<Running>>& slots);
  void draw_status(ExecConfig cfg, std::string_view phase, size_t running, size_t wave_done, double wave_start);

  const Topology& topo_;
  const JobSet& jobs_;
  ExecOptions opts_;
  UniqueFd epoll_fd_, signal_fd_, timer_fd_;
  sigset_t old_mask_{};
  std::vector<JobResult> results_;
  size_t total_ = 0;
  bool interrupted_ = false;
  bool tty_ = false;
  bool status_shown_ = false;
  double last_energy_sample_s_ = 0;
  std::optional<MemoryGovernor> governor_;  // one for all waves: a lowered limit carries over
  long largest_job_kb_ = 0;
  std::deque<long> finished_kb_;  // sizes of the last jobs that finished (kSizesKept of them)
  // Whether a job's size is known well enough to start as many as fit: one has finished,
  // the size is remembered, or a running one has stopped growing. Until then, where jobs
  // can be measured as they run, one is started first and the rest wait for it.
  bool size_known_ = false;
  double first_start_s_ = 0;  // when that first job started
  double proc_read_after_s_ = 0;  // /proc is not read for the jobs' memory before this
};

}  // namespace corepilot
