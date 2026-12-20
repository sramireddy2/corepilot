#pragma once
// Control groups (cgroup v2) of a sweep's own: one for corepilot, one for each job.
//
// With a group per job, three things work that signals and process groups cannot do:
//   - a job is paused by freezing its group, which the job cannot see or resist, and which
//     catches every process it started, also those that left its process group;
//   - a job is stopped by killing its group, so nothing it forked outlives it; and if
//     corepilot itself is killed, a small watchdog kills all the jobs' groups;
//   - memory pressure is read for the sweep's jobs alone, so another program's swapping is
//     not taken for theirs.
//
// None of this needs root, but it needs a group that is ours to divide: one that systemd
// delegated (a scope or service started with Delegate=yes). A shell at a login prompt is
// not in one. From there corepilot starts itself again inside a delegated scope of the
// user's systemd, which takes a few hundredths of a second. It does that only from a
// plain login session, never from a group someone set limits on: moving out of that would
// drop the limits.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <sys/types.h>

namespace corepilot {

// This process's group as the kernel names it ("/user.slice/..."), or empty (cgroup v1).
std::string own_cgroup_path();

// The systemd unit a group path lies in (the innermost scope or service on the path), and
// whether that unit belongs to a user's systemd rather than the system's.
struct CgroupUnit {
  std::string name;
  bool of_user_manager = false;
};
std::optional<CgroupUnit> cgroup_unit(const std::string& path);

// Whether the group in this directory is writable by us and was delegated by systemd:
// marked so, or systemd says so of its unit when asked.
bool cgroup_is_delegated(const std::string& dir);

// Whether a group path is where a login shell starts, with nothing set on it by anyone:
// "/user.slice/user-N.slice/session-X.scope", or WSL's "/init.scope".
bool cgroup_is_plain_session(const std::string& path);

// Whether the user's systemd keeps running after the user logs out ("lingering", switched
// on with `loginctl enable-linger`). Without it, everything that systemd runs for the user
// is stopped at logout, while what was started from a login session and left behind
// (nohup, tmux, screen) keeps running.
bool user_lingers();

// Whether corepilot, found in this group, may start itself again inside a scope of the
// user's systemd: only from a plain login session, and only if a sweep left running there
// would not be stopped at logout when it would not have been before.
bool may_move_to_scope(const std::string& path);

// The command that starts `argv` inside a delegated scope of the user's systemd.
std::vector<std::string> scope_command(const std::vector<std::string>& argv);

// Whether that command works here: runs it once on `true`.
bool can_start_scope();

class SweepCgroup {
 public:
  // Sets up inside the group at `base`, which must be ours to divide: a group for this
  // sweep, in it one for corepilot (which moves there) and one that will hold the jobs'
  // groups, and the watchdog. Nothing on failure, with the reason in `why_not`.
  static std::unique_ptr<SweepCgroup> create(const std::string& base, std::string* why_not = nullptr);

  // Takes the watchdog off duty, moves corepilot back and removes the groups. Jobs still
  // running are not touched: stopping them is the caller's business.
  ~SweepCgroup();
  SweepCgroup(const SweepCgroup&) = delete;
  SweepCgroup& operator=(const SweepCgroup&) = delete;

  const std::string& dir() const { return dir_; }            // the sweep's group
  const std::string& jobs_dir() const { return jobs_dir_; }  // parent of the jobs' groups

  // A new, empty group for one job; an empty string if it cannot be made.
  std::string add_job();
  // Removes a job's group once the job is over. While processes are still in it (ones the
  // job left behind, or ones just killed and not yet gone, which is what `killed` says),
  // it stays, and is removed later.
  void remove_job(const std::string& job_dir, bool killed = false);

  // Moves a process into a job's group.
  static bool attach(const std::string& job_dir, pid_t pid);
  static bool freeze(const std::string& job_dir, bool frozen);
  // Kills every process in the group (Linux 5.14 and newer).
  static bool kill_all(const std::string& job_dir);

  // Whether the jobs' groups count their own memory, which the next three need.
  bool accounts_memory() const { return accounts_memory_; }
  // What a job holds now that cannot simply be dropped: anonymous and shared memory, and
  // what of it has been moved to swap. In kB; negative if it cannot be read.
  static long memory_kb(const std::string& job_dir);
  // CPU time the job has used so far, in microseconds; negative if it cannot be read.
  static long long cpu_usec(const std::string& job_dir);
  // A hard limit on a job's memory, with no swap to fall back on: a job that needs more
  // is killed whole by the kernel, and only that job.
  static bool limit_memory(const std::string& job_dir, uint64_t limit_kb);
  // Whether the kernel killed the job for going over its limit.
  static bool killed_for_memory(const std::string& job_dir);

 private:
  SweepCgroup() = default;
  void remove_leftovers();

  struct Leftover {
    std::string dir;
    bool killed = false;
  };
  std::vector<Leftover> leftover_;  // job groups that could not be removed yet

  std::string base_, dir_, supervisor_dir_, jobs_dir_;
  bool enabled_memory_at_base_ = false;
  bool accounts_memory_ = false;
  size_t next_job_ = 0;
  pid_t watchdog_ = -1;
  int watchdog_fd_ = -1;
};

}  // namespace corepilot
