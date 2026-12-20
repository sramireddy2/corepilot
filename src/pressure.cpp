#include "pressure.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "util.hpp"

namespace corepilot {

std::optional<PressureLine> parse_pressure(std::string_view text, std::string_view kind) {
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string_view::npos) end = text.size();
    const std::string_view line = text.substr(pos, end - pos);
    pos = end + 1;
    if (!line.starts_with(kind) || line.size() <= kind.size() || line[kind.size()] != ' ') continue;

    PressureLine out;
    bool have_total = false;
    std::istringstream fields{std::string(line.substr(kind.size() + 1))};
    std::string field;
    while (fields >> field) {
      const size_t eq = field.find('=');
      if (eq == std::string::npos) continue;
      const std::string key = field.substr(0, eq);
      const std::string value = field.substr(eq + 1);
      char* stop = nullptr;
      if (key == "total") {
        const unsigned long long v = std::strtoull(value.c_str(), &stop, 10);
        if (stop == value.c_str() || *stop != '\0') return std::nullopt;
        out.total_us = v;
        have_total = true;
      } else {
        const double v = std::strtod(value.c_str(), &stop);
        if (stop == value.c_str() || *stop != '\0') return std::nullopt;
        if (key == "avg10") out.avg10 = v;
        else if (key == "avg60") out.avg60 = v;
        else if (key == "avg300") out.avg300 = v;
      }
    }
    if (!have_total) return std::nullopt;
    return out;
  }
  return std::nullopt;
}

std::string pressure_dir() {
  if (const char* dir = std::getenv("COREPILOT_PRESSURE_DIR"); dir && *dir) return dir;
  return "/proc/pressure";
}

namespace {

std::optional<PressureLine> read_pressure_file(const std::string& path) {
  std::ifstream in(path);
  if (!in) return std::nullopt;
  std::ostringstream text;
  text << in.rdbuf();
  return parse_pressure(text.str());
}

std::optional<SwapCounts> read_counters(const std::string& path, const std::string& in_key,
                                        const std::string& out_key) {
  std::ifstream in(path);
  if (!in) return std::nullopt;
  SwapCounts counts;
  std::string key;
  unsigned long long value = 0;
  while (in >> key >> value) {
    if (key == in_key) counts.in = value;
    else if (key == out_key) counts.out = value;
  }
  return counts;
}

}  // namespace

std::optional<PressureLine> read_pressure(const std::string& resource, const std::string& dir) {
  return read_pressure_file(dir + "/" + resource);
}

PressureSource machine_pressure(const std::string& dir) {
  PressureSource s;
  s.cpu = dir + "/cpu";
  s.memory = dir + "/memory";
  s.io = dir + "/io";
  s.counters = dir == "/proc/pressure" ? std::string("/proc/vmstat") : dir + "/vmstat";
  return s;
}

PressureSource cgroup_pressure(const std::string& cgroup_dir) {
  PressureSource s;
  s.cpu = cgroup_dir + "/cpu.pressure";
  s.memory = cgroup_dir + "/memory.pressure";
  s.io = cgroup_dir + "/io.pressure";
  if (std::ifstream(cgroup_dir + "/memory.stat")) {
    s.counters = cgroup_dir + "/memory.stat";
    s.in_key = "workingset_refault_anon";
    s.out_key = "pgsteal";
  } else {
    s.counters = "/proc/vmstat";
  }
  return s;
}

PressureTotals read_pressure_totals(const PressureSource& source) {
  PressureTotals t;
  if (const auto p = read_pressure_file(source.cpu)) t.cpu_us = p->total_us;
  if (const auto p = read_pressure_file(source.memory)) t.memory_us = p->total_us;
  if (const auto p = read_pressure_file(source.io)) t.io_us = p->total_us;
  return t;
}

PressureTotals read_pressure_totals(const std::string& dir) { return read_pressure_totals(machine_pressure(dir)); }

std::optional<double> stalled_share(std::optional<uint64_t> before_us, std::optional<uint64_t> after_us,
                                    double seconds) {
  if (!before_us || !after_us || seconds <= 0 || *after_us < *before_us) return std::nullopt;
  return std::clamp(static_cast<double>(*after_us - *before_us) / 1e6 / seconds, 0.0, 1.0);
}

std::optional<SwapCounts> read_swap_counts(const std::string& dir) {
  const PressureSource s = machine_pressure(dir);
  return read_counters(s.counters, s.in_key, s.out_key);
}

std::optional<MemoryReading> read_memory_reading(const PressureSource& source) {
  const auto memory = read_pressure_file(source.memory);
  if (!memory) return std::nullopt;
  MemoryReading r;
  r.memory_us = memory->total_us;
  if (const auto io = read_pressure_file(source.io)) r.io_us = io->total_us;
  if (const auto swap = read_counters(source.counters, source.in_key, source.out_key)) {
    r.swapins = swap->in;
    r.swapouts = swap->out;
  }
  return r;
}

std::optional<MemoryReading> read_memory_reading(const std::string& dir) {
  return read_memory_reading(machine_pressure(dir));
}

MemoryGovernor::MemoryGovernor(int workers, Params params)
    : params_(params),
      workers_(std::max(workers, 1)),
      limit_(workers_),
      lowest_(workers_),
      calm_needed_(std::max(params.calm_samples, 1)) {}

void MemoryGovernor::begin_wave(int workers) {
  workers = std::max(workers, 1);
  const bool lowered = limit_ < workers_;
  workers_ = workers;
  limit_ = lowered ? std::min(limit_, workers) : workers;
  lowest_ = limit_;
  cut_ = false;
  worst_ = 0;
  have_last_ = false;  // no jobs ran between the waves: start from a fresh reading
}

int MemoryGovernor::update(double now_s, const MemoryReading& reading, int active) {
  if (!have_last_) {
    have_last_ = true;
    last_s_ = now_s;
    last_ = reading;
    return limit_;
  }
  const double dt = now_s - last_s_;
  if (dt < params_.interval_s) return limit_;
  // A counter that went backwards reads as nothing.
  const auto rate = [dt](uint64_t before, uint64_t after) {
    return after >= before ? static_cast<double>(after - before) / dt : 0.0;
  };
  double share = std::clamp(rate(last_.memory_us, reading.memory_us) / 1e6, 0.0, 1.0);
  if (rate(last_.swapins, reading.swapins) >= params_.swap_pages_per_s &&
      rate(last_.swapouts, reading.swapouts) >= params_.swap_pages_per_s) {
    // Pages are going out to swap and coming back: waiting for the disk is waiting for
    // memory.
    share = std::max(share, std::clamp(rate(last_.io_us, reading.io_us) / 1e6, 0.0, 1.0));
  }
  last_s_ = now_s;
  last_ = reading;
  worst_ = std::max(worst_, share);

  if (share >= params_.high) {
    calm_ = 0;
    if (settling_) {
      settling_ = false;
    } else if (limit_ > 1 && active >= 1 && active <= limit_) {
      // (Only once the last cut has taken effect, that is once no more jobs are active
      // than the limit allows.)
      const int from = std::min(limit_, active);
      limit_ = std::max(1, raised_ ? from - 1 : from / 2);
      lowest_ = std::min(lowest_, limit_);
      cut_ = true;
      if (raised_) calm_needed_ = std::min(calm_needed_ * 2, std::max(params_.calm_samples, 1) * 32);
      raised_ = false;
      settling_ = true;
    }
  } else if (share < params_.low) {
    settling_ = false;
    if (++calm_ >= calm_needed_ && limit_ < workers_) {
      ++limit_;
      calm_ = 0;
      raised_ = true;
    }
  } else {
    calm_ = 0;
    settling_ = false;
  }
  return limit_;
}

}  // namespace corepilot
