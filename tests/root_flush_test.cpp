// root records are written a transaction at a time, not a root at a time:
// outside a batch every transaction costs a synchronous index flush
#include "test_tmp.hpp"

#include "tree.hpp"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#ifdef __linux__
#include <dlfcn.h>
#include <lmdb.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

// interposes liblmdb's msync to count synchronous index flushes
static unsigned msyncs = 0;
extern "C" __attribute__((visibility("default"))) int
msync(void *addr, size_t len, int flags) {
  if ((flags & MS_SYNC) != 0)
    msyncs++;
  return static_cast<int>(syscall(SYS_msync, addr, len, flags));
}

// and its mdb_txn_begin, to count the write transactions begun: each
// waits for LMDB's writer, which another process's ingest may hold
static unsigned write_txns = 0;
extern "C" __attribute__((visibility("default"))) int
mdb_txn_begin(MDB_env *env, MDB_txn *parent, unsigned int flags,
              MDB_txn **txn) {
  static const auto real = reinterpret_cast<decltype(&mdb_txn_begin)>(
      dlsym(RTLD_NEXT, "mdb_txn_begin"));
  if ((flags & MDB_RDONLY) == 0)
    write_txns++;
  return real(env, parent, flags, txn);
}

namespace {

// two hours old, in the store's stamp format
std::string old_stamp() {
  auto t = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          (std::chrono::system_clock::now() - std::chrono::hours(2))
              .time_since_epoch())
          .count());
  std::string stamp(8, '\0');
  for (int i = 7; i >= 0; i--, t >>= 8)
    stamp[i] = static_cast<char>(t & 0xff);
  return stamp;
}

} // namespace
#endif

int main([[maybe_unused]] int argc, [[maybe_unused]] char **argv) {
#ifdef __linux__
  std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-root-flush-test");
  constexpr unsigned kRoots = 40;
  constexpr auto kNoDelay = std::chrono::nanoseconds(0);
  // a TTL of an hour; every GC pass and every touch is due
  TreeStore store(PackCas::open(dir), std::chrono::hours(1), kNoDelay,
                  kNoDelay);
  unsigned txns = write_txns;
  std::vector<std::string> blobs;
  for (unsigned i = 0; i < kRoots; i++) {
    blobs.push_back(store.putBlob("blob " + std::to_string(i)));
    store.registerRoot(blobs.back(), false);
  }
  // inside a batch a root record joins the batch's transaction
  assert(write_txns == txns + 1);
  store.sync();

  // with nothing to write, a flush begins no write transaction, and a
  // pass that expires nothing only the one of its lastgc stamp
  txns = write_txns;
  store.sync();
  assert(write_txns == txns);
  store.maybeGc();
  assert(write_txns == txns + 1);

  // the touch flush is one transaction
  for (const auto &blob : blobs)
    store.touchRoot(blob, false);
  unsigned before = msyncs;
  txns = write_txns;
  store.sync();
  assert(msyncs == before + 1);
  assert(write_txns == txns + 1);

  // a pass that expires many roots flushes as often as one that expires
  // a single root
  store.cas().meta_put("B" + blobs[0], old_stamp());
  before = msyncs;
  store.maybeGc();
  const unsigned expiry = msyncs - before;
  assert(!store.cas().has(blobs[0]));
  for (unsigned i = 1; i < kRoots; i++)
    store.cas().meta_put("B" + blobs[i], old_stamp());
  before = msyncs;
  store.maybeGc();
  assert(msyncs - before == expiry);
  assert(!store.cas().has(blobs[1]));

  // and so does a pass that removes broken roots: tree roots whose trees
  // are missing, beside one expired root that makes the pass sweep
  std::vector<std::string> missing;
  unsigned removal = 0;
  for (const unsigned count : {1U, kRoots}) {
    const std::string last = store.putBlob("blob for " + std::to_string(count));
    store.registerRoot(last, false);
    missing.clear();
    for (unsigned i = 0; i < count; i++) {
      missing.push_back(
          blake3_hash("no tree " + std::to_string(count + i)));
      store.registerRoot(missing.back());
    }
    store.sync();
    store.cas().meta_put("B" + last, old_stamp());
    before = msyncs;
    store.maybeGc();
    if (count == 1)
      removal = msyncs - before;
    assert(msyncs - before == removal);
    std::string stamp;
    assert(!store.cas().meta_get("R" + missing[0], stamp));
  }
  printf("root flushes ok\n");
#endif
  return 0;
}
