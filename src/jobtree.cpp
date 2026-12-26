#include "jobtree.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string_view>

#include <dirent.h>
#include <unistd.h>

namespace corepilot {
namespace {

// Processes smaller than this are taken at their own figure: what they might share with
// others does not matter.
constexpr long kSizeableKb = 8 * 1024;

struct Process {
  pid_t parent = 0, group = 0;
  long long cpu_ticks = 0;
};

// /proc/PID/stat: "pid (name) state ppid pgrp ...". The name may hold spaces and brackets.
bool read_stat(const std::string& dir, Process& p) {
  std::ifstream in(dir + "/stat");
  std::string line;
  if (!std::getline(in, line)) return false;
  const size_t end_of_name = line.rfind(')');
  if (end_of_name == std::string::npos) return false;
  std::istringstream rest(line.substr(end_of_name + 1));
  std::string state, skipped;
  long long utime = 0, stime = 0;
  rest >> state >> p.parent >> p.group;
  for (int i = 0; i < 8; ++i) rest >> skipped;
  if (!(rest >> utime >> stime)) return false;
  p.cpu_ticks = utime + stime;
  return true;
}

// The sum of the named "Key:  123 kB" lines of a file; negative if it has none of them.
long sum_of(const std::string& path, std::initializer_list<std::string_view> keys) {
  std::ifstream in(path);
  long sum = -1;
  for (std::string line; std::getline(in, line);) {
    const size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    if (std::find(keys.begin(), keys.end(), std::string_view(line).substr(0, colon)) == keys.end()) continue;
    sum = std::max(sum, 0L) + std::strtol(line.c_str() + colon + 1, nullptr, 10);
  }
  return sum;
}

}  // namespace

std::map<pid_t, JobUse> read_job_use(const std::vector<pid_t>& roots, const std::string& proc) {
  std::map<pid_t, JobUse> jobs;
  std::map<pid_t, Process> processes;
  DIR* dir = opendir(proc.c_str());
  if (!dir) return jobs;
  while (const dirent* entry = readdir(dir)) {
    char* end = nullptr;
    const long pid = std::strtol(entry->d_name, &end, 10);
    if (pid <= 0 || *end != '\0') continue;
    Process p;
    if (read_stat(proc + "/" + entry->d_name, p)) processes.emplace(static_cast<pid_t>(pid), p);
  }
  closedir(dir);

  const auto is_root = [&](pid_t pid) { return std::find(roots.begin(), roots.end(), pid) != roots.end(); };
  // The job a process belongs to: its group's, or that of the nearest ancestor in one.
  const auto job_of = [&](pid_t pid) -> pid_t {
    for (int depth = 0; depth < 1000 && pid > 1; ++depth) {
      if (is_root(pid)) return pid;
      const auto it = processes.find(pid);
      if (it == processes.end()) return 0;
      if (is_root(it->second.group)) return it->second.group;
      pid = it->second.parent;
    }
    return 0;
  };

  static const long ticks_per_s = std::max(sysconf(_SC_CLK_TCK), 1L);
  struct Held {
    pid_t pid;
    long kb;
  };
  std::map<pid_t, std::vector<Held>> held;
  for (const auto& [pid, p] : processes) {
    const pid_t root = job_of(pid);
    if (root == 0) continue;
    JobUse& job = jobs[root];
    ++job.processes;
    job.cpu_usec += p.cpu_ticks * 1'000'000 / ticks_per_s;
    // (A process that has exited and is not yet reaped has none of these lines.)
    const long kb = sum_of(proc + "/" + std::to_string(pid) + "/status", {"RssAnon", "RssShmem", "VmSwap"});
    if (kb >= 0) held[root].push_back({pid, kb});
  }
  for (auto& [root, list] : held) {
    const bool may_share =
        std::count_if(list.begin(), list.end(), [](const Held& h) { return h.kb >= kSizeableKb; }) > 1;
    long total = 0;
    for (const Held& h : list) {
      long kb = h.kb;
      if (may_share && h.kb >= kSizeableKb) {
        const long share =
            sum_of(proc + "/" + std::to_string(h.pid) + "/smaps_rollup", {"Pss_Anon", "Pss_Shmem", "SwapPss"});
        if (share >= 0) kb = std::min(kb, share);
      }
      total += kb;
    }
    jobs[root].memory_kb = total;
  }
  return jobs;
}

}  // namespace corepilot
