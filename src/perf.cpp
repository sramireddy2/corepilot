#include "perf.hpp"

#include <cerrno>
#include <cstring>
#include <format>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace corepilot {

namespace {

int perf_event_open(perf_event_attr* attr, pid_t pid, int cpu, int group_fd, unsigned long flags) {
  return static_cast<int>(syscall(SYS_perf_event_open, attr, pid, cpu, group_fd, flags));
}

std::optional<int> paranoid_level() {
  const auto text = read_text("/proc/sys/kernel/perf_event_paranoid");
  if (!text) return std::nullopt;
  const auto v = parse_int(*text);
  if (!v) return std::nullopt;
  return static_cast<int>(*v);
}

// Counting kernel-side activity needs paranoid <= 1 or privilege.
bool kernel_events_allowed() {
  const auto level = paranoid_level();
  return geteuid() == 0 || (level && *level <= 1);
}

// On hybrid CPUs each core type has its own PMU, and a plain hardware event only counts
// on one of them. Returns the PMU type ids to open each event on, or empty if not hybrid.
const std::vector<uint32_t>& hybrid_pmu_types() {
  static const std::vector<uint32_t> types = [] {
    std::vector<uint32_t> out;
    for (const char* name : {"cpu_core", "cpu_atom", "cpu_lowpower"}) {
      const auto text = read_text(std::string("/sys/bus/event_source/devices/") + name + "/type");
      if (!text) continue;
      if (const auto v = parse_int(*text); v && *v >= 0) out.push_back(static_cast<uint32_t>(*v));
    }
    if (out.size() < 2) out.clear();
    return out;
  }();
  return types;
}

// True when an Intel CPU itself says it has no performance counters, which a real one
// never does: a hypervisor is hiding them (CPUID leaf 0xA, version 0).
bool counters_hidden_by_hypervisor() {
#if defined(__x86_64__) || defined(__i386__)
  unsigned a = 0, b = 0, c = 0, d = 0;
  if (!__get_cpuid(0, &a, &b, &c, &d) || a < 0xA) return false;
  const bool intel = b == 0x756e6547 && d == 0x49656e69 && c == 0x6c65746e;  // "GenuineIntel"
  if (!intel) return false;
  if (!__get_cpuid(1, &a, &b, &c, &d) || ((c >> 31) & 1) == 0) return false;  // no hypervisor
  __cpuid_count(0xA, 0, a, b, c, d);
  return (a & 0xff) == 0;
#else
  return false;
#endif
}

perf_event_attr make_attr(uint32_t type, uint64_t config, bool exclude_kernel) {
  perf_event_attr attr{};
  attr.size = sizeof(attr);
  attr.type = type;
  attr.config = config;
  attr.disabled = 1;
  attr.enable_on_exec = 1;
  attr.inherit = 1;  // follow threads and child processes
  attr.exclude_kernel = exclude_kernel ? 1 : 0;
  attr.exclude_hv = 1;
  attr.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
  return attr;
}

struct HardwareEvent {
  Counter counter;
  uint64_t config;
};
constexpr HardwareEvent kHardware[] = {
    {Counter::Cycles, PERF_COUNT_HW_CPU_CYCLES},
    {Counter::Instructions, PERF_COUNT_HW_INSTRUCTIONS},
    {Counter::CacheReferences, PERF_COUNT_HW_CACHE_REFERENCES},
    {Counter::CacheMisses, PERF_COUNT_HW_CACHE_MISSES},
    {Counter::Branches, PERF_COUNT_HW_BRANCH_INSTRUCTIONS},
    {Counter::BranchMisses, PERF_COUNT_HW_BRANCH_MISSES},
};

std::optional<double> ratio(std::optional<uint64_t> num, std::optional<uint64_t> den, double scale = 1.0) {
  if (!num || !den || *den == 0) return std::nullopt;
  return scale * static_cast<double>(*num) / static_cast<double>(*den);
}

}  // namespace

void PerfSample::add(Counter c, uint64_t v) {
  auto& slot = values[static_cast<size_t>(c)];
  slot = slot.value_or(0) + v;
}

PerfSample& PerfSample::operator+=(const PerfSample& other) {
  for (size_t i = 0; i < values.size(); ++i) {
    if (other.values[i]) values[i] = values[i].value_or(0) + *other.values[i];
  }
  return *this;
}

std::optional<double> PerfSample::ipc() const { return ratio(get(Counter::Instructions), get(Counter::Cycles)); }

std::optional<double> PerfSample::mpki() const {
  return ratio(get(Counter::CacheMisses), get(Counter::Instructions), 1000.0);
}

std::optional<double> PerfSample::branch_miss_rate() const {
  return ratio(get(Counter::BranchMisses), get(Counter::Branches));
}

PerfCapabilities probe_perf() {
  PerfCapabilities caps;
  caps.paranoid = paranoid_level();

  perf_event_attr hw = make_attr(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, true);
  hw.enable_on_exec = 0;
  UniqueFd hw_fd(perf_event_open(&hw, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
  caps.hardware = hw_fd.valid();
  if (!caps.hardware) {
    const int err = errno;
    if (counters_hidden_by_hypervisor()) {
      caps.note = "the hypervisor hides the CPU's counters (CPUID reports none; usual in WSL2 and cloud VMs).\n"
                  "           They need Linux booted directly on the machine, or a VM given a virtual PMU";
    } else if (err == ENOENT || err == ENODEV || err == EOPNOTSUPP) {
      caps.note = "no hardware PMU is exposed to this system (usual in VMs and WSL2)";
    } else if (err == EACCES || err == EPERM) {
      caps.note = std::format(
          "blocked by permissions (kernel.perf_event_paranoid={}); try: sudo sysctl kernel.perf_event_paranoid=1",
          caps.paranoid ? std::to_string(*caps.paranoid) : "?");
    } else {
      caps.note = std::format("perf_event_open failed: {}", std::strerror(err));
    }
  }

  perf_event_attr sw = make_attr(PERF_TYPE_SOFTWARE, PERF_COUNT_SW_TASK_CLOCK, !kernel_events_allowed());
  sw.enable_on_exec = 0;
  UniqueFd sw_fd(perf_event_open(&sw, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
  caps.software = sw_fd.valid();
  return caps;
}

PerfCounters PerfCounters::attach(pid_t pid) {
  PerfCounters pc;
  const auto open_event = [&](Counter counter, uint32_t type, uint64_t config, bool exclude_kernel) {
    perf_event_attr attr = make_attr(type, config, exclude_kernel);
    UniqueFd fd(perf_event_open(&attr, pid, -1, -1, PERF_FLAG_FD_CLOEXEC));
    if (fd.valid()) pc.events_.push_back(Event{std::move(fd), counter});
  };

  // Hardware events count user space only, so numbers mean the same at every paranoid level.
  const auto& pmus = hybrid_pmu_types();
  // A per-PMU event only runs while the task sits on that core type, so its enabled/running
  // ratio is not multiplexing and must not be used to scale.
  pc.scale_ = pmus.empty();
  for (const auto& hw : kHardware) {
    if (pmus.empty()) {
      open_event(hw.counter, PERF_TYPE_HARDWARE, hw.config, true);
    } else {
      for (uint32_t pmu : pmus) {
        open_event(hw.counter, PERF_TYPE_HARDWARE, (static_cast<uint64_t>(pmu) << 32) | hw.config, true);
      }
    }
  }

  const bool kernel_ok = kernel_events_allowed();
  open_event(Counter::TaskClockNs, PERF_TYPE_SOFTWARE, PERF_COUNT_SW_TASK_CLOCK, !kernel_ok);
  open_event(Counter::PageFaults, PERF_TYPE_SOFTWARE, PERF_COUNT_SW_PAGE_FAULTS, !kernel_ok);
  if (kernel_ok) {
    // These fire in kernel context and read as zero when kernel events are excluded.
    open_event(Counter::ContextSwitches, PERF_TYPE_SOFTWARE, PERF_COUNT_SW_CONTEXT_SWITCHES, false);
    open_event(Counter::CpuMigrations, PERF_TYPE_SOFTWARE, PERF_COUNT_SW_CPU_MIGRATIONS, false);
  }
  return pc;
}

PerfSample PerfCounters::read() const {
  PerfSample sample;
  for (const auto& ev : events_) {
    uint64_t buf[3] = {0, 0, 0};  // value, time enabled, time running
    const ssize_t n = ::read(ev.fd.get(), buf, sizeof(buf));
    if (n != static_cast<ssize_t>(sizeof(buf))) continue;
    uint64_t value = buf[0];
    if (scale_ && buf[2] > 0 && buf[2] < buf[1]) {
      value = static_cast<uint64_t>(static_cast<double>(value) * static_cast<double>(buf[1]) /
                                    static_cast<double>(buf[2]));
    }
    sample.add(ev.counter, value);
  }
  return sample;
}

}  // namespace corepilot
