#pragma once
// Energy measurement. Two sources, the better one first:
//
//   RAPL     the CPU's own energy counters (/sys/class/powercap/intel-rapl:N/energy_uj).
//            CPU packages only, exact to the microjoule, good for any duration. On most
//            kernels only root may read them.
//   Battery  how fast the battery's remaining energy falls (/sys/class/power_supply/*/
//            energy_now). The whole machine, screen included, and only while running on
//            battery. The battery's gauge refreshes its numbers only every so often (about
//            every 30 seconds on the development laptop), so energy is taken between the
//            first and last refresh inside a stretch of time and scaled to its length;
//            stretches without two refreshes well apart are not reported.
//
// Neither exists in most virtual machines. WSL2 is the exception for the battery: it shows
// the laptop's battery with every value rescaled to a nominal 5 Wh pack, and the real
// capacity can be asked of Windows.

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace corepilot {

struct EnergyRoots {
  std::string sys = "/sys";
  // Full-charge capacity of the real battery in watt-hours, for a battery whose readings a
  // hypervisor has rescaled. Unset: use COREPILOT_BATTERY_WH, a cached answer, or ask Windows.
  std::function<std::optional<double>()> host_battery_wh;
};

class EnergyMeter {
 public:
  enum class Source { None, Rapl, Battery };

  // Never throws. With no usable source the meter reports nothing and note() says why.
  static EnergyMeter open(const EnergyRoots& roots = {});

  Source source() const { return source_; }
  bool available() const { return source_ != Source::None; }
  // What is measured, e.g. "CPU packages (RAPL)" or "whole machine (battery gauge)".
  std::string scope() const;
  // Why there is no measurement, or what to keep in mind about the one there is.
  const std::string& note() const { return note_; }
  // Roughly the shortest stretch of time a number can be given for.
  double min_window_s() const { return source_ == Source::Battery ? 2 * kMinSpanS + 10 : 0.0; }

  // Reads the source. Call about once a second while measuring, and at the start and end
  // of every stretch that will be asked about. `now_s` is monotonic time.
  void sample();
  void sample_at(double now_s);

  // Joules used between two moments. Empty when that cannot be told: no source, a stretch
  // too short for the battery gauge, the charger connected along the way, or a rescaled
  // battery whose real capacity is unknown.
  std::optional<double> joules_between(double start_s, double end_s);
  // The battery's own reading of the present draw, in watts. Battery only.
  std::optional<double> watts_now();

  // Two gauge refreshes this far apart are needed before a rate is believed.
  static constexpr double kMinSpanS = 25.0;

 private:
  struct Zone {
    std::string path;     // .../energy_uj
    double range_uj = 0;  // the counter wraps to zero after this
    double last_uj = 0;
  };
  struct Point {
    double t = 0;
    double joules = 0;  // RAPL: used since open(). Battery: remaining in the pack, unscaled.
  };

  std::optional<double> battery_remaining_j() const;
  bool on_battery() const;
  bool resolve_scale();

  Source source_ = Source::None;
  std::string note_;
  std::vector<Zone> zones_;
  std::vector<std::string> batteries_;  // power_supply directories
  std::function<std::optional<double>()> host_battery_wh_;

  std::vector<Point> points_;      // RAPL: every sample. Battery: every refresh of the gauge.
  double used_j_ = 0;              // RAPL running total
  std::vector<double> off_battery_;  // moments the charger was found connected
  bool seen_value_ = false;          // battery: a value has been read since open or the charger
  double last_value_ = 0;

  bool rescaled_ = false;    // the battery is a hypervisor's stand-in with normalised values
  double nominal_wh_ = 0;    // the full capacity that stand-in claims
  double scale_ = 1.0;
  bool scale_resolved_ = true;
};

// The full-charge capacity of the Windows host's battery in watt-hours, from
// COREPILOT_BATTERY_WH, an answer cached under COREPILOT_HOME, or PowerShell (WSL only).
std::optional<double> host_battery_wh_default();

}  // namespace corepilot
