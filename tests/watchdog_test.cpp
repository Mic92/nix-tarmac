// watchdog_test WATCHDOG: what tests/watchdog.cpp promises, checked on the
// binary that meson runs every test under. Nothing here is decided by how
// long a step took: a test that must outlast its budget blocks until this
// process closes a pipe or dies.
#include <cassert>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

const char *self;
const char *watchdog;
bool starve = false; // the next watchdog started may not fork

// The test the watchdog runs: `self --child OP [ARG]`.
int child(char **argv) {
  const std::string op = argv[2];
  if (op == "exit") {
    return atoi(argv[3]);
  }
  if (op == "kill") {
    raise(SIGKILL);
  }
  if (op == "fork" && fork() < 0) {
    return 1;
  }
  // "block", and "fork" with its child: until descriptor ARG reads
  // end-of-file
  char byte = 0;
  return read(atoi(argv[3]), &byte, 1) < 0;
}

// Start `watchdog BUDGET self --child ARGS...` with its stderr on `err`:
// leading a process group of its own, as meson starts a test, or, with
// `led`, in the group of a process that exits as the watchdog exited.
pid_t start(const char *budget, std::vector<std::string> args, int err,
            bool led = false) {
  const pid_t pid = fork();
  assert(pid >= 0);
  if (pid != 0) {
    return pid;
  }
  setpgid(0, 0);
  if (led) {
    const pid_t inner = fork();
    if (inner != 0) {
      int status = 0;
      waitpid(inner, &status, 0);
      _exit(WIFEXITED(status) ? WEXITSTATUS(status) : 99);
    }
  }
  dup2(err, STDERR_FILENO);
  std::vector<char *> argv{const_cast<char *>(watchdog),
                           const_cast<char *>(budget),
                           const_cast<char *>(self),
                           const_cast<char *>("--child")};
  for (auto &arg : args) {
    argv.push_back(arg.data());
  }
  argv.push_back(nullptr);
  if (starve) {
    const rlimit none{0, 0};
    setrlimit(RLIMIT_NPROC, &none);
  }
  execv(watchdog, argv.data());
  _exit(126);
}

int wait_for(pid_t pid) {
  int status = 0;
  const pid_t got = waitpid(pid, &status, 0);
  assert(got == pid);
  return status;
}

} // namespace

int main(int argc, char **argv) {
  if (argc > 2 && strcmp(argv[1], "--child") == 0) {
    return child(argv);
  }
  assert(argc == 2);
  // meson runs this test, as it runs every test, as the child of a
  // watchdog that leads the test's process group (not so, and failing
  // here, under meson test --interactive or --gdb)
  assert(getpgrp() == getppid() && "not run under the watchdog");
  self = argv[0];
  watchdog = argv[1];

  // a test that returns keeps its exit status, or 128 + its signal
  int status = wait_for(start("3400", {"exit", "3"}, STDERR_FILENO));
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 3);
  status = wait_for(start("3400", {"kill"}, STDERR_FILENO));
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGKILL);

  // a test that cannot be started
  self = "./no-such-test";
  status = wait_for(start("3400", {}, STDERR_FILENO));
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 127);
  self = argv[0];

  // a watchdog that cannot fork has not run the test and says so; root
  // is not held to the process limit that makes the fork fail
  if (geteuid() != 0) {
    starve = true;
    status = wait_for(start("3400", {"exit", "0"}, STDERR_FILENO));
    starve = false;
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 99);
  }

  // The tests below block on hold[0] until this process closes hold[1]
  // or dies; no other process has hold[1] after its exec.
  int hold[2];
  int piped = pipe(hold);
  assert(piped == 0);
  fcntl(hold[1], F_SETFD, FD_CLOEXEC);
  const std::string blocked = std::to_string(hold[0]);
  char buf[256];
  ssize_t got = 0;

  // a test past its budget: the watchdog dies with the test and the
  // test's child, as the group meson made for them, and has said why.
  // Its stderr reads end-of-file once all three are gone.
  int out[2];
  piped = pipe(out);
  assert(piped == 0);
  pid_t pid = start("1", {"fork", blocked}, out[1]);
  close(out[1]);
  status = wait_for(pid);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
  std::string said;
  while ((got = read(out[0], buf, sizeof buf)) > 0) {
    said.append(buf, static_cast<size_t>(got));
  }
  assert(said.find("running time") != std::string::npos);
  close(out[0]);

  // in a group it does not lead (meson --interactive) the watchdog kills
  // the test alone, reaps it and fails: when the group's leader has
  // exited, nothing holds the test's stderr any more, and (on Linux,
  // where an orphan can be handed to this process) no child is left
#ifdef __linux__
  piped = prctl(PR_SET_CHILD_SUBREAPER, 1);
  assert(piped == 0);
#endif
  piped = pipe(out);
  assert(piped == 0);
  pid = start("1", {"block", blocked}, out[1], true);
  close(out[1]);
  status = wait_for(pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 1);
  fcntl(out[0], F_SETFL, O_NONBLOCK);
  while ((got = read(out[0], buf, sizeof buf)) > 0) {
  }
  assert(got == 0 && "the test outlived its watchdog");
#ifdef __linux__
  got = waitpid(-1, nullptr, WNOHANG);
  assert(got == -1 && "the watchdog left its test unreaped");
#endif
}
