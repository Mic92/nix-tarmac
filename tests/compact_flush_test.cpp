// compact()'s index flush fails after its commit named the new pack: the
// pack must stay. Removed, the next batch recreates it empty under that
// index, and a compacted blob reads back as the bytes written there next
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <cassert>
#include <cstdio>
#include <stdexcept>
#include <string>

#ifdef __linux__
#include <sys/mman.h>
#include <sys/syscall.h>

#include <cerrno>

// interposes liblmdb's msync to fail the synchronous index flush numbered
// fail_msync as a disk error would
static unsigned msyncs = 0;
static unsigned fail_msync = 0;
extern "C" __attribute__((visibility("default"))) int
msync(void *addr, size_t len, int flags) {
  if ((flags & MS_SYNC) != 0 && ++msyncs == fail_msync) {
    errno = EIO;
    return -1;
  }
  return static_cast<int>(syscall(SYS_msync, addr, len, flags));
}
#endif

int main([[maybe_unused]] int argc, [[maybe_unused]] char **argv) {
#ifdef __linux__
  std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-compact-flush-test");
  auto cas = PackCas::open(dir);
  const std::string first = "first blob", other = "other blob";
  const std::string hash = cas->put(first);
  cas->sync();
  fail_msync = msyncs + 2; // the commit flushes once, then compact() does
  bool flush_failed = false;
  try {
    cas->compact([](std::string_view) { return true; });
  } catch (const std::runtime_error &err) {
    flush_failed = std::string(err.what()).starts_with("env_sync");
  }
  assert(flush_failed);
  std::string out;
  assert(cas->get(hash, out) && out == first);
  // the flush failed: the handle takes no write, the next open resets
  bool refused = false;
  try {
    (void) cas->put(other);
  } catch (const std::runtime_error &) {
    refused = true;
  }
  assert(refused);
  cas.reset();
  assert(!PackCas::open(dir)->has(hash));
  printf("compaction flush failure ok\n");
#endif
  return 0;
}
