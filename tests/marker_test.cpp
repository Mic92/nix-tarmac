// On a system with a boot identity commit() waits for no disk, after a
// marker that names the boot, in every cache, one a fetch stored in too;
// an open that finds the marker of another boot empties the cache. Without
// a boot identity commit() is sync().
#include "test_tmp.hpp"

#include "pack_cas.hpp"
#include "tree.hpp"

#include <archive.h>
#include <archive_entry.h>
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
#include <csignal>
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
// s fdatasync, m msync with MS_SYNC, u unlinkat
bool logging = false;
std::string calls;

auto has_boot() -> bool { return !hide_boot && access(kBootId, R_OK) == 0; }

auto line_of(const std::string &path) -> std::string {
  std::ifstream in(path);
  std::string line;
  std::getline(in, line);
  return line;
}

// a tarball of one file, stored as the fetcher stores one: its batch ends
// in sync(); returns the tree's id
auto fetch(const std::string &dir) -> std::string {
  std::string tar(1 << 16, '\0');
  size_t used = 0;
  archive *out = archive_write_new();
  archive_write_set_format_pax_restricted(out);
  archive_write_open_memory(out, tar.data(), tar.size(), &used);
  const std::string data = "fetched";
  archive_entry *entry = archive_entry_new();
  archive_entry_set_pathname(entry, "root/file");
  archive_entry_set_filetype(entry, AE_IFREG);
  archive_entry_set_perm(entry, 0644);
  archive_entry_set_size(entry, static_cast<int64_t>(data.size()));
  assert(archive_write_header(out, entry) == ARCHIVE_OK);
  assert(archive_write_data(out, data.data(), data.size()) ==
         static_cast<ssize_t>(data.size()));
  archive_entry_free(entry);
  assert(archive_write_close(out) == ARCHIVE_OK);
  archive_write_free(out);
  archive *in = archive_read_new();
  archive_read_support_format_all(in);
  assert(archive_read_open_memory(in, tar.data(), used) == ARCHIVE_OK);
  TreeStore store(PackCas::open(dir));
  return ingest_archive(store, in).root;
}

// a process that commits each item without a sync and is killed before it
// closes the cache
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
    raise(SIGKILL);
  }
  int st = 0;
  assert(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) &&
         WTERMSIG(st) == SIGKILL);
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
  assert(!std::filesystem::exists(marker));
}

// The marker's file is synced, renamed in and its directory synced before
// the commit, which flushes neither pack nor index; then a commit outside
// a batch flushes the index again. sync() flushes pack, then index, then
// removes the marker.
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
  (void)cas->put("third");
  calls.clear();
  logging = true;
  cas->sync();
  logging = false;
  const size_t unmark = calls.find('u');
  assert(calls.starts_with("sm") && unmark != std::string::npos &&
         calls.find_first_not_of('m', 1) == unmark && calls.substr(unmark) == "ud");
}

// in a cache a fetch stored in, commit() too puts the marker first and
// flushes neither pack nor index; after another handle's sync() removed
// the marker, the next commit() writes it again
void after_fetch(const std::string &dir) {
  (void)fetch(dir);
  auto cas = PackCas::open(dir);
  (void)cas->put("evaluated");
  calls.clear();
  logging = true;
  cas->commit();
  logging = false;
  assert(calls == "frd");
  {
    auto other = PackCas::open(dir);
    (void)other->put("synced elsewhere");
    other->sync();
  }
  assert(!std::filesystem::exists(dir + "/unsynced"));
  (void)cas->put("again");
  cas->commit();
  assert(line_of(dir + "/unsynced") == line_of(kBootId));
}

// the marker of another boot: the open empties the cache, the fetched
// tree with it
void other_boot(const std::string &dir) {
  const std::string tree = fetch(dir);
  commit_unclosed(dir, {"lost"});
  std::ofstream(dir + "/unsynced") << "another boot";
  assert(!PackCas::open(dir)->has(tree));
  assert(!PackCas::open(dir)->has(blake3_hash("lost")));
}

// An opener without a boot identity that finds a marker throws, and
// neither reads nor removes the cache; its own commits are synced, the
// pack before the index.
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
    calls.clear();
    logging = true;
    cas->commit();
    logging = false;
    assert(calls.starts_with("sm") &&
           !std::filesystem::exists(fresh + "/unsynced"));
  }
  hide_boot = false;
}

// The marker is removed, after a flush of pack and index, by a writer's
// close, by the close of a store that only read after a killed writer, or by
// its sync(); what the killed writer committed reads back, a batch left open
// at the close does not. A marker of another boot is left to open().
void killed_writer(const std::string &dir) {
  const std::string marker = dir + "/unsynced";
  {
    auto cas = PackCas::open(dir);
    (void)cas->put("e");
    cas->commit();
    assert(line_of(marker) == line_of(kBootId));
    calls.clear();
    logging = true;
  }
  logging = false;
  assert(!std::filesystem::exists(marker));
  assert(calls.starts_with("sm") && calls.ends_with("ud"));
  commit_unclosed(dir, {"f", "g"});
  assert(line_of(marker) == line_of(kBootId));
  {
    const TreeStore store(PackCas::open(dir));
    calls.clear();
    logging = true;
  }
  logging = false;
  assert(!std::filesystem::exists(marker));
  assert(calls.starts_with("sm") && calls.ends_with("ud"));
  {
    auto cas = PackCas::open(dir);
    std::string out;
    assert(cas->get(blake3_hash("f"), out) && out == "f");
    assert(cas->get(blake3_hash("g"), out) && out == "g");
  }
  commit_unclosed(dir, {"h"});
  {
    TreeStore store(PackCas::open(dir));
    (void)store.putBlob("dropped");
  }
  assert(!std::filesystem::exists(marker));
  assert(!PackCas::open(dir)->has(blake3_hash("dropped")));
  commit_unclosed(dir, {"i"});
  {
    auto cas = PackCas::open(dir);
    cas->sync();
    assert(!std::filesystem::exists(marker));
  }
  {
    const TreeStore store(PackCas::open(dir));
    std::ofstream(marker) << "another boot";
  }
  assert(line_of(marker) == "another boot");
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

extern "C" __attribute__((visibility("default"))) int
unlinkat(int dir, const char *path, int flags) noexcept {
  if (logging) {
    calls += 'u';
  }
  return static_cast<int>(syscall(SYS_unlinkat, dir, path, flags));
}
#endif

int main(int argc, char **argv) {
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-marker-test");
  alarm(kBound);
#ifdef __linux__
  // procfs names the boot, as in the build sandbox
  assert(has_boot());
  marked(dir + "/marked");
  order(dir + "/order");
  after_fetch(dir + "/after-fetch");
  other_boot(dir + "/other");
  unknown_boot(dir + "/unknown-boot");
  killed_writer(dir + "/killed-writer");
#endif
  printf("marker ok\n");
  return 0;
}
