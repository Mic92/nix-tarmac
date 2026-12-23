// A reset says why, once: one line on stderr and the same in the system
// log, naming the cache and the reason the last poison() was given, at
// most 4096 bytes of it. A poison() that fails says so in the system log.
// The system log is checked on Linux only, where its calls are interposed
// under glibc's names for them.
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <string>

// every message given to syslog(3), a line each
static std::string logged;

#ifdef __linux__
#include <sys/syscall.h>
#include <sys/wait.h>

#include <string_view>

static void log_message(const char *format, va_list args) {
  char *message = nullptr;
  if (vasprintf(&message, format, args) >= 0) {
    logged += std::string(message) + "\n";
    free(message);
  }
}
extern "C" __attribute__((visibility("default"))) void
syslog(int /*priority*/, const char *format, ...) {
  va_list args;
  va_start(args, format);
  log_message(format, args);
  va_end(args);
}
// glibc's fortified syslog() calls this under GCC
extern "C" __attribute__((visibility("default"))) void
__syslog_chk(int /*priority*/, int /*flag*/, const char *format, ...) {
  va_list args;
  va_start(args, format);
  log_message(format, args);
  va_end(args);
}
// and this under Clang (<bits/syslog.h>)
extern "C" __attribute__((visibility("default"))) void
__vsyslog_chk(int /*priority*/, int /*flag*/, const char *format,
              va_list args) {
  log_message(format, args);
}

// the next fsync fails with EIO
static bool fail_flush = false;
extern "C" __attribute__((visibility("default"))) int fsync(int fd) {
  if (fail_flush) {
    fail_flush = false;
    errno = EIO;
    return -1;
  }
  return static_cast<int>(syscall(SYS_fsync, fd));
}

// interposes PackCas's openat() under libc's two names for it: the next
// one of the name `poison` fails with fail_mark
static int fail_mark = 0;
static int opened_at(int dir, const char *name, int flags, va_list args) {
  const mode_t mode = (flags & O_CREAT) != 0 ? va_arg(args, mode_t) : 0;
  if (fail_mark != 0 && std::string_view(name) == "poison") {
    errno = fail_mark;
    fail_mark = 0;
    return -1;
  }
  return static_cast<int>(syscall(SYS_openat, dir, name, flags, mode));
}
extern "C" int openat_plain(int, const char *, int, ...) __asm__("openat");
extern "C" int openat_plain(int dir, const char *name, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const int res = opened_at(dir, name, flags, args);
  va_end(args);
  return res;
}
extern "C" int openat_large(int, const char *, int, ...) __asm__("openat64");
extern "C" int openat_large(int dir, const char *name, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const int res = opened_at(dir, name, flags, args);
  va_end(args);
  return res;
}
#endif

namespace {

void check(bool ok, const std::string &what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what.c_str());
    std::abort();
  }
}

// what an open of `cache` writes to stderr, captured in the file `out`
auto open_says(const std::string &cache, const std::string &out)
    -> std::string {
  fflush(stderr);
  const int saved = dup(STDERR_FILENO);
  const int fd = open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  check(saved >= 0 && fd >= 0, "capture stderr");
  dup2(fd, STDERR_FILENO);
  close(fd);
  (void)PackCas::open(cache);
  fflush(stderr);
  dup2(saved, STDERR_FILENO);
  close(saved);
  std::stringstream text;
  text << std::ifstream(out).rdbuf();
  return text.str();
}

// the cache is poisoned with each of `whys` in turn
void says_why(const std::string &dir, std::initializer_list<std::string> whys,
              const std::string &reason) {
  const std::string cache = dir + "/cache";
  logged.clear();
  {
    auto cas = PackCas::open(cache);
    (void)cas->put("lost to the reset");
    cas->sync();
    for (const auto &why : whys) {
      check(cas->poison(why) == 0, "no mark");
    }
  }
  const std::string line =
      "nix-tarmac: resetting the cache " + cache + ": " + reason + "\n";
  const std::string said = open_says(cache, dir + "/stderr");
  check(said == line, "stderr said: " + said);
#ifdef __linux__
  check(logged == line, "the system log got: " + logged);
#endif
  check(!PackCas::open(cache)->has(blake3_hash("lost to the reset")),
        "the marked cache was not reset");
  logged.clear();
  check(open_says(cache, dir + "/stderr").empty() && logged.empty(),
        "an open after the reset said something");
}

} // namespace

int main(int argc, char **argv) {
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-reset-reason-test");
  alarm(60);
  const std::string marked = "the cache is marked for a reset";
  says_why(dir, {"pack truncated"}, marked + ": pack truncated");
  says_why(dir, {"a longer first reason", "second"}, marked + ": second");
  says_why(dir, {std::string(5000, 'x')},
           marked + ": " + std::string(4096, 'x'));
  says_why(dir, {""}, marked);
#ifdef __linux__
  {
    auto cas = PackCas::open(dir + "/unflushed");
    logged.clear();
    fail_flush = true;
    check(cas->poison("why") == EIO && !fail_flush, "no failed flush");
    check(logged == "nix-tarmac: poisoning the cache " + dir +
                        "/unflushed failed: Input/output error\n",
          "the system log got: " + logged);
    logged.clear();
    fail_mark = EACCES;
    check(cas->poison("why") == EACCES && fail_mark == 0, "no failed mark");
    check(logged == "nix-tarmac: poisoning the cache " + dir +
                        "/unflushed failed: Permission denied\n",
          "the system log got: " + logged);
  }
  {
    // another process resets the cache; its old handle's mark finds no
    // directory, which is no failure to log
    const std::string cache = dir + "/stale";
    auto stale = PackCas::open(cache);
    check(stale->poison("first") == 0, "no mark");
    const pid_t pid = fork();
    check(pid >= 0, "fork");
    if (pid == 0) {
      (void)PackCas::open(cache);
      _exit(0);
    }
    int status = 0;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
              WEXITSTATUS(status) == 0,
          "the reset in another process failed");
    logged.clear();
    check(stale->poison("again") == ENOENT, "the removed cache was marked");
    check(logged.empty(), "the system log got: " + logged);
  }
#endif
  printf("reset reason ok\n");
  return 0;
}
