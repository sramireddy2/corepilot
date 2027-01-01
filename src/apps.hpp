#pragma once
// Application integrations: works out what kind of program a job is, and what has to be
// set so that it really runs with the thread count CorePilot chose.
//
// Detection is static and best-effort. It looks at the command (through `sh -c`, `env`,
// `taskset`, `uv run` and similar wrappers), at the imports of Python scripts and the local
// modules they pull in, at the shared libraries of native binaries, and at shebang lines.
// It never runs anything. What it finds is used for three things:
//   - variables that are only safe to set for the right program (JAVA_TOOL_OPTIONS, MAKEFLAGS);
//   - narrowing the search when a job cannot use a second thread (plain Python);
//   - telling the user what is and is not under control, e.g. a hard-coded n_jobs=8.
// Thread-count variables that are harmless to programs that do not read them are set for
// every job, detected or not, so a missed detection does not cause oversubscription.

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config.hpp"
#include "jobs.hpp"

namespace corepilot {

struct AppReport {
  std::vector<std::string> runtimes;  // ids such as "openmp", "blas", "xgboost", "python"
  std::vector<std::string> evidence;  // why, e.g. "fit.py imports xgboost"
  std::vector<std::string> warnings;  // things CorePilot cannot steer from outside
  bool single_threaded = false;       // confident that no job can use a second thread
  bool nested_pools = false;          // a job starts joblib worker processes of its own
  size_t commands = 0;                // programs looked at

  bool has(std::string_view id) const;
  void add_runtime(const std::string& id, const std::string& why);
  void warn(const std::string& text);
};

// One command, as it would be passed to exec. `env` holds extra variables (the job file's).
AppReport detect_command(const std::vector<std::string>& argv, const std::string& cwd,
                         const std::vector<std::pair<std::string, std::string>>& env = {});

// Every job of a sweep. Scripts and binaries shared between jobs are read once.
AppReport detect_jobs(const JobSet& jobs);

// A report for a runtime named by the user (--app), bypassing detection.
AppReport report_for(const std::vector<std::string>& runtime_ids);
bool known_runtime(std::string_view id);
std::string known_runtime_list();

// Display name and what CorePilot does for a runtime id.
std::string runtime_title(std::string_view id);
std::string runtime_control(std::string_view id);

struct EnvContext {
  ExecConfig cfg;
  bool confined = false;        // each job is restricted to its own CPUs
  bool oversubscribed = false;  // more threads than CPUs
  bool virtualized = false;     // virtual CPUs can be descheduled by the host at any time
};

struct EnvVar {
  std::string name;
  std::string value;
  bool soft = false;  // a policy default; a value the user already set is kept
};

// Whether the CPUs a job may run on are the only thing that tells it how many threads to
// start. Such jobs are confined even where nothing was measured: left free, each of them
// would start a thread for every CPU of the machine.
bool needs_confining(const AppReport& apps);

// True when idle OpenMP and OpenBLAS threads should sleep instead of spinning: whenever a
// spinning thread could be holding a CPU that another thread needs.
bool wants_passive_waiting(const EnvContext& ctx);

// Variables for a job at this shape: thread counts for every known runtime, the extras a
// job file asked for, program-specific settings, and waiting policy.
std::vector<EnvVar> runtime_environment(const AppReport& apps, const std::vector<std::string>& extra_thread_vars,
                                        const EnvContext& ctx);

}  // namespace corepilot
