#include "executor.hpp"

#include "jobtree.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>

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
// How long the jobs of a sweep wait for the first one to show its size, at most.
constexpr double kSizeWaitS = 3.0;
// The next job is expected to be like the last this many. Not more: sweeps are often
// written in order of size, and what was usual long ago is then too small.
constexpr size_t kSizesKept = 8;
// Where the largest job seen would not fit twice, a new job has the start to itself for
// this long, or until it has shown its size.
constexpr double kStaggerS = 0.1;
// Reading jobs from /proc looks at every process of the machine and can make the kernel
// walk page tables. After a reading that took a while, the next one waits this many times
// as long: at most a fiftieth of one CPU goes into it. While jobs wait for the first one's
// size it may take half of one: the CPUs the others would use are idle, and every reading
// put off keeps them so.
constexpr double kProcReadRest = 49.0;
constexpr double kProcReadRestWaiting = 1.0;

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
  tick.it_interval.tv_nsec = 100'000'000;  // also how often the memory of running jobs is read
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
  size_known_ = opts_.expected_job_kb > 0;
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

int jobs_that_fit(uint64_t free_kb, long job_kb) {
  if (free_kb == 0 || job_kb <= 0) return 0;
  const uint64_t fit = free_kb * 85 / 100 / static_cast<uint64_t>(job_kb);
  return static_cast<int>(std::clamp<uint64_t>(fit, 1, 1'000'000));
}

long typical_job_size(std::vector<long> sizes_kb) {
  if (sizes_kb.empty()) return 0;
  const auto nth = sizes_kb.begin() + static_cast<std::ptrdiff_t>((sizes_kb.size() * 3 + 3) / 4 - 1);
  std::nth_element(sizes_kb.begin(), nth, sizes_kb.end());
  return *nth;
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
  // The limit is on the group before the job is in it. A job that cannot be given the
  // limit asked for is not run without it.
  const bool limited = opts_.job_memory_limit_kb > 0;
  if (limited && (spec.cgroup_dir.empty() || !SweepCgroup::limit_memory(spec.cgroup_dir, opts_.job_memory_limit_kb))) {
    if (!spec.cgroup_dir.empty()) opts_.cgroup->remove_job(spec.cgroup_dir);
    throw Error("the limit on the job's memory could not be set");
  }

  Running r;
  r.child = spawn(spec);
  r.job = job;
  if (r.child.in_cgroup) r.cgroup_dir = spec.cgroup_dir;
  else if (!spec.cgroup_dir.empty()) opts_.cgroup->remove_job(spec.cgroup_dir, limited);
  if (limited && r.cgroup_dir.empty()) {
    signal_child(r.child, SIGKILL);
    reap(r.child);
    throw Error("the job could not be put in its control group, so the limit on its memory would not hold");
  }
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
  // What running jobs hold is read at every tick, from their control groups where they
  // have them and from /proc where not, and three things are done with it.
  //
  // It decides whether another job is started: what the running ones hold and a job of
  // the usual size have to fit together. So a huge job holds others back only while it
  // runs, and how many fit is known while the first jobs still run.
  //
  // A sweep whose jobs' size is not known starts one job and lets the others wait until
  // that one shows its size: a job can reach its full size in less than a tenth of a
  // second (measured: 276 MB after 78 ms), so jobs started together cannot be caught in
  // time, and what they push out to swap has to be read back. While the others wait the
  // first is read every fiftieth of a second. They start once it has not grown for a
  // fifth of a second, or once there is room for all of them even if each came to twice
  // what the first holds, or to what it would hold after another second of growing as
  // fast as it does now; and after three seconds whatever it does. The first two are
  // believed only of a job that has used a twentieth of a second of CPU time or is a
  // second old: one that has only just been started holds next to nothing, and says
  // nothing by it (measured: a job read 20 and 40 ms after a cold start let the other
  // seven go, and the sweep took 34 s instead of 13; jobs that slept for half a second
  // first were taken for ones that had stopped growing).
  //
  // And if the running jobs together come to hold more than fits, because they grew
  // later, the newest are paused before the kernel starts to swap.
  const bool measure = measures_jobs();
  const uint64_t budget_kb = opts_.memory_free_kb * 85 / 100;
  const auto shows_its_size = [](const Running& r, double now) {
    return r.cpu_usec >= 50'000 || now - r.child.start_s >= 1.0;
  };
  const auto measure_jobs = [&] {
    if (!measure) return;
    const double now = monotonic_seconds();
    std::vector<pid_t> without_group;
    for (const auto& slot : slots) {
      if (slot && !measured_by_group(*slot)) without_group.push_back(slot->child.pid);
    }
    std::map<pid_t, JobUse> from_proc;
    if (!without_group.empty() && now >= proc_read_after_s_) {
      from_proc = read_job_use(without_group);
      const double done_s = monotonic_seconds();
      proc_read_after_s_ = done_s + (done_s - now) * (size_known_ ? kProcReadRest : kProcReadRestWaiting);
    }
    for (auto& slot : slots) {
      if (!slot) continue;
      const bool by_group = measured_by_group(*slot);
      const auto read = from_proc.find(slot->child.pid);
      if (!by_group && read == from_proc.end()) continue;
      const long kb = by_group ? SweepCgroup::memory_kb(slot->cgroup_dir) : read->second.memory_kb;
      if (kb < 0) continue;
      const long before = slot->use_kb;
      const double before_s = slot->read_s;
      slot->use_kb = kb;
      slot->read_s = now;
      slot->peak_kb = std::max(slot->peak_kb, kb);
      largest_job_kb_ = std::max(largest_job_kb_, kb);
      if (slot->paused) continue;
      ++slot->readings;
      if (!by_group) slot->cpu_usec = read->second.cpu_usec;
      else if (!size_known_) slot->cpu_usec = std::max(SweepCgroup::cpu_usec(slot->cgroup_dir), 0LL);
      if (before >= 0 && now > before_s) {
        slot->rate_kb_s = static_cast<double>(std::max(kb - before, 0L)) / (now - before_s);
      }
      if (slot->steady_from_kb < 0 || !shows_its_size(*slot, now) ||
          kb > slot->steady_from_kb + slot->steady_from_kb / 20 + 4096) {
        slot->steady_from_kb = kb;
        slot->steady_since = now;
        slot->settled = false;
      } else if (now - slot->steady_since >= 0.2) {
        slot->settled = true;
        size_known_ = true;
      }
    }
  };
  bool waiting_for_size = false;
  const auto size_allows_start = [&] {
    if (!measure || size_known_) return true;
    const double now = monotonic_seconds();
    if (running == 0) {
      if (first_start_s_ == 0) first_start_s_ = now;
      return true;
    }
    if (now - first_start_s_ > kSizeWaitS) {
      size_known_ = true;
      return true;
    }
    // What a job may come to, going by those read twice at least: one reading says
    // nothing about how fast a job is growing.
    double may_reach_kb = 0;
    for (const auto& slot : slots) {
      if (!slot || slot->readings < 2) continue;
      if (!shows_its_size(*slot, now)) continue;
      // (The most it has held, not what it holds: one that is just exiting gives it back.)
      const double most_kb = static_cast<double>(slot->peak_kb);
      may_reach_kb = std::max({may_reach_kb, 1024.0, 2 * most_kb, most_kb + slot->rate_kb_s * 1.0});
    }
    const bool room_for_all = may_reach_kb > 0 &&
                              static_cast<double>(running + 1) * may_reach_kb <= static_cast<double>(budget_kb);
    waiting_for_size = !room_for_all;
    return room_for_all;
  };
  // What may be started or continued: no more than the pressure limit, and only what fits
  // in memory beside the running jobs.
  const auto room = [&] { return std::min(slots.size(), limit); };
  // The size to expect of a job: like those that finished and those running that have
  // shown theirs. (Small jobs finish first; the running ones keep the large in view.)
  const auto expected_size = [&] {
    const double now = monotonic_seconds();
    std::vector<long> sizes(finished_kb_.begin(), finished_kb_.end());
    for (const auto& slot : slots) {
      if (slot && slot->peak_kb > 0 && shows_its_size(*slot, now)) sizes.push_back(slot->peak_kb);
    }
    const long size = typical_job_size(std::move(sizes));
    return finished_kb_.empty() ? std::max(size, opts_.expected_job_kb) : size;
  };
  // What to set aside for a job that was started: the most it has held, once it has
  // stopped growing. Until then at least the usual size, and if it has outgrown that,
  // twice what it holds: there is no telling where it will stop.
  const auto set_aside = [](const Running& r, long expected) {
    if (r.settled) return r.peak_kb;
    if (expected > 0 && r.peak_kb > expected + expected / 4 + 4096) return 2 * r.peak_kb;
    return std::max(r.peak_kb, expected);
  };
  // Whether a job of that size fits beside those running now. One always may run.
  const auto fits_beside_running = [&](long job_kb, long expected) {
    if (!measure) return true;
    uint64_t sum = static_cast<uint64_t>(std::max(job_kb, 0L));
    size_t others = 0;
    for (const auto& slot : slots) {
      if (!slot || slot->paused) continue;
      ++others;
      sum += static_cast<uint64_t>(set_aside(*slot, expected));
    }
    return others == 0 || sum <= budget_kb;
  };
  const auto memory_allows_start = [&] {
    if (!measure || running == 0) return true;
    const long expected = expected_size();
    if (fits_beside_running(expected, expected)) {
      // It fits if it is of the usual size. Should it and those only just started all be
      // as large as the largest seen, and not fit then, it waits a moment until they have
      // shown they are not: several large ones started together are past the limit before
      // they are first read, one alone is noticed as it grows.
      const double now = monotonic_seconds();
      uint64_t sum = static_cast<uint64_t>(largest_job_kb_);
      bool any_new = false;
      for (const auto& slot : slots) {
        if (!slot) continue;
        const bool is_new = now - slot->child.start_s < kStaggerS && !shows_its_size(*slot, now);
        any_new = any_new || is_new;
        sum += static_cast<uint64_t>(is_new ? largest_job_kb_ : set_aside(*slot, expected));
      }
      if (!any_new || sum <= budget_kb) return true;
      waiting_for_size = true;
      return false;
    }
    const int now_running = static_cast<int>(running);
    stats.memory_fit = stats.memory_fit > 0 ? std::min(stats.memory_fit, now_running) : now_running;
    return false;
  };
  const auto pause_or_continue = [&] {
    const double now = monotonic_seconds();
    const bool stopping = interrupted_ || stats.abandoned;
    size_t paused = paused_count();
    const auto pause_newest = [&] {
      Running* newest = nullptr;
      for (auto& slot : slots) {
        if (!slot || slot->paused || slot->kill_at > 0) continue;
        if (!newest || slot->child.start_s > newest->child.start_s) newest = &*slot;
      }
      if (!newest) return false;
      pause_job(*newest);
      newest->paused = true;
      newest->paused_at = now;
      ++paused;
      return true;
    };
    while (!stopping && running - paused > limit) {
      if (!pause_newest()) break;
      ++stats.paused;
    }
    // The jobs still running hold more than fits: the newest wait, one job at the least
    // goes on. What a paused job holds is not counted: the kernel can move it out of the
    // way, once.
    while (measure && !stopping && running - paused > 1) {
      uint64_t held_kb = 0;
      for (const auto& slot : slots) {
        if (slot && !slot->paused && slot->use_kb > 0) held_kb += static_cast<uint64_t>(slot->use_kb);
      }
      if (held_kb <= budget_kb || !pause_newest()) break;
      ++stats.paused_for_use;
    }
    while (paused > 0 && (stopping || running - paused < room())) {
      const long expected = expected_size();
      Running* oldest = nullptr;
      for (auto& slot : slots) {
        if (!slot || !slot->paused) continue;
        if (!oldest || slot->child.start_s < oldest->child.start_s) oldest = &*slot;
      }
      if (!oldest || (!stopping && !fits_beside_running(set_aside(*oldest, expected), expected))) break;
      continue_job(*oldest, now);
      if (!oldest->settled) oldest->steady_from_kb = -1;  // the time it was paused shows nothing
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
    if (result.status.max_rss_kb > 0) {
      size_known_ = true;
      finished_kb_.push_back(result.status.max_rss_kb);
      if (finished_kb_.size() > kSizesKept) finished_kb_.pop_front();
    }
    if (result.over_memory) ++stats.over_memory;
    stats.perf += result.status.perf;
    results_.push_back(std::move(result));
    ++done;
  };

  for (;;) {
    waiting_for_size = false;
    pause_or_continue();
    while (!interrupted_ && !stats.abandoned && !stats.stopped_early && next < job_ids.size() &&
           running < room() && paused_count() == 0 && size_allows_start() && memory_allows_start()) {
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
    const int n = epoll_wait(epoll_fd_.get(), events, 32, waiting_for_size ? 20 : -1);
    if (n < 0) {
      if (errno == EINTR) continue;
      throw errno_error("epoll_wait");
    }
    if (n == 0) measure_jobs();
    for (int i = 0; i < n; ++i) {
      const uint64_t tag = events[i].data.u64;
      if (tag == kTagSignal) {
        on_signal(slots);
      } else if (tag == kTagTimer) {
        on_tick(slots);
        measure_jobs();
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
        // A job of several processes is larger than its largest process, which is all
        // that the kernel's own accounting for an exited child gives.
        result.status.max_rss_kb = std::max(result.status.max_rss_kb, slot->peak_kb);
        if (!slot->cgroup_dir.empty()) {
          result.over_memory = opts_.job_memory_limit_kb > 0 && SweepCgroup::killed_for_memory(slot->cgroup_dir);
          opts_.cgroup->remove_job(slot->cgroup_dir, stopped || result.over_memory);
        }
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
