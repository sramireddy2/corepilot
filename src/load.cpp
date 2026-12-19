#include "load.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <thread>

#include "util.hpp"

namespace corepilot {

std::map<int, CpuTicks> parse_cpu_ticks(std::string_view proc_stat) {
  std::map<int, CpuTicks> out;
  for (const std::string& line : split(proc_stat, '\n')) {
    // cpu3 user nice system idle iowait irq softirq steal guest guest_nice
    if (!line.starts_with("cpu") || line.size() < 4 || line[3] < '0' || line[3] > '9') continue;
    std::vector<uint64_t> fields;
    int cpu = -1;
    for (const std::string& word : split(line, ' ')) {
      if (word.empty()) continue;
      if (cpu < 0) {
        const auto id = parse_int(std::string_view(word).substr(3));
        if (!id || *id < 0) break;
        cpu = static_cast<int>(*id);
        continue;
      }
      const auto value = parse_int(word);
      if (!value || *value < 0) break;
      fields.push_back(static_cast<uint64_t>(*value));
    }
    if (cpu < 0 || fields.size() < 4) continue;
    const auto field = [&](size_t i) { return i < fields.size() ? fields[i] : 0; };
    CpuTicks t;
    t.busy = field(0) + field(1) + field(2) + field(5) + field(6) + field(7);
    t.total = t.busy + field(3) + field(4);
    out[cpu] = t;
  }
  return out;
}

double cpus_in_use(const std::map<int, CpuTicks>& before, const std::map<int, CpuTicks>& after,
                   const std::vector<int>& cpus) {
  double in_use = 0;
  for (int cpu : cpus) {
    const auto a = before.find(cpu), b = after.find(cpu);
    if (a == before.end() || b == after.end()) continue;
    if (b->second.total <= a->second.total || b->second.busy < a->second.busy) continue;
    const double share = static_cast<double>(b->second.busy - a->second.busy) /
                         static_cast<double>(b->second.total - a->second.total);
    in_use += std::clamp(share, 0.0, 1.0);
  }
  return in_use;
}

bool busy_enough_to_leave_unpinned(double in_use, int usable_cpus) {
  return in_use >= std::max(0.5, 0.1 * usable_cpus);
}

std::optional<double> measure_cpus_in_use(const std::vector<int>& cpus, double window_s, const std::string& proc) {
  if (const char* given = std::getenv("COREPILOT_OTHER_LOAD"); given && *given) {
    if (const auto value = parse_double(given); value && *value >= 0) return *value;
  }
  const auto first = read_text(proc + "/stat");
  if (!first) return std::nullopt;
  std::this_thread::sleep_for(std::chrono::duration<double>(window_s));
  const auto second = read_text(proc + "/stat");
  if (!second) return std::nullopt;
  const auto before = parse_cpu_ticks(*first), after = parse_cpu_ticks(*second);
  if (before.empty() || after.empty()) return std::nullopt;
  return cpus_in_use(before, after, cpus);
}

}  // namespace corepilot
