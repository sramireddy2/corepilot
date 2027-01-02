#include "cgroup.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <optional>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace corepilot {
namespace {

bool write_file(const std::string& path, std::string_view text) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t n;
  do {
    n = ::write(fd, text.data(), text.size());
  } while (n < 0 && errno == EINTR);
  ::close(fd);
  return n == static_cast<ssize_t>(text.size());
}

bool all_digits(std::string_view s) {
  if (s.empty()) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

// Closes every descriptor from `first` to `last`.
void close_between(unsigned first, unsigned last) {
#ifdef SYS_close_range
  if (syscall(SYS_close_range, first, last, 0U) == 0) return;
#endif
  const long open_max = sysconf(_SC_OPEN_MAX);
  const unsigned end = std::min<unsigned>(last, open_max > 0 ? static_cast<unsigned>(open_max) : 4096U);
  for (unsigned fd = first; fd <= end; ++fd) ::close(static_cast<int>(fd));
}

// The watchdog: waits on a pipe from corepilot. A byte means the sweep is over; the pipe
// closing without one means corepilot died, and then every job group is killed.
[[noreturn]] void watch(int pipe_fd, const std::string& kill_path) {
  sigset_t all;
  sigfillset(&all);
  sigprocmask(SIG_SETMASK, &all, nullptr);  // a Ctrl-C meant for the sweep is not for us
  setsid();                                 // nor is a signal sent to its whole process group
  const int read_fd = fcntl(pipe_fd, F_DUPFD, 100);
  const int kill_fd = fcntl(::open(kill_path.c_str(), O_WRONLY), F_DUPFD, 101);
  if (const int null_fd = ::open("/dev/null", O_RDWR); null_fd >= 0) {
    for (int fd : {0, 1, 2}) dup2(null_fd, fd);  // do not hold the sweep's terminal or pipes open
  }
  close_between(3, 99);
  close_between(102, ~0U);
  char byte = 0;
  ssize_t n;
  do {
    n = ::read(read_fd, &byte, 1);
  } while (n < 0 && errno == EINTR);
  if (n == 0 && kill_fd >= 0) {
    const ssize_t ignored = ::write(kill_fd, "1", 1);
    (void)ignored;
  }
  _exit(0);
}

// Runs a command with nothing on its input and its errors dropped. True if it exited with
// 0; what it printed (the first few hundred bytes) goes to `output` if that is given.
bool run_quietly(const std::vector<std::string>& command, std::string* output) {
  int fds[2] = {-1, -1};
  if (pipe2(fds, O_CLOEXEC) != 0) return false;
  const pid_t pid = fork();
  if (pid < 0) {
    ::close(fds[0]);
    ::close(fds[1]);
    return false;
  }
  if (pid == 0) {
    if (const int null_fd = ::open("/dev/null", O_RDWR); null_fd >= 0) {
      dup2(null_fd, 0);
      dup2(null_fd, 2);
    }
    dup2(fds[1], 1);
    std::vector<char*> argv;
    for (const auto& arg : command) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());
    _exit(127);
  }
  ::close(fds[1]);
  char buffer[512];
  for (;;) {
    const ssize_t n = ::read(fds[0], buffer, sizeof(buffer));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    if (output && output->size() < sizeof(buffer)) output->append(buffer, static_cast<size_t>(n));
  }
  ::close(fds[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return false;
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace

std::string own_cgroup_path() {
  std::ifstream in("/proc/self/cgroup");
  for (std::string line; std::getline(in, line);) {
    if (!line.starts_with("0::")) continue;
    std::string path = line.substr(3);
    if (path.ends_with(" (deleted)")) path.resize(path.size() - 10);
    return path;
  }
  return "";
}

std::optional<CgroupUnit> cgroup_unit(const std::string& path) {
  std::optional<CgroupUnit> found;
  bool under_user_manager = false;
  size_t start = 0;
  while (start < path.size()) {
    const size_t slash = path.find('/', start);
    const std::string part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    if (part.ends_with(".scope") || part.ends_with(".service")) {
      found = CgroupUnit{part, under_user_manager};
      if (part.starts_with("user@") && part.ends_with(".service")) under_user_manager = true;
    }
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return found;
}

bool cgroup_is_delegated(const std::string& dir) {
  if (::access((dir + "/cgroup.procs").c_str(), W_OK) != 0) return false;
  // systemd marks a delegated group with an attribute where it can (not in every version,
  // and a user's systemd cannot always set it); otherwise it is asked.
  for (const char* name : {"user.delegate", "trusted.delegate"}) {
    char value[8] = {};
    if (::getxattr(dir.c_str(), name, value, sizeof(value) - 1) >= 1 && value[0] == '1') return true;
  }
  const std::string_view root = "/sys/fs/cgroup";
  if (!dir.starts_with(root)) return false;
  const auto unit = cgroup_unit(dir.substr(root.size()));
  if (!unit) return false;
  std::vector<std::string> command = {"systemctl"};
  if (unit->of_user_manager) command.push_back("--user");
  command.insert(command.end(), {"show", "--property", "Delegate", "--value", "--", unit->name});
  std::string answer;
  return run_quietly(command, &answer) && answer.starts_with("yes");
}

bool cgroup_is_plain_session(const std::string& path) {
  if (path == "/init.scope") return true;
  // "/user.slice/user-<uid>.slice/session-<id>.scope"
  std::string_view rest = path;
  const std::string_view head = "/user.slice/user-";
  if (!rest.starts_with(head)) return false;
  rest.remove_prefix(head.size());
  const size_t slice = rest.find(".slice/session-");
  if (slice == std::string_view::npos || !all_digits(rest.substr(0, slice))) return false;
  rest.remove_prefix(slice + std::string_view(".slice/session-").size());
  return rest.ends_with(".scope") && rest.find('/') == std::string_view::npos && rest.size() > 6;
}

bool user_lingers() {
  // id, not getpwuid(): that one may load the system's own lookup libraries, which the
  // statically linked program of a release must not do.
  std::string user;
  if (!run_quietly({"id", "-un"}, &user)) return false;
  while (!user.empty() && user.back() == '\n') user.pop_back();
  if (user.empty() || user.find('/') != std::string::npos) return false;
  return ::access(("/var/lib/systemd/linger/" + user).c_str(), F_OK) == 0;
}

bool may_move_to_scope(const std::string& path) {
  if (path == "/init.scope") return true;  // WSL: its session for the user lasts as long as the distribution runs
  return cgroup_is_plain_session(path) && user_lingers();
}

std::vector<std::string> scope_command(const std::vector<std::string>& argv) {
  std::vector<std::string> command = {"systemd-run", "--user", "--scope", "--quiet",
                                      "-p",          "Delegate=yes", "--"};
  command.insert(command.end(), argv.begin(), argv.end());
  return command;
}

bool can_start_scope() { return run_quietly(scope_command({"true"}), nullptr); }

std::unique_ptr<SweepCgroup> SweepCgroup::create(const std::string& base, std::string* why_not) {
  const auto fail = [&](const std::string& what) -> std::unique_ptr<SweepCgroup> {
    if (why_not) *why_not = std::format("{}: {}", what, std::strerror(errno));
    return nullptr;
  };
  std::unique_ptr<SweepCgroup> g(new SweepCgroup);
  g->base_ = base;
  g->dir_ = std::format("{}/corepilot-{}", base, getpid());
  g->supervisor_dir_ = g->dir_ + "/supervisor";
  g->jobs_dir_ = g->dir_ + "/jobs";
  if (::mkdir(g->dir_.c_str(), 0755) != 0) return fail("cannot create " + g->dir_);
  if (::mkdir(g->supervisor_dir_.c_str(), 0755) != 0 || ::mkdir(g->jobs_dir_.c_str(), 0755) != 0) {
    const int saved = errno;
    ::rmdir(g->supervisor_dir_.c_str());
    ::rmdir(g->dir_.c_str());
    errno = saved;
    g->dir_.clear();  // nothing for the destructor to undo
    return fail("cannot create groups in " + base);
  }
  if (!write_file(g->supervisor_dir_ + "/cgroup.procs", std::to_string(getpid()))) {
    const int saved = errno;
    ::rmdir(g->supervisor_dir_.c_str());
    ::rmdir(g->jobs_dir_.c_str());
    ::rmdir(g->dir_.c_str());
    errno = saved;
    g->dir_.clear();
    return fail("cannot move into " + g->supervisor_dir_);
  }
  // Memory accounting for the jobs' group, for its page counters. It can be switched on
  // only where the groups above hold no processes of their own; without it the machine's
  // counters are used, which is good enough.
  g->enabled_memory_at_base_ = write_file(base + "/cgroup.subtree_control", "+memory");
  write_file(g->dir_ + "/cgroup.subtree_control", "+memory");
  // And for each job's group, so that a job's memory can be read and limited.
  g->accounts_memory_ = write_file(g->jobs_dir_ + "/cgroup.subtree_control", "+memory");

  int fds[2] = {-1, -1};
  if (pipe2(fds, O_CLOEXEC) == 0) {
    const std::string kill_path = g->jobs_dir_ + "/cgroup.kill";
    const pid_t pid = fork();
    if (pid == 0) {
      ::close(fds[1]);
      watch(fds[0], kill_path);
    }
    ::close(fds[0]);
    if (pid > 0) {
      g->watchdog_ = pid;
      g->watchdog_fd_ = fds[1];
    } else {
      ::close(fds[1]);
    }
  }
  return g;
}

SweepCgroup::~SweepCgroup() {
  if (dir_.empty()) return;
  if (watchdog_ > 0) {
    const ssize_t ignored = ::write(watchdog_fd_, "x", 1);
    (void)ignored;
    ::close(watchdog_fd_);
    while (waitpid(watchdog_, nullptr, 0) < 0 && errno == EINTR) {
    }
  }
  // Undo in the order the kernel allows: the jobs' groups, the controller, ourselves back
  // where we came from, then the rest. Whatever fails is left for systemd, which removes
  // a scope's groups when its last process is gone.
  // A killed job's processes take a moment to be gone; a group cannot be removed before.
  for (int attempt = 0; attempt < 50; ++attempt) {
    remove_leftovers();
    if (std::none_of(leftover_.begin(), leftover_.end(), [](const Leftover& l) { return l.killed; })) break;
    usleep(10'000);
  }
  ::rmdir(jobs_dir_.c_str());
  write_file(dir_ + "/cgroup.subtree_control", "-memory");
  if (enabled_memory_at_base_) write_file(base_ + "/cgroup.subtree_control", "-memory");
  if (write_file(base_ + "/cgroup.procs", std::to_string(getpid()))) {
    ::rmdir(supervisor_dir_.c_str());
    ::rmdir(dir_.c_str());
  }
}

std::string SweepCgroup::add_job() {
  remove_leftovers();
  std::string dir = std::format("{}/j{}", jobs_dir_, next_job_++);
  if (::mkdir(dir.c_str(), 0755) != 0) return "";
  return dir;
}

void SweepCgroup::remove_job(const std::string& job_dir, bool killed) {
  if (job_dir.empty()) return;
  if (::rmdir(job_dir.c_str()) != 0 && errno == EBUSY) leftover_.push_back({job_dir, killed});
}

void SweepCgroup::remove_leftovers() {
  std::erase_if(leftover_, [](const Leftover& l) { return ::rmdir(l.dir.c_str()) == 0 || errno != EBUSY; });
}

bool SweepCgroup::attach(const std::string& job_dir, pid_t pid) {
  return write_file(job_dir + "/cgroup.procs", std::to_string(pid));
}

bool SweepCgroup::freeze(const std::string& job_dir, bool frozen) {
  return write_file(job_dir + "/cgroup.freeze", frozen ? "1" : "0");
}

bool SweepCgroup::kill_all(const std::string& job_dir) { return write_file(job_dir + "/cgroup.kill", "1"); }

long SweepCgroup::memory_kb(const std::string& job_dir) {
  std::ifstream stat(job_dir + "/memory.stat");
  if (!stat) return -1;
  unsigned long long bytes = 0, in_both = 0, value = 0;
  int found = 0;
  for (std::string key; found < 3 && stat >> key >> value;) {
    if (key == "anon" || key == "shmem") {
      bytes += value;
      ++found;
    } else if (key == "swapcached") {
      in_both = value;  // in memory and in swap at once: counted on both sides
      ++found;
    }
  }
  if (found == 0) return -1;
  if (std::ifstream swap(job_dir + "/memory.swap.current"); swap >> value) bytes += value;
  return static_cast<long>((bytes > in_both ? bytes - in_both : bytes) / 1024);
}

long long SweepCgroup::cpu_usec(const std::string& job_dir) {
  std::ifstream stat(job_dir + "/cpu.stat");
  std::string key;
  long long value = 0;
  while (stat >> key >> value) {
    if (key == "usage_usec") return value;
  }
  return -1;
}

bool SweepCgroup::limit_memory(const std::string& job_dir, uint64_t limit_kb) {
  if (!write_file(job_dir + "/memory.max", std::to_string(limit_kb * 1024))) return false;
  // Without these the job would first be slowed to a crawl against its limit, its pages
  // going to swap and back, and then lose one process at a time.
  write_file(job_dir + "/memory.swap.max", "0");
  write_file(job_dir + "/memory.oom.group", "1");
  return true;
}

bool SweepCgroup::killed_for_memory(const std::string& job_dir) {
  std::ifstream events(job_dir + "/memory.events");
  std::string key;
  unsigned long long value = 0;
  while (events >> key >> value) {
    if (key == "oom_kill") return value > 0;
  }
  return false;
}

}  // namespace corepilot
