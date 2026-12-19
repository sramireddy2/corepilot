#pragma once
// Performance counters for a child process tree, via perf_event_open(2).
//
// Hardware counters are often unavailable (virtual machines, WSL2, containers, strict
// perf_event_paranoid). Everything here degrades to "no value" instead of failing, and the
// rest of CorePilot works from wall time and rusage alone.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <sys/types.h>

#include "util.hpp"

namespace corepilot {

enum class Counter : size_t {
  Cycles,
  Instructions,
  CacheReferences,
  CacheMisses,
  Branches,
  BranchMisses,
  TaskClockNs,
  PageFaults,
  ContextSwitches,
  CpuMigrations,
  Count_,
};

struct PerfSample {
  std::array<std::optional<uint64_t>, static_cast<size_t>(Counter::Count_)> values{};

  std::optional<uint64_t> get(Counter c) const { return values[static_cast<size_t>(c)]; }
  void add(Counter c, uint64_t v);
  PerfSample& operator+=(const PerfSample& other);

  bool has_hardware() const { return get(Counter::Cycles) && get(Counter::Instructions); }
  std::optional<double> ipc() const;          // instructions per cycle
  std::optional<double> mpki() const;         // cache misses per 1000 instructions
  std::optional<double> branch_miss_rate() const;
};

struct PerfCapabilities {
  bool hardware = false;
  bool software = false;
  std::optional<int> paranoid;  // kernel.perf_event_paranoid, if readable
  std::string note;   // why hardware counters are missing, if they are
};

PerfCapabilities probe_perf();

// Counters attached to one process and everything it later forks or threads.
class PerfCounters {
 public:
  PerfCounters() = default;

  // Attach to `pid`, which must not have called exec yet: counting starts at exec.
  // Never throws; events that cannot be opened are skipped.
  static PerfCounters attach(pid_t pid);

  bool any() const { return !events_.empty(); }
  PerfSample read() const;

 private:
  struct Event {
    UniqueFd fd;
    Counter counter;
  };
  std::vector<Event> events_;
  bool scale_ = true;
};

}  // namespace corepilot
