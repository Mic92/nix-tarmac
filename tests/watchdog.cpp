// watchdog SECONDS TEST [ARGS...]: run TEST and fail it once it has had
// SECONDS of running time. nixpkgs' meson check phase turns meson's own
// test timeouts off, so in a Nix build only a limit on the build itself
// ends a test that hangs. The budget is counted in ticks, not on a clock:
// no tick passes while the machine is suspended or the build is stopped
// or frozen, so that time is not charged to the test.
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <sys/wait.h>
#include <unistd.h>

int main(int, char **argv) {
  const long budget = atol(argv[1]) * 10; // in ticks of 100 ms
  const pid_t pid = fork();
  if (pid < 0) {
    return 99;
  }
  if (pid == 0) {
    execv(argv[2], argv + 2);
    _exit(127);
  }
  const timespec tick{.tv_sec = 0, .tv_nsec = 100'000'000};
  for (long ticks = 0; ticks < budget; ++ticks) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) {
      return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    nanosleep(&tick, nullptr);
  }
  fprintf(stderr, "watchdog: %s has not returned after %s s of running time\n",
          argv[2], argv[1]);
  // meson gives each test a process group led by this process: kill all
  // of it, so that no child of the test keeps meson's pipes open. Under
  // meson --interactive the group is meson's own; there only the test
  // is killed, and is gone when this returns.
  if (getpgrp() == getpid()) {
    kill(0, SIGKILL);
  }
  kill(pid, SIGKILL);
  waitpid(pid, nullptr, 0);
  return 1;
}
