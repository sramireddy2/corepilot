#pragma once
// Choosing an execution configuration by measuring real batches of the user's jobs.
//
// Successive halving: every candidate runs one "wave" of jobs (as many jobs as it has
// workers), the slower half is dropped, the survivors run twice as many waves, and so on
// until one is left or the exploration budget is spent. Every job run while exploring is
// one of the user's real jobs, so finished work is never thrown away; the cost of
// exploring is the time spent at configurations that turn out to be slower. The caller
// bounds that cost by abandoning a trial that is already far behind the best one.

#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <vector>

#include "config.hpp"
#include "topology.hpp"

namespace corepilot {

// Which shapes are worth measuring on a machine. A "budget" is a total number of threads
// running at once; each budget corresponds to a way of using the hardware.
struct ShapeSpace {
  struct Budget {
    int threads = 0;
    std::string what;  // e.g. "one thread per physical core"
  };
  std::vector<Budget> budgets;     // most promising first
  std::vector<int> thread_counts;  // per-job thread counts that line up with the hardware
  bool single_threaded = false;    // the jobs cannot use a second thread: vary only the job count
};

// Budgets taken from the topology: every hardware thread, one thread per physical core,
// the performance cores alone, and half the cores (which can win when jobs are limited
// by memory bandwidth or cache, not by core count). All capped by the cgroup CPU quota.
ShapeSpace shape_space(const Topology& topo);

// Candidate (workers x threads) shapes, most promising first.
std::vector<ExecConfig> candidate_configs(const ShapeSpace& space, size_t job_count);
std::vector<ExecConfig> candidate_configs(int logical_cpus, int physical_cores, size_t job_count);

// One job measured by itself, with the machine to itself: the first trial of a search.
struct Probe {
  ExecConfig cfg;      // one worker, several threads
  double alone_s = 0;  // how long the job took
};

// A ceiling on the jobs per second of a shape: its jobs, run several at once, will not
// each be faster than the probe's job was alone. Nothing for a shape that gives a job more
// threads than the probe had, where a job might well be faster.
std::optional<double> rate_ceiling(const Probe& probe, const ExecConfig& cfg);
// Whether confining jobs to chosen CPUs pays is measured as well, once a shape is chosen:
// some jobs are run left to the kernel, then as many confined, and if that was faster both
// are done once more. This is how many jobs to run each way, each time: two waves of them
// if plenty are left, one if enough are, and none when so few remain that the answer could
// not pay for itself.
size_t pin_check_jobs(size_t jobs_left, int workers);

// Confined jobs must be clearly faster (by more than a twentieth) to be kept. Wherever it was
// measured on real cores they were slower, and they cannot move out of another program's way.
bool pinned_is_faster(double pinned_jobs_per_s, double unpinned_jobs_per_s);

struct Arm {
  ExecConfig cfg;
  size_t jobs = 0;     // jobs that completed successfully under this config
  double wall_s = 0;   // wall time spent running them
  size_t waves = 0;
  bool alive = true;
  std::string note;    // why it was dropped, if it was
  bool set_aside = false;  // not dropped for good: jobs so far were too big for it
  bool came_back = false;  // it was set aside before, and returned

  double throughput() const { return wall_s > 0 ? static_cast<double>(jobs) / wall_s : 0.0; }
  // At least two full waves of jobs: enough to trust the rate.
  bool solid() const { return jobs >= 4 && jobs >= 2 * static_cast<size_t>(cfg.workers); }
};

struct Trial {
  ExecConfig cfg;
  size_t jobs = 0;
  int round = 1;
};

class SuccessiveHalving {
 public:
  struct Params {
    size_t total_jobs = 0;
    double explore_fraction = 0.35;  // at most this share of the jobs is used to explore
    int max_rounds = 8;              // 1 gives a plain grid search
    double tie_tolerance = 0.03;     // configs this close to the best count as tied
    // Skip a shape without measuring it when its ceiling (see rate_ceiling) is this far
    // below the best rate measured. The margin allows for a job being somewhat faster on
    // fewer threads than the probe's job was on all of them.
    bool predict = true;
    double predict_margin = 0.25;
  };

  SuccessiveHalving(std::vector<ExecConfig> candidates, Params params);

  // The next measurement to run, or nullopt when exploration is over.
  std::optional<Trial> next();

  // Result of a trial: how many jobs were started, how many succeeded, and the wall time.
  void report(const ExecConfig& cfg, size_t launched, size_t succeeded, double wall_s);

  // Shapes skipped without being measured, because their ceiling was too low.
  size_t skipped_by_prediction() const { return skipped_; }

  // Replace what is known about a candidate with a larger, more trustworthy measurement.
  void replace(const ExecConfig& cfg, size_t succeeded, double wall_s);

  // The fastest live candidate other than `current`, or nullptr if none has been measured.
  const Arm* rival(const ExecConfig& current) const;

  // Remove one candidate from the running, e.g. because its trial was abandoned.
  void drop(const ExecConfig& cfg, const std::string& reason);

  // Drop candidates that run more jobs at once than memory allows.
  void prune_workers_above(int max_workers, const std::string& reason);

  // The same going by the size of the jobs so far, which may turn out not to be that of the
  // others: these candidates are only set aside.
  void set_aside_above(int max_workers, const std::string& reason);

  // Jobs are smaller than they looked: candidates set aside that run no more than this many
  // at once are back in the running, and measured if they never were. Each comes back once
  // at most, so a sweep of mixed sizes does not go back and forth. Returns how many did.
  int bring_back(int max_workers);

  // The fewest jobs at once of a candidate that could still come back; 0 if there is none.
  int fewest_set_aside() const;

  // Highest measured throughput; among near-ties, the one using the fewest threads.
  ExecConfig best() const;

  const std::vector<Arm>& arms() const { return arms_; }
  size_t budget() const { return budget_; }
  size_t jobs_used() const { return used_; }
  bool exploring() const { return !done_; }

 private:
  void queue_round();
  bool advance();
  void choose_second();
  void skip_hopeless();
  void remove_above(int max_workers, const std::string& reason, bool may_return);
  static size_t waves_in_round(int round) { return static_cast<size_t>(1) << (round - 1); }

  Params params_;
  std::vector<Arm> arms_;
  std::deque<size_t> pending_;
  size_t budget_ = 0;
  size_t used_ = 0;
  int round_ = 1;
  bool done_ = false;

  std::optional<Probe> probe_;
  bool probe_trusted_ = false;
  bool second_chosen_ = false;
  bool first_trial_seen_ = false;
  size_t skipped_ = 0;
};

}  // namespace corepilot
