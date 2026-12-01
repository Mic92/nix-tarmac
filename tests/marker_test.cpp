// A cache created on a system with a boot identity is of a kind of its own
// until a batch ended by sync() makes it an ordinary one, in that commit;
// an ordinary cache stays one. Without a boot identity a cache is created
// ordinary. In a cache of that kind commit() waits for no disk, after a
// marker that names the boot; an open that finds the marker of another
// boot empties the cache.
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#endif

#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>

namespace {

// seconds after which a process of this test is ended by SIGALRM
constexpr unsigned kBound = 60;
const char *const kBootId = "/proc/sys/kernel/random/boot_id";
// open() of kBootId fails, as on a system without procfs
bool hide_boot = false;
// while logging: f fsync of a file, d of a directory, r renameat,
// s fdatasync, m msync with MS_SYNC
bool logging = false;
std::string calls;

auto has_boot() -> bool { return !hide_boot && access(kBootId, R_OK) == 0; }

auto line_of(const std::string &path) -> std::string {
  std::ifstream in(path);
  std::string line;
  std::getline(in, line);
  return line;
}

auto format(PackCas &cas) -> std::string {
  std::string out;
  assert(cas.meta_get("format", out));
  return out;
}

void kind(const std::string &dir) {
  {
    auto cas = PackCas::open(dir);
    assert(format(*cas) == (has_boot() ? "2-eval-only" : "2"));
    (void)cas->put("fetched");
    cas->sync();
    assert(format(*cas) == "2");
  }
  assert(format(*PackCas::open(dir)) == "2");
}

// a process that commits each item without a sync and ends without
// closing the cache, as a killed one would
void commit_unclosed(const std::string &dir,
                     std::initializer_list<const char *> items) {
  const pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    alarm(kBound);
    auto cas = PackCas::open(dir);
    for (const char *item : items) {
      (void)cas->put(item);
      cas->commit();
    }
    _exit(0);
  }
  int st = 0;
  assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
         WEXITSTATUS(st) == 0);
}

// The marker names this boot and is there before the first commit without
// a sync: the commits are read back. The next sync() removes it, and so
// does the close of a handle that committed without a sync.
void marked(const std::string &dir) {
  const std::string marker = dir + "/unsynced";
  commit_unclosed(dir, {"a", "b"});
  assert(line_of(marker) == line_of(kBootId));
  {
    auto cas = PackCas::open(dir);
    std::string out;
    assert(cas->get(blake3_hash("a"), out) && out == "a");
    assert(cas->get(blake3_hash("b"), out) && out == "b");
    (void)cas->put("c");
    cas->commit();
  }
  assert(!std::filesystem::exists(marker));
  commit_unclosed(dir, {"d"});
  auto cas = PackCas::open(dir);
  (void)cas->put("e");
  cas->sync();
  assert(!std::filesystem::exists(marker) && format(*cas) == "2");
}

// The marker's file is synced, renamed in and its directory synced before
// the commit, which flushes neither pack nor index; then a commit outside
// a batch flushes the index again.
void order(const std::string &dir) {
  auto cas = PackCas::open(dir);
  (void)cas->put("first");
  calls.clear();
  logging = true;
  cas->commit();
  logging = false;
  assert(calls == "frd");
  (void)cas->put("second");
  calls.clear();
  logging = true;
  cas->commit();
  cas->meta_put("lone", "commit");
  logging = false;
  assert(!calls.empty() && calls.find_first_not_of('m') == std::string::npos);
}

// a commit() after sync() made the cache ordinary flushes pack and index
void ordinary(const std::string &dir) {
  auto cas = PackCas::open(dir);
  (void)cas->put("fetched");
  cas->sync();
  (void)cas->put("evaluated");
  calls.clear();
  logging = true;
  cas->commit();
  logging = false;
  assert(calls.starts_with("sm") && !std::filesystem::exists(dir + "/unsynced"));
}

// the marker of another boot: the open empties the cache
void other_boot(const std::string &dir) {
  commit_unclosed(dir, {"lost"});
  std::ofstream(dir + "/unsynced") << "another boot";
  assert(!PackCas::open(dir)->has(blake3_hash("lost")));
  assert(!PackCas::open(dir)->has(blake3_hash("lost")));
}

// An opener without a boot identity that finds a marker throws, and
// neither reads nor removes the cache; its own commits are synced.
void unknown_boot(const std::string &dir) {
  commit_unclosed(dir, {"kept"});
  hide_boot = true;
  bool threw = false;
  try {
    (void)PackCas::open(dir);
  } catch (const std::exception &) {
    threw = true;
  }
  hide_boot = false;
  assert(threw && std::filesystem::exists(dir + "/unsynced"));
  assert(PackCas::open(dir)->has(blake3_hash("kept")));
  const std::string fresh = dir + "/fresh";
  (void)PackCas::open(fresh);
  hide_boot = true;
  {
    auto cas = PackCas::open(fresh);
    (void)cas->put("synced");
    cas->commit();
    assert(!std::filesystem::exists(fresh + "/unsynced"));
    assert(format(*cas) == "2");
  }
  hide_boot = false;
}

} // namespace

#ifdef __linux__
// interposes PackCas's open(), under the name the headers give it here
extern "C" int open_large(const char *, int, ...) __asm__("open64");
extern "C" int open_large(const char *path, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const mode_t mode = (flags & O_CREAT) != 0 ? va_arg(args, mode_t) : 0;
  va_end(args);
  if (hide_boot && strcmp(path, kBootId) == 0) {
    errno = ENOENT;
    return -1;
  }
  return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags, mode));
}

extern "C" __attribute__((visibility("default"))) int fsync(int fd) {
  if (logging) {
    struct stat held {};
    calls += syscall(SYS_fstat, fd, &held) == 0 && S_ISDIR(held.st_mode)
                 ? 'd'
                 : 'f';
  }
  return static_cast<int>(syscall(SYS_fsync, fd));
}

extern "C" __attribute__((visibility("default"))) int fdatasync(int fd) {
  if (logging) {
    calls += 's';
  }
  return static_cast<int>(syscall(SYS_fdatasync, fd));
}

extern "C" __attribute__((visibility("default"))) int
msync(void *addr, size_t len, int flags) {
  if (logging && (flags & MS_SYNC) != 0) {
    calls += 'm';
  }
  return static_cast<int>(syscall(SYS_msync, addr, len, flags));
}

extern "C" __attribute__((visibility("default"))) int
renameat(int from_dir, const char *from, int to_dir, const char *to) noexcept {
  if (logging) {
    calls += 'r';
  }
  return static_cast<int>(
      syscall(SYS_renameat2, from_dir, from, to_dir, to, 0));
}
#endif

int main(int argc, char **argv) {
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-marker-test");
  alarm(kBound);
  kind(dir + "/kind");
#ifdef __linux__
  hide_boot = true;
  kind(dir + "/unknown");
  hide_boot = false;
  // procfs names the boot, as in the build sandbox
  assert(has_boot());
  marked(dir + "/marked");
  order(dir + "/order");
  ordinary(dir + "/ordinary");
  other_boot(dir + "/other");
  unknown_boot(dir + "/unknown-boot");
#endif
  printf("marker ok\n");
  return 0;
}
