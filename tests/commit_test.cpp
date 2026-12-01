// TreeStore::commit(): the batch is committed and the writer lock released
// as by sync(), but the index is flushed once: its meta page is left to a
// later flush
#include "test_tmp.hpp"

#include "tree.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <string>

#ifdef __linux__
#include <sys/mman.h>
#include <sys/syscall.h>

// interposed: the pack's syncs, liblmdb's synchronous index flushes, and
// how many pack syncs had been made when the index was last flushed
static unsigned pack_syncs = 0;
static unsigned index_flushes = 0;
static unsigned pack_syncs_at_flush = 0;
extern "C" __attribute__((visibility("default"))) int fdatasync(int fd) {
  pack_syncs++;
  return static_cast<int>(syscall(SYS_fdatasync, fd));
}
extern "C" __attribute__((visibility("default"))) int
msync(void *addr, size_t len, int flags) {
  if ((flags & MS_SYNC) != 0) {
    index_flushes++;
    pack_syncs_at_flush = pack_syncs;
  }
  return static_cast<int>(syscall(SYS_msync, addr, len, flags));
}
#endif

int main(int argc, char **argv) {
  std::string dir = argc > 1 ? argv[1] : make_test_dir("packcas-commit-test");
  TreeStore store(PackCas::open(dir), TreeStore::kDefaultTtl,
                  TreeStore::kDefaultGcInterval, TreeStore::Duration(0));
  const std::string root = store.putTree({});
  // a root stamped at the epoch: a touch shows whatever the clock reads
  store.cas().meta_put("R" + root, std::string(8, '\0'));
  store.sync();
  store.touchRoot(root); // pending until the next commit
  (void)store.putBlob("opens a batch");
#ifdef __linux__
  const unsigned pack = pack_syncs;
  const unsigned index = index_flushes;
#endif
  store.commit();
  store.commit(); // no batch is open: nothing to do
#ifdef __linux__
  // the pack is synced before the index flush that names its bytes, and
  // the index is flushed once: the touch joined the batch, none is forced
  assert(pack_syncs == pack + 1);
  assert(pack_syncs_at_flush == pack + 1);
  assert(index_flushes == index + 1);
#endif
  assert(store.roots_info().at(0).last_access != 0);
  const int lock = open((dir + "/lock").c_str(), O_RDWR);
  assert(lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) == 0); // released
  close(lock);
  printf("commit test ok\n");
  return 0;
}
