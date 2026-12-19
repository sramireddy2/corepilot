// The first process of the emulated test machine (see scripts/vm_test.sh): mounts what a
// Linux system has, runs the test script, and powers the machine off.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
  mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
  int fd = open("/dev/console", O_RDWR);
  if (fd >= 0) {
    dup2(fd, 0);
    dup2(fd, 1);
    dup2(fd, 2);
    if (fd > 2) close(fd);
  }
  mount("proc", "/proc", "proc", 0, NULL);
  mount("sysfs", "/sys", "sysfs", 0, NULL);
  mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
  mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL);
  setenv("PATH", "/bin", 1);
  setenv("HOME", "/tmp", 1);
  setenv("COREPILOT_HOME", "/tmp/corepilot-home", 1);

  pid_t pid = fork();
  if (pid == 0) {
    execl("/bin/bash", "bash", "/guest.sh", (char*)NULL);
    perror("cannot run /guest.sh");
    _exit(127);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  printf("=== guest script exited %d\n", WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
  fflush(stdout);
  sync();
  reboot(RB_POWER_OFF);
  for (;;) pause();
}
