#pragma once
// What the kernel says about tasks waiting for a resource: pressure stall information,
// /proc/pressure/{cpu,memory,io} (Linux 4.20 and newer, if built in).
//
// The "some" line of each file counts the time during which at least one task was stalled
// for want of that resource. For memory, that is time spent reclaiming or swapping instead
// of working, and it is the one reading that tells a sweep it is running more jobs at once
// than fit: throughput collapses long before anything is killed. CPU and disk pressure are
// reported, not acted on: jobs sharing every CPU always wait for one now and then, and
// jobs waiting for a disk leave CPUs free for others.
//
// One exception. A task waiting for a page to come back from swap is mostly counted as
// waiting for the disk, not for memory: with jobs that no longer fit, the kernel was
// measured reporting 13% memory stall and 70% disk stall while nothing finished. So while
// pages are both being pushed out to swap and read back from it (which is what thrashing
// is; a paused job that is continued only reads back), time stalled on the disk counts as
// stalled on memory.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace corepilot {

struct PressureLine {
  double avg10 = 0;       // percent of the last 10 seconds
  double avg60 = 0;
  double avg300 = 0;
  uint64_t total_us = 0;  // stall time since boot, microseconds
};

// The "some" line of a pressure file (or the "full" line, if asked for).
std::optional<PressureLine> parse_pressure(std::string_view text, std::string_view kind = "some");

// Where the pressure files are: /proc/pressure, or the directory COREPILOT_PRESSURE_DIR
// names (for tests).
std::string pressure_dir();

// The "some" line for "cpu", "memory" or "io". Nothing if the kernel does not offer it.
std::optional<PressureLine> read_pressure(const std::string& resource, const std::string& dir = pressure_dir());

// Cumulative stall times of all three, for the share of a stretch of time spent stalled.
struct PressureTotals {
  std::optional<uint64_t> cpu_us, memory_us, io_us;
  bool any() const { return cpu_us || memory_us || io_us; }
};
PressureTotals read_pressure_totals(const std::string& dir = pressure_dir());

// Share (0 to 1) of `seconds` during which some task was stalled, from two readings.
std::optional<double> stalled_share(std::optional<uint64_t> before_us, std::optional<uint64_t> after_us,
                                    double seconds);

// Pages read back from swap and pushed out to it since boot: pswpin and pswpout in
// /proc/vmstat (or in the file `vmstat` of a stand-in pressure directory).
struct SwapCounts {
  uint64_t in = 0, out = 0;
};
std::optional<SwapCounts> read_swap_counts(const std::string& dir = pressure_dir());

// What the governor below looks at, all cumulative since boot.
struct MemoryReading {
  uint64_t memory_us = 0;  // some task stalled on memory
  uint64_t io_us = 0;      // some task stalled on the disk
  uint64_t swapins = 0;    // pages read back from swap
  uint64_t swapouts = 0;   // pages pushed out to swap
};
// Nothing if the kernel has no memory pressure file.
std::optional<MemoryReading> read_memory_reading(const std::string& dir = pressure_dir());

// Where readings come from: the whole machine's files, or those of one control group,
// which count only what happens to the tasks in it.
struct PressureSource {
  std::string cpu, memory, io;  // files with a "some" line each
  std::string counters;         // a file of "name value" lines holding the two page counters
  std::string in_key = "pswpin", out_key = "pswpout";
};
PressureSource machine_pressure(const std::string& dir = pressure_dir());
// A group has no pswpin and pswpout. What it has instead: anonymous pages faulted back in
// soon after being pushed out (workingset_refault_anon), and pages taken from the group
// (pgsteal). Without memory accounting in the group, the machine's counters stand in.
PressureSource cgroup_pressure(const std::string& cgroup_dir);
PressureTotals read_pressure_totals(const PressureSource& source);
std::optional<MemoryReading> read_memory_reading(const PressureSource& source);

// Decides how many jobs of a wave may be active at once from the memory pressure readings.
//
// Every `interval_s` it looks at the share of the time some task was stalled on memory
// (see the exception above for swap). At `high` or above it halves the limit: jobs that
// do not fit get next to nothing done, so getting down fast matters more than landing
// exactly. The reading after a cut is not acted on, because moving the paused jobs'
// memory out of the way looks like thrashing itself. After `calm_samples` readings in a
// row below `low` it raises the limit by one, back up to the wave's own number of jobs at
// most. A raise that brings the stalls straight back is undone (by one, not by half), and
// the next raise waits twice as long.
//
// One governor serves all the waves of a sweep, so that what one wave found out about
// memory is not learnt again, the hard way, by the next: begin_wave() carries the limit
// over.
class MemoryGovernor {
 public:
  struct Params {
    double high = 0.20;
    double low = 0.05;
    double interval_s = 2.0;
    int calm_samples = 3;
    double swap_pages_per_s = 256;  // this many in and as many out, or more, is thrashing
  };

  explicit MemoryGovernor(int workers) : MemoryGovernor(workers, Params{}) {}
  MemoryGovernor(int workers, Params params);

  // A new wave of `workers` jobs at once. A limit lowered earlier still holds (it can be
  // raised again as usual); lowest() and worst() start afresh.
  void begin_wave(int workers);

  // A reading: the time, the cumulative counters, and how many jobs are active. Returns
  // the limit to apply from now on.
  int update(double now_s, const MemoryReading& reading, int active);
  int update(double now_s, uint64_t stall_total_us, int active) {
    return update(now_s, MemoryReading{stall_total_us, 0, 0, 0}, active);
  }

  int limit() const { return limit_; }
  // The lowest limit in this wave, or 0 if it was not lowered in this wave.
  int lowest() const { return cut_ ? lowest_ : 0; }
  // The largest stalled share seen in any interval of this wave.
  double worst() const { return worst_; }

 private:
  Params params_;
  int workers_ = 1;
  int limit_ = 1;
  int lowest_ = 1;
  bool cut_ = false;
  int calm_ = 0;
  int calm_needed_ = 1;
  bool raised_ = false;    // the last change of the limit was a raise
  bool settling_ = false;  // the limit was just cut: the next reading does not count
  double worst_ = 0;
  bool have_last_ = false;
  double last_s_ = 0;
  MemoryReading last_;
};

}  // namespace corepilot
