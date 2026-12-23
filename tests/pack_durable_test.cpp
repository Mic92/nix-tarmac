// The index names a blob by its place in a pack, and get() returns those
// bytes unchecked. A crash keeps a pack's bytes only as far as its last
// fdatasync (fdatasync(2)) and keeps no order across files, so every
// index commit must follow the fdatasync of the pack bytes it may name:
// otherwise a crash can keep entries that read back zeros
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <cassert>
#include <cstdio>
#include <string>

#ifdef __linux__
#include <dlfcn.h>
#include <lmdb.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <filesystem>
#include <map>

static std::string cache_dir; // checked while nonempty
// each pack's size at its last fdatasync, by inode
static std::map<ino_t, off_t> synced;
static std::string undurable; // the first commit that found one
static unsigned commits = 0;

extern "C" __attribute__((visibility("default"))) int fdatasync(int fd) {
  const int res = static_cast<int>(syscall(SYS_fdatasync, fd));
  struct stat st {};
  if (res == 0 && fstat(fd, &st) == 0) {
    synced[st.st_ino] = st.st_size;
  }
  return res;
}

extern "C" __attribute__((visibility("default"))) int
mdb_txn_commit(MDB_txn *txn) {
  static auto *const real = reinterpret_cast<int (*)(MDB_txn *)>(
      dlsym(RTLD_NEXT, "mdb_txn_commit"));
  if (!cache_dir.empty()) {
    commits++;
    for (const auto &entry : std::filesystem::directory_iterator(cache_dir)) {
      const std::string name = entry.path().filename();
      struct stat st {};
      if (!name.starts_with("pack.") || stat(entry.path().c_str(), &st) != 0) {
        continue;
      }
      const off_t done = synced.contains(st.st_ino) ? synced[st.st_ino] : 0;
      if (st.st_size > done && undurable.empty()) {
        undurable = name + " is " + std::to_string(st.st_size) + " bytes, " +
                    std::to_string(done) + " of them synced";
      }
    }
  }
  return real(txn);
}
#endif

int main([[maybe_unused]] int argc, [[maybe_unused]] char **argv) {
#ifdef __linux__
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-pack-durable-test");
  auto cas = PackCas::open(dir);
  cache_dir = dir;
  (void)cas->put("first blob");
  cas->sync();
  (void)cas->put("second blob");
  // commits the open batch, then the new pack's index
  cas->compact([](std::string_view) { return true; });
  cache_dir.clear();
  if (!undurable.empty()) {
    printf("index commit before the pack's fdatasync: %s\n",
           undurable.c_str());
    fflush(stdout);
  }
  assert(undurable.empty());
  assert(commits >= 3); // the checks ran
  printf("pack durable before index ok\n");
#endif
  return 0;
}
