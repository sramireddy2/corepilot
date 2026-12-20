#include "executor.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>

#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

namespace corepilot {

namespace {

constexpr uint64_t kTagSignal = 0;
constexpr uint64_t kTagTimer = 1;
constexpr uint64_t kTagSlotBase = 2;

constexpr double kInterruptGraceS = 3.0;
constexpr double kTimeoutGraceS = 2.0;

void epoll_add(int epfd, int fd, uint64_t tag) {
  epoll_event ev{};
  ev.events = EPOLLIN;
  ev.data.u64 = tag;
  if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) != 0) throw errno_error("epoll_ctl");
}

}  // namespace

Executor::Executor(const Topology& topo, const JobSet& jobs, ExecOptions options)
    : topo_(topo), jobs_(jobs), opts_(std::move(options)) {
  if (!opts_.log_dir.empty()) {
    opts_.log_dir = std::filesystem::absolute(opts_.log_dir).string();
    std::error_code ec;
    std::filesystem::create_directories(opts_.log_dir, ec);
    if (ec) throw Error("cannot create log directory '" + opts_.log_dir + "': " + ec.message());
  }

  epoll_fd_.reset(epoll_create1(EPOLL_CLOEXEC));
  if (!epoll_fd_.valid()) throw errno_error("epoll_create1");

  timer_fd_.reset(timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK));
  if (!timer_fd_.valid()) throw errno_error("timerfd_create");
  itimerspec tick{};
  tick.it_interval.tv_nsec = 250'000'000;
  tick.it_value = tick.it_interval;
  if (timerfd_settime(timer_fd_.get(), 0, &tick, nullptr) != 0) throw errno_error("timerfd_settime");

  // Take SIGINT, SIGTERM and SIGHUP (terminal closed) through a file descriptor, so they
  // are handled in the loop and running jobs are stopped before corepilot exits.
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGTERM);
  sigaddset(&mask, SIGHUP);
  signal_fd_.reset(signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK));
  if (!signal_fd_.valid()) throw errno_error("signalfd");

  epoll_add(epoll_fd_.get(), timer_fd_.get(), kTagTimer);
  epoll_add(epoll_fd_.get(), signal_fd_.get(), kTagSignal);
  if (sigprocmask(SIG_BLOCK, &mask, &old_mask_) != 0) throw errno_error("sigprocmask");

  tty_ = opts_.progress && isatty(STDERR_FILENO) == 1;
}

Executor::~Executor() {
  clear_status();
  sigprocmask(SIG_SETMASK, &old_mask_, nullptr);
}

Placement resolve_placement(const Topology& topo, ExecConfig cfg, PinMode pin) {
  Placement p = plan_placement(topo, cfg);
  if (pin == PinMode::Off) {
    p.cpus.clear();
  } else if (p.oversubscribed && pin == PinMode::On) {
    // Asked to pin although the threads do not fit: give each job a block of CPUs,
    // wrapping around, so the overload is at least spread evenly.
    const std::vector<int> usable = topo.usable_cpus();
    p.cpus.assign(static_cast<size_t>(std::max(cfg.workers, 1)), {});
    for (size_t w = 0; w < p.cpus.size() && !usable.empty(); ++w) {
      auto& set = p.cpus[w];
      for (int t = 0; t < std::max(cfg.threads, 1); ++t) {
        set.push_back(usable[(w * static_cast<size_t>(std::max(cfg.threads, 1)) + static_cast<size_t>(t)) % usable.size()]);
      }
      std::sort(set.begin(), set.end());
      set.erase(std::unique(set.begin(), set.end()), set.end());
    }
  }
  // Auto: confine whenever the shape fits; an oversubscribed shape is left to the kernel,
  // which can balance the overload only if the threads are free to move.
  return p;
}

int jobs_that_fit(uint64_t free_kb, long largest_job_kb) {
  if (free_kb == 0 || largest_job_kb <= 0) return 0;
  const uint64_t fit = free_kb * 85 / 100 / static_cast<uint64_t>(largest_job_kb);
  return static_cast<int>(std::clamp<uint64_t>(fit, 1, 1'000'000));
}

std::vector<std::pair<std::string, std::string>> job_environment(const JobSet& jobs, const AppReport& apps,
                                                                 const EnvContext& ctx) {
  std::vector<std::pair<std::string, std::string>> env = jobs.env;
  for (auto& var : runtime_environment(apps, jobs.thread_env, ctx)) {
    if (var.soft) {
      // A policy setting, not a thread count: whatever the user already chose wins.
      const bool in_job_file = std::any_of(jobs.env.begin(), jobs.env.end(),
                                           [&](const auto& kv) { return kv.first == var.name; });
      if (in_job_file || std::getenv(var.name.c_str()) != nullptr) continue;
    }
    env.emplace_back(std::move(var.name), std::move(var.value));
  }
  return env;
}

Executor::Running Executor::launch(size_t job, ExecConfig cfg, const std::vector<int>* cpus,
                                   const std::vector<std::pair<std::string, std::string>>& env) {
  SpawnSpec spec;
  spec.argv = materialize_argv(jobs_.jobs[job], cfg.threads, job);
  spec.env = env;
  spec.env.emplace_back("COREPILOT_JOB_INDEX", std::to_string(job));
  if (cpus) spec.cpus = *cpus;
  spec.cwd = jobs_.cwd;
  spec.output_path = opts_.log_dir.empty() ? "/dev/null" : std::format("{}/job-{:04}.log", opts_.log_dir, job);
  spec.null_stdin = true;
  spec.new_process_group = true;
  spec.attach_perf = opts_.perf;
  if (opts_.cgroup) spec.cgroup_dir = opts_.cgroup->add_job();

  Running r;
  r.child = spawn(spec);
  r.job = job;
  if (r.child.in_cgroup) r.cgroup_dir = spec.cgroup_dir;
  else if (!spec.cgroup_dir.empty()) opts_.cgroup->remove_job(spec.cgroup_dir);
  if (!r.child.pidfd.valid()) {
    signal_child(r.child, SIGKILL);
    reap(r.child);
    throw Error("pidfd_open is not available (Linux 5.3 or newer is required)");
  }
  return r;
}

void Executor::pause_job(Running& r) {
  r.frozen = !r.cgroup_dir.empty() && SweepCgroup::freeze(r.cgroup_dir, true);
  if (!r.frozen) signal_child(r.child, SIGSTOP);
}

void Executor::resume_job(Running& r) {
  if (r.frozen) SweepCgroup::freeze(r.cgroup_dir, false);
  else signal_child(r.child, SIGCONT);
  r.frozen = false;
}

void Executor::kill_job(Running& r) {
  signal_child(r.child, SIGKILL);
  // Also what left the job's process group: nothing leaves its control group.
  if (!r.cgroup_dir.empty()) SweepCgroup::kill_all(r.cgroup_dir);
}

PressureSource Executor::pressure_source() const {
  if (!opts_.pressure_dir.empty()) return machine_pressure(opts_.pressure_dir);
  if (opts_.cgroup && pressure_dir() == "/proc/pressure") return cgroup_pressure(opts_.cgroup->jobs_dir());
  return machine_pressure();
}

WaveStats Executor::run_wave(ExecConfig cfg, std::span<const size_t> job_ids, std::string_view phase,
                             const WaveOptions& wave) {
  const double give_up_after_s = wave.give_up_after_s;
  cfg.workers = std::max(cfg.workers, 1);
  cfg.threads = std::max(cfg.threads, 1);

  WaveStats stats;
  stats.cfg = cfg;
  const Placement placement = resolve_placement(topo_, cfg, opts_.pin);
  stats.pinned = placement.confined();
  const std::vector<std::vector<int>>& cpu_sets = placement.cpus;
  EnvContext ctx;
  ctx.cfg = cfg;
  ctx.confined = placement.confined();
  ctx.oversubscribed = placement.oversubscribed;
  ctx.virtualized = topo_.virtualized;
  const auto env = job_environment(jobs_, opts_.apps, ctx);

  std::vector<std::optional<Running>> slots(static_cast<size_t>(cfg.workers));
  size_t next = 0, running = 0, done = 0;
  const double wave_start = monotonic_seconds();

  // Fewer jobs at once while tasks are stalled on memory. Read at most as often as the
  // governor looks; the first reading only sets its starting point.
  //
  // Holding back new jobs is not enough: a wave starts all its jobs together, and jobs
  // that do not fit keep each other from finishing (eight that fit two at a time were
  // measured making no progress in ten minutes). So running jobs beyond the limit are
  // paused, newest first, and continued as the others finish or the limit rises. A paused
  // job keeps its place and loses nothing; the kernel moves its memory out of the way.
  const auto paused_count = [&] {
    return static_cast<size_t>(std::count_if(slots.begin(), slots.end(), [](const auto& s) { return s && s->paused; }));
  };
  const auto continue_job = [this](Running& r, double now) {
    resume_job(r);
    r.paused = false;
    r.paused_s += now - r.paused_at;
  };
  if (!governor_) governor_.emplace(cfg.workers, opts_.pressure);
  MemoryGovernor& governor = *governor_;
  governor.begin_wave(cfg.workers);
  const PressureSource psi = pressure_source();
  size_t limit = opts_.heed_memory_pressure ? static_cast<size_t>(governor.limit()) : slots.size();
  double next_pressure_s = 0;
  const auto heed_pressure = [&] {
    if (!opts_.heed_memory_pressure) return;
    const double now = monotonic_seconds();
    if (now < next_pressure_s) return;
    next_pressure_s = now + opts_.pressure.interval_s;
    if (const auto reading = read_memory_reading(psi)) {
      const int active = static_cast<int>(running - paused_count());
      limit = static_cast<size_t>(std::max(1, governor.update(now, *reading, active)));
    }
  };
  // What may be started or continued: the pressure limit, and no more than fit in memory
  // going by the jobs finished so far. The second never pauses a job by itself.
  const auto room = [&] {
    size_t at_once = std::min(slots.size(), limit);
    if (opts_.fit_to_memory) {
      if (const int fit = memory_fit(); fit > 0 && static_cast<size_t>(fit) < at_once) {
        at_once = static_cast<size_t>(fit);
        if (fit < cfg.workers) stats.memory_fit = stats.memory_fit > 0 ? std::min(stats.memory_fit, fit) : fit;
      }
    }
    return at_once;
  };
  const auto pause_or_continue = [&] {
    const double now = monotonic_seconds();
    const bool stopping = interrupted_ || stats.abandoned;
    size_t paused = paused_count();
    while (!stopping && running - paused > limit) {
      Running* newest = nullptr;
      for (auto& slot : slots) {
        if (!slot || slot->paused || slot->kill_at > 0) continue;
        if (!newest || slot->child.start_s > newest->child.start_s) newest = &*slot;
      }
      if (!newest) break;
      pause_job(*newest);
      newest->paused = true;
      newest->paused_at = now;
      ++paused;
      ++stats.paused;
    }
    while (paused > 0 && (stopping || running - paused < room())) {
      Running* oldest = nullptr;
      for (auto& slot : slots) {
        if (!slot || !slot->paused) continue;
        if (!oldest || slot->child.start_s < oldest->child.start_s) oldest = &*slot;
      }
      if (!oldest) break;
      continue_job(*oldest, now);
      --paused;
    }
  };
  heed_pressure();
  if (opts_.energy) opts_.energy->sample_at(wave_start);

  const auto record = [&](JobResult result) {
    if (result.ok()) ++stats.succeeded;
    else ++stats.failed;
    stats.cpu_s += result.status.user_s + result.status.sys_s;
    stats.max_rss_kb = std::max(stats.max_rss_kb, result.status.max_rss_kb);
    largest_job_kb_ = std::max(largest_job_kb_, result.status.max_rss_kb);
    stats.perf += result.status.perf;
    results_.push_back(std::move(result));
    ++done;
  };

  for (;;) {
    pause_or_continue();
    while (!interrupted_ && !stats.abandoned && !stats.stopped_early && next < job_ids.size() &&
           running < room() && paused_count() == 0) {
      const size_t slot = static_cast<size_t>(
          std::find_if(slots.begin(), slots.end(), [](const auto& s) { return !s.has_value(); }) - slots.begin());
      const size_t job = job_ids[next++];
      ++stats.launched;
      try {
        slots[slot] = launch(job, cfg, stats.pinned ? &cpu_sets[slot] : nullptr, env);
        epoll_add(epoll_fd_.get(), slots[slot]->child.pidfd.get(), kTagSlotBase + slot);
        ++running;
      } catch (const Error& e) {
        JobResult failed;
        failed.job = job;
        failed.cfg = cfg;
        failed.phase = std::string(phase);
        failed.error = e.what();
        record(std::move(failed));
      }
    }
    if (running == 0) break;

    epoll_event events[32];
    const int n = epoll_wait(epoll_fd_.get(), events, 32, -1);
    if (n < 0) {
      if (errno == EINTR) continue;
      throw errno_error("epoll_wait");
    }
    for (int i = 0; i < n; ++i) {
      const uint64_t tag = events[i].data.u64;
      if (tag == kTagSignal) {
        on_signal(slots);
      } else if (tag == kTagTimer) {
        on_tick(slots);
        heed_pressure();
      } else {
        auto& slot = slots[tag - kTagSlotBase];
        if (!slot) continue;
        epoll_ctl(epoll_fd_.get(), EPOLL_CTL_DEL, slot->child.pidfd.get(), nullptr);
        JobResult result;
        result.job = slot->job;
        result.cfg = cfg;
        result.phase = std::string(phase);
        result.timed_out = slot->timed_out;
        const bool cut_short = slot->abandoned;
        // The job's main process has exited. If the job was being stopped, anything it
        // left in its process group goes with it: a background child that ignored the
        // signal (shells start background commands with SIGINT ignored) would otherwise
        // outlive the sweep. Sent before reaping, while the process id is still held.
        const bool stopped = interrupted_ || slot->timed_out || slot->abandoned;
        if (stopped) kill_job(*slot);
        result.status = reap(slot->child);
        if (!slot->cgroup_dir.empty()) opts_.cgroup->remove_job(slot->cgroup_dir, stopped);
        slot.reset();
        --running;
        if (cut_short && result.status.term_signal == SIGKILL) {
          stats.unfinished.push_back(result.job);  // not a result: it will be run again
        } else {
          record(std::move(result));
          if (wave.stop_early && !stats.stopped_early && next < job_ids.size() &&
              wave.stop_early(stats, monotonic_seconds() - wave_start)) {
            stats.stopped_early = true;
          }
        }
      }
    }

    if (give_up_after_s > 0 && !stats.abandoned && running > 0 &&
        monotonic_seconds() - wave_start > give_up_after_s) {
      stats.abandoned = true;
      for (auto& slot : slots) {
        if (!slot) continue;
        slot->abandoned = true;
        kill_job(*slot);
      }
    }
    draw_status(cfg, phase, running, done, wave_start);
  }

  for (size_t i = next; i < job_ids.size(); ++i) stats.unfinished.push_back(job_ids[i]);
  stats.fewest_at_once = governor.lowest();
  stats.memory_stall = governor.worst();
  const double wave_end = monotonic_seconds();
  stats.wall_s = wave_end - wave_start;
  if (opts_.energy) {
    opts_.energy->sample_at(wave_end);
    stats.energy_j = opts_.energy->joules_between(wave_start, wave_end).value_or(-1.0);
  }
  return stats;
}

void Executor::on_signal(std::vector<std::optional<Running>>& slots) {
  signalfd_siginfo info{};
  int sig = 0;
  while (::read(signal_fd_.get(), &info, sizeof(info)) == static_cast<ssize_t>(sizeof(info))) {
    sig = static_cast<int>(info.ssi_signo);
  }
  if (sig == 0) return;

  const bool first = !interrupted_;
  interrupted_ = true;
  const double now = monotonic_seconds();
  for (auto& slot : slots) {
    if (!slot) continue;
    // First signal: pass it on and allow a grace period. A second one kills outright.
    // A closed terminal is passed on as SIGTERM, which jobs are more likely to honour.
    if (first) signal_child(slot->child, sig == SIGHUP ? SIGTERM : sig);
    else kill_job(*slot);
    if (slot->paused) {
      // A paused job does not see the signal until it is continued.
      resume_job(*slot);
      slot->paused = false;
      slot->paused_s += now - slot->paused_at;
    }
    if (first) slot->kill_at = now + kInterruptGraceS;
  }
}

void Executor::on_tick(std::vector<std::optional<Running>>& slots) {
  uint64_t expirations = 0;
  const ssize_t ignored = ::read(timer_fd_.get(), &expirations, sizeof(expirations));
  (void)ignored;

  const double now = monotonic_seconds();
  if (opts_.energy && now - last_energy_sample_s_ >= 1.0) {
    opts_.energy->sample_at(now);
    last_energy_sample_s_ = now;
  }
  for (auto& slot : slots) {
    if (!slot) continue;
    if (slot->kill_at > 0 && now >= slot->kill_at) {
      kill_job(*slot);
      slot->kill_at = now + 1.0;
    }
    if (opts_.timeout_s > 0 && !slot->timed_out && !slot->paused &&
        now - slot->child.start_s - slot->paused_s >= opts_.timeout_s) {
      slot->timed_out = true;
      signal_child(slot->child, SIGTERM);
      slot->kill_at = now + kTimeoutGraceS;
    }
  }
}

void Executor::draw_status(ExecConfig cfg, std::string_view phase, size_t running, size_t wave_done,
                           double wave_start) {
  if (!tty_) return;
  const double elapsed = monotonic_seconds() - wave_start;
  std::string line = std::format("\r\033[K[{}/{}] {} {} | {} running", results_.size(), total_, phase, cfg.str(),
                                 running);
  if (wave_done > 0 && elapsed > 0) {
    const double rate = static_cast<double>(wave_done) / elapsed;  // jobs per second in this wave
    line += std::format(" | {:.1f} jobs/min", rate * 60.0);
    if (total_ > results_.size()) {
      line += std::format(" | ETA {}", human_duration(static_cast<double>(total_ - results_.size()) / rate));
    }
  }
  if (interrupted_) line += " | stopping";
  std::fputs(line.c_str(), stderr);
  std::fflush(stderr);
  status_shown_ = true;
}

void Executor::clear_status() {
  if (!status_shown_) return;
  std::fputs("\r\033[K", stderr);
  std::fflush(stderr);
  status_shown_ = false;
}

}  // namespace corepilot
