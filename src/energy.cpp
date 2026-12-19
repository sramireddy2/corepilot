#include "energy.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>

#include <unistd.h>

#include "profile_store.hpp"
#include "util.hpp"

namespace corepilot {

namespace fs = std::filesystem;

namespace {

std::optional<double> read_number(const std::string& path) {
  const auto text = read_text(path);
  if (!text) return std::nullopt;
  return parse_double(*text);
}

std::vector<std::string> list_dir(const std::string& dir) {
  std::vector<std::string> names;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    names.push_back(it->path().filename().string());
  }
  std::sort(names.begin(), names.end());
  return names;
}

// A battery Hyper-V shows its guests (WSL2 included): the host's charge level and rate,
// with every value rescaled as if the pack held 5 Wh at 5 V.
bool is_rescaled_battery(const std::string& dir) {
  return read_text(dir + "/model_name").value_or("").find("Hyper-V Virtual Battery") != std::string::npos;
}

}  // namespace

std::optional<double> host_battery_wh_default() {
  if (const char* env = std::getenv("COREPILOT_BATTERY_WH"); env && *env) {
    const auto v = parse_double(env);
    return v && *v > 0 ? v : std::nullopt;
  }

  // A battery's full-charge capacity drifts over months, so a cached answer is good for a week.
  const std::string cache = ProfileStore::default_dir() + "/host_battery_wh";
  std::error_code ec;
  const auto written = fs::last_write_time(cache, ec);
  if (!ec && fs::file_time_type::clock::now() - written < std::chrono::hours(24 * 7)) {
    if (const auto v = read_number(cache); v && *v > 0) return v;
  }

  // WSL can run Windows programs. Ask Windows for the capacity in mWh, one line per battery.
  const char* command =
      "PS=$(command -v powershell.exe || echo /mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe); "
      "[ -x \"$PS\" ] || exit 1; "
      "timeout 20 \"$PS\" -NoProfile -NonInteractive -Command "
      "\"(Get-CimInstance -Namespace root\\\\wmi -ClassName BatteryFullChargedCapacity).FullChargedCapacity\" "
      "</dev/null 2>/dev/null";
  FILE* pipe = popen(command, "r");
  if (!pipe) return std::nullopt;
  double total_mwh = 0;
  char line[128];
  while (std::fgets(line, sizeof(line), pipe)) {
    if (const auto v = parse_double(trim(line)); v && *v > 0) total_mwh += *v;
  }
  pclose(pipe);
  if (total_mwh <= 0) return std::nullopt;

  const double wh = total_mwh / 1000.0;
  fs::create_directories(ProfileStore::default_dir(), ec);
  std::ofstream(cache) << wh << "\n";
  return wh;
}

EnergyMeter EnergyMeter::open(const EnergyRoots& roots) {
  EnergyMeter m;
  m.host_battery_wh_ = roots.host_battery_wh ? roots.host_battery_wh : host_battery_wh_default;

  // RAPL: one zone per CPU package, named intel-rapl:N (also on AMD). Zones with a second
  // colon are parts of a package and already inside its total; "psys" is the whole platform
  // and would count the packages twice.
  const std::string powercap = roots.sys + "/class/powercap";
  bool rapl_present = false;
  for (const auto& name : list_dir(powercap)) {
    if (!name.starts_with("intel-rapl:") || std::count(name.begin(), name.end(), ':') != 1) continue;
    const std::string dir = powercap + "/" + name;
    if (read_text(dir + "/name").value_or("").starts_with("psys")) continue;
    rapl_present = true;
    const auto now = read_number(dir + "/energy_uj");
    if (!now) continue;  // there, but not readable by this user
    Zone z;
    z.path = dir + "/energy_uj";
    z.range_uj = read_number(dir + "/max_energy_range_uj").value_or(0);
    z.last_uj = *now;
    m.zones_.push_back(std::move(z));
  }
  if (!m.zones_.empty()) {
    m.source_ = Source::Rapl;
    return m;
  }

  // Batteries. Mice and headsets also show up here, marked scope "Device".
  const std::string supplies = roots.sys + "/class/power_supply";
  bool any_battery = false;
  for (const auto& name : list_dir(supplies)) {
    const std::string dir = supplies + "/" + name;
    if (read_text(dir + "/type").value_or("") != "Battery") continue;
    if (read_text(dir + "/scope").value_or("") == "Device") continue;
    any_battery = true;
    m.batteries_.push_back(dir);
  }
  if (any_battery && m.battery_remaining_j() && m.on_battery()) {
    m.source_ = Source::Battery;
    for (const auto& dir : m.batteries_) {
      if (!is_rescaled_battery(dir)) continue;
      m.rescaled_ = true;
      m.scale_resolved_ = false;
      m.nominal_wh_ += read_number(dir + "/energy_full").value_or(0) / 1e6;
    }
    m.note_ = "screen included; a number needs about a minute of running";
    return m;
  }

  m.batteries_.clear();
  if (rapl_present) {
    m.note_ = "the CPU's energy counters are there but only root may read them; to allow it: "
              "sudo chmod a+r /sys/class/powercap/intel-rapl:*/energy_uj";
  } else if (any_battery) {
    m.note_ = "no CPU energy counters, and the battery only reports while the charger is unplugged";
  } else {
    m.note_ = "no CPU energy counters (RAPL) and no battery are visible to this system";
  }
  return m;
}

std::string EnergyMeter::scope() const {
  switch (source_) {
    case Source::Rapl: return "CPU packages (RAPL)";
    case Source::Battery: return "whole machine (battery gauge)";
    case Source::None: break;
  }
  return "not measured";
}

bool EnergyMeter::on_battery() const {
  for (const auto& dir : batteries_) {
    if (read_text(dir + "/status").value_or("") != "Discharging") return false;
  }
  return !batteries_.empty();
}

// Energy left in the batteries, in joules, before any rescaling. Packs report either energy
// (microwatt-hours) or charge (microamp-hours, turned into energy with the present voltage).
std::optional<double> EnergyMeter::battery_remaining_j() const {
  double total_wh = 0;
  for (const auto& dir : batteries_) {
    if (const auto e = read_number(dir + "/energy_now")) {
      total_wh += *e / 1e6;
    } else {
      const auto charge = read_number(dir + "/charge_now");
      const auto volts = read_number(dir + "/voltage_now");
      if (!charge || !volts) return std::nullopt;
      total_wh += (*charge / 1e6) * (*volts / 1e6);
    }
  }
  if (batteries_.empty()) return std::nullopt;
  return total_wh * 3600.0;
}

void EnergyMeter::sample() { sample_at(monotonic_seconds()); }

void EnergyMeter::sample_at(double now_s) {
  if (source_ == Source::Rapl) {
    for (auto& z : zones_) {
      const auto now = read_number(z.path);
      if (!now) continue;
      double delta = *now - z.last_uj;
      if (delta < 0) delta += z.range_uj;  // the counter wrapped
      if (delta > 0) used_j_ += delta / 1e6;
      z.last_uj = *now;
    }
    points_.push_back({now_s, used_j_});
  } else if (source_ == Source::Battery) {
    if (!on_battery()) {
      if (off_battery_.empty() || now_s - off_battery_.back() > 5.0) off_battery_.push_back(now_s);
      seen_value_ = false;
      return;
    }
    // Only a value seen to change marks a refresh of the gauge; in between it repeats the
    // old one. The value found on the first look (or the first after the charger) is of
    // unknown age, so it is remembered but not recorded.
    const auto left = battery_remaining_j();
    if (!left) return;
    if (seen_value_ && *left != last_value_) points_.push_back({now_s, *left});
    seen_value_ = true;
    last_value_ = *left;
  }
}

bool EnergyMeter::resolve_scale() {
  if (scale_resolved_) return scale_ > 0;
  scale_resolved_ = true;
  const auto real_wh = host_battery_wh_ ? host_battery_wh_() : std::nullopt;
  if (real_wh && nominal_wh_ > 0) {
    scale_ = *real_wh / nominal_wh_;
  } else {
    scale_ = 0;
    note_ = "this battery is a virtual one with rescaled values, and Windows could not be asked for the "
            "real capacity; set COREPILOT_BATTERY_WH to the battery's full-charge capacity in Wh";
  }
  return scale_ > 0;
}

std::optional<double> EnergyMeter::joules_between(double start_s, double end_s) {
  if (source_ == Source::None || end_s <= start_s) return std::nullopt;
  const double slack = 0.01;

  if (source_ == Source::Rapl) {
    // The running total at a moment, read off the samples around it.
    const auto at = [&](double t) -> std::optional<double> {
      if (points_.empty() || t < points_.front().t - slack || t > points_.back().t + slack) return std::nullopt;
      const auto hi = std::lower_bound(points_.begin(), points_.end(), t,
                                       [](const Point& p, double v) { return p.t < v; });
      if (hi == points_.end()) return points_.back().joules;
      if (hi == points_.begin() || hi->t - t < slack) return hi->joules;
      const auto lo = hi - 1;
      return lo->joules + (hi->joules - lo->joules) * (t - lo->t) / (hi->t - lo->t);
    };
    const auto a = at(start_s), b = at(end_s);
    if (!a || !b) return std::nullopt;
    return *b - *a;
  }

  for (double t : off_battery_) {
    if (t >= start_s - slack && t <= end_s + slack) return std::nullopt;
  }
  // The first and last refresh of the gauge inside the stretch.
  const Point* first = nullptr;
  const Point* last = nullptr;
  for (const Point& p : points_) {
    if (p.t < start_s || p.t > end_s + slack) continue;
    if (!first) first = &p;
    last = &p;
  }
  if (!first || last->t - first->t < kMinSpanS) return std::nullopt;
  if (!resolve_scale()) return std::nullopt;
  const double watts = (first->joules - last->joules) / (last->t - first->t) * scale_;
  if (watts < 0) return std::nullopt;
  return watts * (end_s - start_s);
}

std::optional<double> EnergyMeter::watts_now() {
  if (source_ != Source::Battery || !on_battery()) return std::nullopt;
  double watts = 0;
  for (const auto& dir : batteries_) {
    if (const auto p = read_number(dir + "/power_now")) {
      watts += std::abs(*p) / 1e6;
    } else {
      const auto amps = read_number(dir + "/current_now");
      const auto volts = read_number(dir + "/voltage_now");
      if (!amps || !volts) return std::nullopt;
      watts += std::abs(*amps) / 1e6 * (*volts / 1e6);
    }
  }
  if (!resolve_scale()) return std::nullopt;
  return watts * scale_;
}

}  // namespace corepilot
