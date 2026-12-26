#pragma once
// What a running job holds and has used, read from /proc: for jobs that have no control
// group to ask (see cgroup.hpp).
//
// A job is the process that was started, everything in its process group, and all their
// descendants. A process that left the group and whose parent is gone cannot be told from
// anyone else's and is missed; a control group would still count it.

#include <map>
#include <string>
#include <vector>

#include <sys/types.h>

namespace corepilot {

struct JobUse {
  long memory_kb = -1;     // anonymous and shared memory held, in memory or in swap; negative if unreadable
  long long cpu_usec = 0;  // CPU time used so far
  int processes = 0;
};

// Reads the jobs whose first processes are `roots` (each the leader of its own process
// group), in one pass over /proc. A job that is not there any more is missing from the
// result.
//
// Memory that several processes share after a fork is counted once. Each process's own
// figure counts it in full (measured: one process holding 400 MB with four forked
// children adds up to 2020 MB), so where more than one process of a job is sizeable, the
// kernel is asked to split what they share. That makes it walk their page tables (about
// 1 ms for 400 MB), which is why it is not always asked.
std::map<pid_t, JobUse> read_job_use(const std::vector<pid_t>& roots, const std::string& proc = "/proc");

}  // namespace corepilot
