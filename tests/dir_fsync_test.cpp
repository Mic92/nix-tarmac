// A crash is only sure to keep a new file's name once its directory was
// fsynced; the file's own fdatasync need not do that (fsync(2)). So the
// cache directory must be fsynced after a pack is created and before the
// first synchronous index flush of a commit that names it: an index that
// outlives its pack's name finds the pack recreated empty under its entries
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <cassert>
#include <cstdio>
#include <string>
#include <system_error>

#ifdef __linux__
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <cerrno>

static std::string cache_dir;
// the inode of pack.0 and pack.1 at the cache directory's last fsync
static ino_t named[2] = {};
static unsigned dir_fsyncs = 0;
static bool fail_fsync = false;
// an index flush found a nonempty pack that no directory fsync had seen
static bool unnamed = false;

static auto pack_ino(unsigned gen, off_t min_size) -> ino_t {
  struct stat st {};
  const std::string path = cache_dir + "/pack." + std::to_string(gen);
  return stat(path.c_str(), &st) == 0 && st.st_size >= min_size ? st.st_ino : 0;
}

extern "C" __attribute__((visibility("default"))) int fsync(int fd) {
  if (fail_fsync) {
    fail_fsync = false;
    errno = EIO;
    return -1;
  }
  const int res = static_cast<int>(syscall(SYS_fsync, fd));
  struct stat st {}, dir {};
  if (res == 0 && fstat(fd, &st) == 0 && stat(cache_dir.c_str(), &dir) == 0 &&
      st.st_dev == dir.st_dev && st.st_ino == dir.st_ino) {
    dir_fsyncs++;
    named[0] = pack_ino(0, 0);
    named[1] = pack_ino(1, 0);
  }
  return res;
}

// liblmdb flushes the index with a synchronous msync
extern "C" __attribute__((visibility("default"))) int
msync(void *addr, size_t len, int flags) {
  if ((flags & MS_SYNC) != 0) {
    for (unsigned gen = 0; gen < 2; gen++) {
      const ino_t ino = pack_ino(gen, 1);
      unnamed = unnamed || (ino != 0 && ino != named[gen]);
    }
  }
  return static_cast<int>(syscall(SYS_msync, addr, len, flags));
}
#endif

int main([[maybe_unused]] int argc, [[maybe_unused]] char **argv) {
#ifdef __linux__
  cache_dir = argc > 1 ? argv[1] : make_test_dir("packcas-dir-fsync-test");
  auto cas = PackCas::open(cache_dir);
  (void) cas->put("first blob");
  cas->sync(); // the first commit names pack.0, which open() created
  assert(!unnamed);
  (void) cas->put("second blob");
  cas->sync(); // a later commit pays no directory fsync
  assert(dir_fsyncs == 1);
  cas->compact([](std::string_view) { return true; }); // names pack.1
  assert(!unnamed);
  fail_fsync = true; // a directory fsync that fails must fail the caller
  bool failed = false;
  try {
    cas->compact([](std::string_view) { return true; });
  } catch (const std::system_error &) {
    failed = true;
  }
  assert(failed);
  printf("pack names synced before the index ok\n");
#endif
  return 0;
}
