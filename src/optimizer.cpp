#include "optimizer.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace corepilot {

namespace {

Arm make_arm(const ExecConfig& cfg) {
  Arm arm;
  arm.cfg = cfg;
  return arm;
}

}  // namespace

std::optional<double> rate_ceiling(const Probe& probe, const ExecConfig& cfg) {
  if (probe.alone_s <= 0 || cfg.threads > probe.cfg.threads) return std::nullopt;
  return static_cast<double>(std::max(cfg.workers, 1)) / probe.alone_s;
}
ShapeSpace shape_space(const Topology& topo) {
  ShapeSpace space;
  const int cap = topo.cpu_budget();
  const int logical = std::min(std::max(topo.logical_count(), 1), cap);
  const int physical = std::clamp(topo.physical_count(), 1, logical);
  const int fast = topo.hybrid ? topo.count(CoreKind::Performance) : 0;

  const auto budget = [&](int threads, const char* what) {
    if (threads < 1) return;
    for (const auto& b : space.budgets) {
      if (b.threads == threads) return;
    }
    space.budgets.push_back({threads, what});
  };
  if (cap < topo.logical_count()) {
    budget(logical, "the CPU time the cgroup quota allows");
  } else if (physical < logical) {
    budget(logical, "every hardware thread");
  } else {
    budget(logical, "every core");
  }
  budget(physical, "one thread per physical core");
  if (fast > 0 && fast < physical) budget(std::min(fast, cap), "performance cores only");
  budget(physical / 2, "half the cores, for jobs limited by memory bandwidth or cache");

  // Per-job thread counts that line up with the hardware: one whole cache domain, or
  // exactly the performance cores.
  const int domains = topo.llc_domains();
  if (domains > 1 && topo.physical_count() % domains == 0) space.thread_counts.push_back(topo.physical_count() / domains);
  if (fast > 1 && fast < physical) space.thread_counts.push_back(fast);
  return space;
}

std::vector<ExecConfig> candidate_configs(const ShapeSpace& space, size_t job_count) {
  const int max_workers = static_cast<int>(std::min<size_t>(job_count, 1 << 20));

  std::vector<ExecConfig> out;
  const auto add = [&](int workers, int budget) {
    workers = std::min(workers, max_workers);
    if (workers < 1) return;
    const ExecConfig cfg{workers, space.single_threaded ? 1 : std::max(1, budget / workers)};
    if (std::find(out.begin(), out.end(), cfg) == out.end()) out.push_back(cfg);
  };

  for (const auto& b : space.budgets) {
    const int budget = std::max(b.threads, 1);
    // Many single-threaded jobs first: independent jobs usually scale best that way.
    add(budget, budget);
    if (space.single_threaded) continue;
    // Then fewer jobs with more threads each, doubling the thread count, as long as the
    // shape still uses at least three quarters of the budget.
    for (int threads = 2; threads < budget; threads *= 2) {
      const int workers = budget / threads;
      if (workers * threads * 4 >= budget * 3) add(workers, budget);
    }
    for (int threads : space.thread_counts) {
      if (threads > 1 && threads < budget) add(budget / threads, budget);
    }
    add(1, budget);
  }
  return out;
}

std::vector<ExecConfig> candidate_configs(int logical_cpus, int physical_cores, size_t job_count) {
  logical_cpus = std::max(logical_cpus, 1);
  physical_cores = std::clamp(physical_cores, 1, logical_cpus);
  ShapeSpace space;
  space.budgets.push_back({logical_cpus, "every hardware thread"});
  if (physical_cores != logical_cpus) space.budgets.push_back({physical_cores, "one thread per physical core"});
  if (physical_cores / 2 >= 1 && physical_cores / 2 != logical_cpus) {
    space.budgets.push_back({physical_cores / 2, "half the cores"});
  }
  return candidate_configs(space, job_count);
}

SuccessiveHalving::SuccessiveHalving(std::vector<ExecConfig> candidates, Params params) : params_(params) {
  budget_ = static_cast<size_t>(params_.explore_fraction * static_cast<double>(params_.total_jobs));

  // Keep the candidates whose first wave fits the budget, in priority order.
  std::vector<ExecConfig> fit;
  size_t cost = 0;
  for (const auto& c : candidates) {
    const auto wave = static_cast<size_t>(c.workers);
    if (cost + wave <= budget_) {
      fit.push_back(c);
      cost += wave;
    }
  }

  if (fit.size() < 2) {
    // Too few jobs to compare anything: go with the most promising candidate.
    if (!candidates.empty()) arms_.push_back(make_arm(candidates.front()));
    done_ = true;
    return;
  }
  for (const auto& c : fit) arms_.push_back(make_arm(c));
  queue_round();
}

void SuccessiveHalving::queue_round() {
  pending_.clear();
  for (size_t i = 0; i < arms_.size(); ++i) {
    if (arms_[i].alive) pending_.push_back(i);
  }
  // Fewest workers first, so memory use per job is known before many run at once. Of the
  // shapes that run one job alone, the one with the most threads goes first when shapes
  // are to be predicted: it shows the most about how the job scales, and it is the
  // quickest of them.
  const bool probing = params_.predict && round_ == 1;
  std::sort(pending_.begin(), pending_.end(), [&](size_t a, size_t b) {
    const ExecConfig& x = arms_[a].cfg;
    const ExecConfig& y = arms_[b].cfg;
    if (probing && x.workers == 1 && y.workers == 1) return x.threads > y.threads;
    return x < y;
  });
}

void SuccessiveHalving::choose_second() {
  // After the probe, the most promising candidate (they come most promising first) runs
  // next, so that there is a real rate to hold the ceilings of the others against.
  second_chosen_ = true;
  size_t best = arms_.size();
  for (size_t i : pending_) {
    if (arms_[i].alive && arms_[i].cfg.workers > 1 && i < best) best = i;
  }
  if (best == arms_.size()) return;
  std::erase(pending_, best);
  pending_.push_front(best);
}

void SuccessiveHalving::skip_hopeless() {
  const Arm* leader = nullptr;
  for (const auto& arm : arms_) {
    if (arm.alive && arm.jobs > 0 && (!leader || arm.throughput() > leader->throughput())) leader = &arm;
  }
  if (!leader) return;
  for (size_t i : pending_) {
    Arm& arm = arms_[i];
    if (!arm.alive || arm.waves > 0) continue;
    const auto ceiling = rate_ceiling(*probe_, arm.cfg);
    if (!ceiling || *ceiling >= (1.0 - params_.predict_margin) * leader->throughput()) continue;
    arm.alive = false;
    arm.note = std::format("skipped: at most {:.1f} jobs/min ({} at a time, none faster than the {:.2f}s a job took "
                           "alone), against {:.1f} measured at {}",
                           *ceiling * 60.0, arm.cfg.workers, probe_->alone_s, leader->throughput() * 60.0,
                           leader->cfg.str());
    ++skipped_;
  }
}
bool SuccessiveHalving::advance() {
  std::vector<size_t> alive;
  for (size_t i = 0; i < arms_.size(); ++i) {
    if (arms_[i].alive) alive.push_back(i);
  }
  if (alive.size() <= 1 || round_ >= params_.max_rounds) return false;

  std::stable_sort(alive.begin(), alive.end(), [&](size_t a, size_t b) {
    return arms_[a].throughput() > arms_[b].throughput();
  });
  size_t keep = (alive.size() + 1) / 2;
  // A config that is effectively tied with the leader is never dropped on throughput:
  // best() settles ties in favour of fewer threads, so it has to stay in the running.
  const double tied = arms_[alive.front()].throughput() * (1.0 - params_.tie_tolerance);
  while (keep < alive.size() && arms_[alive[keep]].throughput() >= tied) ++keep;
  if (keep == alive.size()) return false;  // everything left is tied; more waves will not separate them
  for (size_t i = keep; i < alive.size(); ++i) {
    arms_[alive[i]].alive = false;
    arms_[alive[i]].note = std::format("dropped after round {}", round_);
  }
  if (keep <= 1) return false;

  size_t cost = 0;
  for (size_t i = 0; i < keep; ++i) {
    cost += static_cast<size_t>(arms_[alive[i]].cfg.workers) * waves_in_round(round_ + 1);
  }
  if (used_ + cost > budget_) return false;

  ++round_;
  queue_round();
  return true;
}

std::optional<Trial> SuccessiveHalving::next() {
  while (!done_) {
    while (!pending_.empty() && !arms_[pending_.front()].alive) pending_.pop_front();
    if (probe_ && !second_chosen_ && !pending_.empty()) choose_second();
    if (!pending_.empty()) {
      const Arm& arm = arms_[pending_.front()];
      pending_.pop_front();
      // (One that came back late starts with a short trial too.)
      const int round = arm.waves == 0 ? 1 : round_;
      return Trial{arm.cfg, static_cast<size_t>(arm.cfg.workers) * waves_in_round(round), round};
    }
    if (!advance()) done_ = true;
  }
  return std::nullopt;
}

void SuccessiveHalving::report(const ExecConfig& cfg, size_t launched, size_t succeeded, double wall_s) {
  used_ += launched;
  for (auto& arm : arms_) {
    if (arm.cfg != cfg) continue;
    arm.jobs += succeeded;
    arm.wall_s += wall_s;
    ++arm.waves;
    break;
  }
  if (!params_.predict || round_ != 1) return;

  if (!first_trial_seen_) {
    // Only the very first trial can be the probe: one job, alone, on several threads.
    first_trial_seen_ = true;
    if (cfg.workers == 1 && cfg.threads >= 2 && launched == 1 && succeeded == 1 && wall_s > 0) {
      probe_ = Probe{cfg, wall_s};
    }
    return;
  }
  if (!probe_) return;
  if (!probe_trusted_) {
    // The ceilings rest on a job alone, with all those threads, being as fast as a job
    // gets. The first whole, clean wave of several jobs at once checks that: each of its
    // jobs took about the wave's time, and the probe's job should have been quicker. If it
    // was not, threads are hurting this job, and nothing is predicted.
    const bool clean = cfg.workers > 1 && succeeded == static_cast<size_t>(cfg.workers) && launched == succeeded;
    if (!clean) return;
    if (probe_->alone_s >= wall_s) {
      probe_.reset();
      return;
    }
    probe_trusted_ = true;
  }
  skip_hopeless();
}
void SuccessiveHalving::replace(const ExecConfig& cfg, size_t succeeded, double wall_s) {
  for (auto& arm : arms_) {
    if (arm.cfg != cfg) continue;
    arm.jobs = succeeded;
    arm.wall_s = wall_s;
    ++arm.waves;
    return;
  }
}

const Arm* SuccessiveHalving::rival(const ExecConfig& current) const {
  const Arm* top = nullptr;
  for (const auto& arm : arms_) {
    if (!arm.alive || arm.cfg == current || arm.jobs == 0) continue;
    if (!top || arm.throughput() > top->throughput()) top = &arm;
  }
  return top;
}

void SuccessiveHalving::drop(const ExecConfig& cfg, const std::string& reason) {
  for (auto& arm : arms_) {
    if (arm.cfg == cfg && arm.alive) {
      arm.alive = false;
      arm.note = reason;
    }
  }
}

void SuccessiveHalving::prune_workers_above(int max_workers, const std::string& reason) {
  remove_above(max_workers, reason, false);
  // What was set aside for its size is now out for good as well.
  for (auto& arm : arms_) {
    if (arm.cfg.workers > max_workers) arm.set_aside = false;
  }
}

void SuccessiveHalving::set_aside_above(int max_workers, const std::string& reason) {
  remove_above(max_workers, reason, true);
}

void SuccessiveHalving::remove_above(int max_workers, const std::string& reason, bool may_return) {
  // Never remove everything: the config with the fewest workers always stays.
  int fewest = 0;
  for (const auto& arm : arms_) {
    if (arm.alive && (fewest == 0 || arm.cfg.workers < fewest)) fewest = arm.cfg.workers;
  }
  for (auto& arm : arms_) {
    if (arm.alive && arm.cfg.workers > max_workers && arm.cfg.workers > fewest) {
      arm.alive = false;
      arm.set_aside = may_return;
      arm.note = reason;
    }
  }
}

int SuccessiveHalving::bring_back(int max_workers) {
  int back = 0;
  for (size_t i = 0; i < arms_.size(); ++i) {
    Arm& arm = arms_[i];
    if (!arm.set_aside || arm.came_back || arm.cfg.workers > max_workers) continue;
    arm.set_aside = false;
    arm.came_back = true;
    arm.alive = true;
    arm.note.clear();
    ++back;
    if (arm.waves == 0 && std::find(pending_.begin(), pending_.end(), i) == pending_.end()) pending_.push_back(i);
  }
  if (!pending_.empty()) done_ = false;
  return back;
}

int SuccessiveHalving::fewest_set_aside() const {
  int fewest = 0;
  for (const auto& arm : arms_) {
    if (!arm.set_aside || arm.came_back) continue;
    if (fewest == 0 || arm.cfg.workers < fewest) fewest = arm.cfg.workers;
  }
  return fewest;
}

size_t pin_check_jobs(size_t jobs_left, int workers) {
  const size_t wave = static_cast<size_t>(std::max(workers, 1));
  if (jobs_left >= 6 * wave) return 2 * wave;
  if (jobs_left >= 3 * wave) return wave;
  return 0;
}

bool unpinned_is_faster(double pinned_jobs_per_s, double unpinned_jobs_per_s) {
  return unpinned_jobs_per_s > 0 && unpinned_jobs_per_s > 1.05 * pinned_jobs_per_s;
}

ExecConfig SuccessiveHalving::best() const {
  if (arms_.empty()) return ExecConfig{};

  std::vector<const Arm*> pool;
  for (const auto& arm : arms_) {
    if (arm.alive && arm.jobs > 0) pool.push_back(&arm);
  }
  if (pool.empty()) {
    for (const auto& arm : arms_) {
      if (arm.jobs > 0) pool.push_back(&arm);
    }
  }
  if (pool.empty()) {
    for (const auto& arm : arms_) {
      if (arm.alive) return arm.cfg;
    }
    return arms_.front().cfg;
  }

  double top = 0;
  for (const Arm* arm : pool) top = std::max(top, arm->throughput());
  const Arm* choice = nullptr;
  for (const Arm* arm : pool) {
    if (arm->throughput() < top * (1.0 - params_.tie_tolerance)) continue;
    // Among configs that are effectively tied, fewer busy threads means less heat and power.
    if (!choice || arm->cfg.total_threads() < choice->cfg.total_threads() ||
        (arm->cfg.total_threads() == choice->cfg.total_threads() && arm->throughput() > choice->throughput())) {
      choice = arm;
    }
  }
  return choice->cfg;
}

}  // namespace corepilot
