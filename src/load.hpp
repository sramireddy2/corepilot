#pragma once
// What other programs are doing to the CPUs right now, from /proc/stat.
//
// A job confined to chosen CPUs cannot move off one that another program starts using,
// and the kernel cannot move it either. Measured on real cores, confined jobs on a
// machine half busy with other work got 10 to 60 percent less done than jobs left to the
// scheduler. So with --pin auto, confining them is not even tried unless the machine is
// otherwise quiet.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace corepilot {

struct CpuTicks {
  uint64_t busy = 0;   // user, nice, system, irq, softirq, steal
  uint64_t total = 0;  // busy, idle and iowait
};

// The per-CPU lines of /proc/stat: time since boot, in clock ticks, by CPU number.
std::map<int, CpuTicks> parse_cpu_ticks(std::string_view proc_stat);

// How many CPUs' worth of time was used on `cpus` between two readings: 2.5 means that
// work kept two and a half of them busy.
double cpus_in_use(const std::map<int, CpuTicks>& before, const std::map<int, CpuTicks>& after,
                   const std::vector<int>& cpus);

// Whether that much use by other programs is reason to leave jobs unconfined: at least a
// tenth of the usable CPUs, and at least half of one.
bool busy_enough_to_leave_unpinned(double in_use, int usable_cpus);

// The use of `cpus` over the next `window_s` seconds, by everything on the machine; call
// it before starting jobs. Nothing if /proc/stat cannot be read. COREPILOT_OTHER_LOAD=N
// gives the answer instead of measuring it (for tests, and for when you know better).
std::optional<double> measure_cpus_in_use(const std::vector<int>& cpus, double window_s = 0.2,
                                          const std::string& proc = "/proc");

}  // namespace corepilot
