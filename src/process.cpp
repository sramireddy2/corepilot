#include "process.hpp"

#include "cgroup.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <format>

#include <fcntl.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace corepilot {

namespace {

enum Stage : int { kAffinity = 1, kChdir, kOutput, kExec };

const char* stage_name(int stage) {
  switch (stage) {
    case kAffinity: return "setting CPU affinity";
    case kChdir: return "changing directory";
    case kOutput: return "opening the output file";
    default: return "exec";
  }
}

// Child side: report why startup failed over the error pipe, then exit.
[[noreturn]] void child_fail(int err_fd, int stage) {
  const int msg[2] = {errno, stage};
  const ssize_t ignored = ::write(err_fd, msg, sizeof(msg));
  (void)ignored;
  _exit(127);
}

double seconds(const timeval& tv) {
  return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) * 1e-6;
}

}  // namespace

Child spawn(const SpawnSpec& spec) {
  if (spec.argv.empty()) throw Error("empty command");

  // sync pipe: the child waits on it so counters can be attached before exec.
  // error pipe: close-on-exec, so EOF means exec worked and data means it did not.
  int fds[2];
  if (pipe2(fds, O_CLOEXEC) != 0) throw errno_error("pipe2");
  UniqueFd sync_r(fds[0]), sync_w(fds[1]);
  if (pipe2(fds, O_CLOEXEC) != 0) throw errno_error("pipe2");
  UniqueFd err_r(fds[0]), err_w(fds[1]);

  // Everything that allocates happens before fork.
  std::vector<char*> argv;
  argv.reserve(spec.argv.size() + 1);
  for (const auto& arg : spec.argv) argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);

  cpu_set_t mask;
  CPU_ZERO(&mask);
  for (int c : spec.cpus) {
    if (c >= 0 && c < CPU_SETSIZE) CPU_SET(c, &mask);
  }

  const pid_t parent = getpid();
  // Where the kernel can do it (clone3 with CLONE_INTO_CGROUP, Linux 5.7), the process is
  // born in its control group. Moving it there afterwards works everywhere but makes the
  // kernel wait until every CPU has passed a quiet point: measured, it added about 20 ms
  // each time a sweep started jobs.
  pid_t pid = -1;
  bool born_in_cgroup = false;
#ifdef SYS_clone3
  if (!spec.cgroup_dir.empty()) {
    const UniqueFd group(open(spec.cgroup_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (group.valid()) {
      struct {
        uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size,
            cgroup;
      } args{};
      args.flags = 0x200000000ULL;  // CLONE_INTO_CGROUP
      args.exit_signal = SIGCHLD;
      args.cgroup = static_cast<uint64_t>(group.get());
      pid = static_cast<pid_t>(syscall(SYS_clone3, &args, sizeof(args)));
      born_in_cgroup = pid >= 0;
    }
  }
#endif
  if (pid < 0) pid = fork();
  if (pid < 0) throw errno_error("fork");

  if (pid == 0) {
    sync_w.reset();
    err_r.reset();
    if (spec.new_process_group) setpgid(0, 0);
    // Do not outlive corepilot if it is killed.
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != parent) _exit(127);

    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);
    for (int sig : {SIGINT, SIGTERM, SIGQUIT, SIGPIPE}) signal(sig, SIG_DFL);

    if (!spec.cpus.empty() && sched_setaffinity(0, sizeof(mask), &mask) != 0) {
      child_fail(err_w.get(), kAffinity);
    }
    if (!spec.cwd.empty() && chdir(spec.cwd.c_str()) != 0) child_fail(err_w.get(), kChdir);
    if (spec.null_stdin) {
      const int fd = open("/dev/null", O_RDONLY);
      if (fd >= 0) {
        dup2(fd, STDIN_FILENO);
        close(fd);
      }
    }
    if (!spec.output_path.empty()) {
      const int fd = open(spec.output_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (fd < 0) child_fail(err_w.get(), kOutput);
      dup2(fd, STDOUT_FILENO);
      dup2(fd, STDERR_FILENO);
      close(fd);
    }
    for (const auto& [key, value] : spec.env) setenv(key.c_str(), value.c_str(), 1);

    char go = 0;
    while (::read(sync_r.get(), &go, 1) < 0 && errno == EINTR) {
    }
    execvp(argv[0], argv.data());
    child_fail(err_w.get(), kExec);
  }

  sync_r.reset();
  err_w.reset();
  if (spec.new_process_group) setpgid(pid, pid);  // also set here to close the race

  Child child;
  child.pid = pid;
  child.own_group = spec.new_process_group;
  child.pidfd.reset(static_cast<int>(syscall(SYS_pidfd_open, pid, 0)));
  // Into its control group while it is still waiting for the go-ahead, so that whatever
  // it starts is born there.
  if (!spec.cgroup_dir.empty()) child.in_cgroup = born_in_cgroup || SweepCgroup::attach(spec.cgroup_dir, pid);
  if (spec.attach_perf) child.perf = PerfCounters::attach(pid);

  child.start_s = monotonic_seconds();
  const char go = 'x';
  while (::write(sync_w.get(), &go, 1) < 0 && errno == EINTR) {
  }
  sync_w.reset();

  int msg[2] = {0, 0};
  ssize_t n;
  do {
    n = ::read(err_r.get(), msg, sizeof(msg));
  } while (n < 0 && errno == EINTR);
  if (n == static_cast<ssize_t>(sizeof(msg))) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    throw Error(std::format("cannot start '{}': {} failed: {}", spec.argv[0], stage_name(msg[1]),
                            std::strerror(msg[0])));
  }
  return child;
}

ExitStatus reap(Child& child) {
  int status = 0;
  rusage ru{};
  while (wait4(child.pid, &status, 0, &ru) < 0) {
    if (errno != EINTR) throw errno_error("wait4");
  }

  ExitStatus st;
  st.elapsed_s = monotonic_seconds() - child.start_s;
  if (WIFSIGNALED(status)) {
    st.term_signal = WTERMSIG(status);
  } else {
    st.exit_code = WEXITSTATUS(status);
  }
  st.user_s = seconds(ru.ru_utime);
  st.sys_s = seconds(ru.ru_stime);
  st.max_rss_kb = ru.ru_maxrss;  // kilobytes on Linux
  st.voluntary_cs = ru.ru_nvcsw;
  st.involuntary_cs = ru.ru_nivcsw;
  st.minor_faults = ru.ru_minflt;
  st.major_faults = ru.ru_majflt;
  st.perf = child.perf.read();
  child.pid = -1;
  return st;
}

void signal_child(const Child& child, int sig) {
  if (child.pid <= 0) return;
  kill(child.own_group ? -child.pid : child.pid, sig);
}

}  // namespace corepilot
