// A handle marks its cache with the file <cache>/poison, and the next
// open of that directory resets the cache. The mark goes into the directory
// the handle opened, never into a new cache at the same path, and the file
// and its name are flushed before poison() returns. A call of the mark that
// fails is returned to the caller.
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#ifdef __linux__
#include <sys/syscall.h>

// the inode of every file and directory that is flushed, in order; the nth
// fsync from now fails
static std::vector<ino_t> flushed;
static int fail_flush = 0;
extern "C" __attribute__((visibility("default"))) int fsync(int fd) {
  struct stat info {};
  if (fstat(fd, &info) == 0) {
    flushed.push_back(info.st_ino);
  }
  if (fail_flush > 0 && --fail_flush == 0) {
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

void check(bool ok, const char *what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what);
    std::abort();
  }
}

// whether a fresh process, which opens the cache and stores `add` there
// unless it is empty, finds `data` in it
auto fresh_reads(const std::string &dir, const std::string &data,
                 const std::string &add) -> bool {
  const pid_t pid = fork();
  check(pid >= 0, "fork");
  if (pid == 0) {
    alarm(60);
    auto cas = PackCas::open(dir);
    if (!add.empty()) {
      (void)cas->put(add);
      cas->sync();
    }
    _exit(cas->has(blake3_hash(data)) ? 0 : 1);
  }
  int status = 0;
  return waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
         WEXITSTATUS(status) == 0;
}

void open_resets(const std::string &dir) {
  {
    auto cas = PackCas::open(dir);
    (void)cas->put("kept until the mark");
    cas->sync();
    check(cas->poison("test") == 0,
          "poison() reported a failure for a mark it made");
    check(std::filesystem::exists(dir + "/poison"), "poison() left no mark");
  }
  auto cas = PackCas::open(dir);
  check(!cas->has(blake3_hash("kept until the mark")),
        "an open of a marked cache kept what the cache held");
  check(!std::filesystem::exists(dir + "/poison"),
        "the mark outlived the reset");
  (void)cas->put("after the reset");
  cas->sync();
}

// another process resets the marked cache and stores a blob in the new one;
// the handle of the removed cache then marks again
void stale_mark(const std::string &dir) {
  auto stale = PackCas::open(dir);
  (void)stale->poison("test");
  check(fresh_reads(dir, "fresh", "fresh"), "no blob in the new cache");
  (void)stale->poison("test");
  check(!std::filesystem::exists(dir + "/poison"),
        "a handle of the removed cache marked the new cache");
  check(fresh_reads(dir, "fresh", ""),
        "the new cache was reset for a removed cache's mark");
}

#ifdef __linux__
void mark_flushed(const std::string &dir) {
  auto cas = PackCas::open(dir);
  flushed.clear();
  (void)cas->poison("test");
  struct stat mark {};
  struct stat cache {};
  check(stat((dir + "/poison").c_str(), &mark) == 0 &&
            stat(dir.c_str(), &cache) == 0,
        "no mark to look at");
  check(!flushed.empty() && flushed.front() == mark.st_ino,
        "the mark's file was not flushed first");
  check(flushed.size() == 2 && flushed.back() == cache.st_ino,
        "the mark's directory was not flushed after its file");
}

// each of the mark's three calls fails in turn
void mark_fails(const std::string &dir) {
  auto cas = PackCas::open(dir);
  fail_mark = EACCES;
  check(cas->poison("test") == EACCES && fail_mark == 0,
        "a failed creation of the mark was not returned");
  fail_flush = 1;
  check(cas->poison("test") == EIO,
        "a failed flush of the mark's file was not returned");
  check(std::filesystem::exists(dir + "/poison"),
        "no mark is there after a failed flush of the mark's file");
  fail_flush = 2;
  check(cas->poison("test") == EIO,
        "a failed flush of the mark's directory was not returned");
}
#endif

} // namespace

int main(int argc, char **argv) {
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-poison-test");
  alarm(60);
  open_resets(dir + "/open");
  stale_mark(dir + "/stale");
#ifdef __linux__
  mark_flushed(dir + "/flushed");
  mark_fails(dir + "/fails");
#endif
  printf("poison ok\n");
  return 0;
}
