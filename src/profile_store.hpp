#pragma once
// Stored measurements, so a workload that comes back starts from what was learned.
//
// An append-only tab-separated log, one measurement per line, under
// $COREPILOT_HOME, $XDG_DATA_HOME/corepilot or ~/.local/share/corepilot.
// (SQLite is the planned backend; this keeps the same interface with no dependency.)

#include <cstddef>
#include <string>
#include <vector>

#include "config.hpp"

namespace corepilot {

struct ProfileRecord {
  std::string kind;      // "sweep" or "run"
  std::string workload;  // job file name, or a command fingerprint
  std::string machine;   // Topology::signature()
  ExecConfig cfg;
  size_t jobs = 0;       // successful jobs in this measurement
  double wall_s = 0;
  long long unix_time = 0;
};

struct ProfileSummary {
  ExecConfig cfg;
  size_t jobs = 0;
  double wall_s = 0;
  size_t samples = 0;

  double throughput() const { return wall_s > 0 ? static_cast<double>(jobs) / wall_s : 0.0; }
  double mean_wall_per_job() const { return jobs > 0 ? wall_s / static_cast<double>(jobs) : 0.0; }
};

class ProfileStore {
 public:
  ProfileStore();                          // default location
  explicit ProfileStore(std::string dir);

  static std::string default_dir();

  void append(const ProfileRecord& record) const;
  std::vector<ProfileRecord> all() const;

  // Measurements for one workload on one machine, combined per configuration.
  std::vector<ProfileSummary> summarize(const std::string& kind, const std::string& workload,
                                        const std::string& machine) const;

  const std::string& path() const { return path_; }

 private:
  std::string dir_;
  std::string path_;
};

}  // namespace corepilot
