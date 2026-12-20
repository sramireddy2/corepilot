#pragma once
// Starting and reaping child processes: fork/exec with CPU affinity, environment,
// output redirection, its own process group, a pidfd and attached perf counters.

#include <string>
#include <utility>
#include <vector>

#include <sys/types.h>

#include "perf.hpp"
#include "util.hpp"

namespace corepilot {

struct SpawnSpec {
  std::vector<std::string> argv;
  std::vector<std::pair<std::string, std::string>> env;  // added to the inherited environment
  std::vector<int> cpus;         // affinity; empty keeps the parent's
  std::string cwd;               // empty keeps the parent's
  std::string output_path;       // stdout and stderr go here; empty inherits them
  bool null_stdin = false;
  bool new_process_group = true; // lets the whole job tree be signalled at once
  bool attach_perf = true;
  std::string cgroup_dir;        // a control group to put the process in before it starts; empty for none
};

struct Child {
  pid_t pid = -1;
  UniqueFd pidfd;  // becomes readable when the process exits
  PerfCounters perf;
  double start_s = 0;
  bool own_group = false;
  bool in_cgroup = false;  // it was put in the control group asked for
};

struct ExitStatus {
  int exit_code = -1;   // valid when term_signal == 0
  int term_signal = 0;  // non-zero if killed by a signal
  double elapsed_s = 0;
  double user_s = 0;
  double sys_s = 0;
  long max_rss_kb = 0;
  long voluntary_cs = 0;
  long involuntary_cs = 0;
  long minor_faults = 0;
  long major_faults = 0;
  PerfSample perf;

  bool ok() const { return term_signal == 0 && exit_code == 0; }
};

// Throws Error if the process cannot be created or the program cannot be executed.
// Must be called from a single-threaded process.
Child spawn(const SpawnSpec& spec);

// Blocks until the child exits, then collects its status, rusage and counters.
ExitStatus reap(Child& child);

// Signals the child's process group (or just the child if it has none of its own).
void signal_child(const Child& child, int sig);

}  // namespace corepilot
