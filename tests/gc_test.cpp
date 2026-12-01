// TTL eviction over roots plus mark-and-sweep compaction
#include "test_tmp.hpp"

#include "tree.hpp"

#include <archive.h>
#include <archive_entry.h>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#ifdef __linux__
#include <fcntl.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <memory>

// runs once, before the next non-blocking flock: a writer's wait for the
// writer lock
static void (*before_nb_flock)() = nullptr;
extern "C" __attribute__((visibility("default"))) int flock(int fd, int op) {
  if (auto *hook = before_nb_flock; hook != nullptr && (op & LOCK_NB) != 0) {
    before_nb_flock = nullptr;
    hook();
  }
  return static_cast<int>(syscall(SYS_flock, fd, op));
}
#endif

namespace {

// ~100 KB tarball with content unique to `id`
std::string make_tar(unsigned id) {
  std::string buf(1 << 20, '\0');
  size_t used = 0;
  archive *a = archive_write_new();
  archive_write_set_format_pax_restricted(a);
  archive_write_open_memory(a, buf.data(), buf.size(), &used);
  for (unsigned f = 0; f < 50; f++) {
    std::string data =
        "tarball-" + std::to_string(id) + "-file-" + std::to_string(f) + "-";
    data.resize(2000, static_cast<char>('a' + id % 26));
    std::string name =
        "root/dir" + std::to_string(f % 5) + "/f" + std::to_string(f);
    archive_entry *e = archive_entry_new();
    archive_entry_set_pathname(e, name.c_str());
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_entry_set_size(e, static_cast<int64_t>(data.size()));
    assert(archive_write_header(a, e) == ARCHIVE_OK);
    assert(archive_write_data(a, data.data(), data.size()) ==
           static_cast<ssize_t>(data.size()));
    archive_entry_free(e);
  }
  assert(archive_write_close(a) == ARCHIVE_OK);
  archive_write_free(a);
  buf.resize(used);
  return buf;
}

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

IngestResult ingest(TreeStore &store, unsigned id) {
  std::string tar = make_tar(id);
  archive *a = archive_read_new();
  archive_read_support_format_all(a);
  assert(archive_read_open_memory(a, tar.data(), tar.size()) == ARCHIVE_OK);
  return ingest_archive(store, a);
}

#ifdef __linux__
// a TreeStore whose GC pass is always due, with a TTL of an hour
auto gc_store(const std::string &dir) -> std::unique_ptr<TreeStore> {
  return std::make_unique<TreeStore>(PackCas::open(dir), std::chrono::hours(1),
                                     std::chrono::nanoseconds(0),
                                     std::chrono::nanoseconds(0));
}
// roots `data` as a blob root two hours old, past that TTL
auto expired_root(TreeStore &store, const std::string &data) -> std::string {
  const std::string hash = store.putBlob(data);
  store.registerRoot(hash, false);
  store.sync();
  store.cas().meta_put("B" + hash, old_stamp());
  return hash;
}
// whether another open file description gets the writer flock at once
auto writer_free(const std::string &dir) -> bool {
  const int fd = open((dir + "/lock").c_str(), O_RDWR | O_CLOEXEC);
  assert(fd >= 0);
  const bool got = flock(fd, LOCK_EX | LOCK_NB) == 0;
  close(fd);
  return got;
}
// runs `write` in a child process and waits for it to succeed
std::string gc_race_dir;
void in_child(void (*write)()) {
  const pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    write();
    _exit(0);
  }
  int st;
  assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
         WEXITSTATUS(st) == 0);
}

// maybeGc(): another process's ingest commits a blob and its root after
// the pass has begun, just before the pass takes the writer lock. The
// keep-set is decided under that lock, so the sweep keeps both
const std::string kRacingBlob = "rooted while a GC pass runs";
void gc_keeps_racing_root(const std::string &dir) {
  auto owned = gc_store(dir);
  TreeStore &store = *owned;
  // a root past its TTL, so the pass sweeps
  const std::string expired = expired_root(store, "expired root");
  gc_race_dir = dir;
  before_nb_flock = [] {
    in_child([] {
      TreeStore other(PackCas::open(gc_race_dir));
      other.registerRoot(other.putBlob(kRacingBlob), false);
      other.sync();
    });
  };
  store.maybeGc();
  assert(before_nb_flock == nullptr);
  assert(!store.cas().has(expired));
  std::string out;
  assert(store.cas().get(blake3_hash(kRacingBlob), out) && out == kRacingBlob);
  printf("gc keeps a racing root ok\n");
}

// a due pass that finds no root expired takes no writer lock: it waits
// for no writer and commits nothing
bool gc_took_lock = false;
void gc_idle_pass_takes_no_lock(const std::string &dir) {
  auto store = gc_store(dir);
  store->registerRoot(store->putBlob("a fresh root"), false);
  store->sync();
  before_nb_flock = [] { gc_took_lock = true; };
  store->maybeGc();
  assert(!gc_took_lock);
  before_nb_flock = nullptr;
  printf("gc idle pass takes no lock ok\n");
}

// a pass finds a root expired, but before it holds the writer lock
// another process ingests that root again: the pass then expires and
// sweeps nothing, keeps the root, and leaves the writer lock free for the
// next writer
const std::string kRefreshed = "a root ingested again";
void gc_refreshed_root(const std::string &dir) {
  auto store = gc_store(dir);
  const std::string hash = expired_root(*store, kRefreshed);
  gc_race_dir = dir;
  before_nb_flock = [] {
    in_child([] {
      TreeStore other(PackCas::open(gc_race_dir));
      other.registerRoot(other.putBlob(kRefreshed), false);
      other.sync();
    });
  };
  store->maybeGc();
  assert(before_nb_flock == nullptr);
  std::string out;
  assert(store->cas().get(hash, out) && out == kRefreshed);
  assert(writer_free(dir));
  in_child([] {
    auto other = PackCas::open(gc_race_dir);
    (void)other->put("written after a pass that expired nothing");
    other->sync();
  });
  printf("gc refreshed root ok\n");
}
#endif

} // namespace

int main(int argc, char **argv) {
  std::string dir = argc > 1 ? argv[1] : make_test_dir("packcas-gc-test");

  constexpr auto kTtl = std::chrono::hours(1);
  constexpr auto kNoDelay = std::chrono::nanoseconds(0);
  TreeStore store(PackCas::open(dir), kTtl, kNoDelay, kNoDelay);

  auto first = ingest(store, 0);
  uint64_t size0;
  std::string nar0 = nar_sha256(store, first.root, size0);

  std::string warm_blob = store.putBlob("blob kept alive by touch");
  store.registerRoot(warm_blob, false);
  std::string cold_blob = store.putBlob("blob left to expire");
  store.registerRoot(cold_blob, false);

  std::vector<IngestResult> roots;
  for (unsigned id = 1; id <= 5; id++)
    roots.push_back(ingest(store, id));
  uint64_t size_before = store.cas().pack_size();

  // backdate every root: sleeping past the TTL races the syncs in between
  std::vector<std::string> keys;
  for (const char *prefix : {"R", "B"})
    store.cas().meta_scan(prefix, [&](std::string_view key, std::string_view) {
      keys.emplace_back(key);
      return true;
    });
  for (const auto &key : keys)
    store.cas().meta_put(key, old_stamp());
  // keep tarball 0 alive
  store.touchRoot(first.root);
  store.touchRoot(warm_blob, false);
  auto last = ingest(store, 6);

  uint64_t size = store.cas().pack_size();
  printf("pack size %lu -> %lu after TTL expiry\n",
         static_cast<unsigned long>(size_before),
         static_cast<unsigned long>(size));
  assert(size < size_before);
  assert(store.hasTree(last.root));

  assert(store.hasTree(first.root));
  uint64_t size1;
  assert(nar_sha256(store, first.root, size1) == nar0 && size1 == size0);

  size_t evicted = 0;
  for (auto &r : roots)
    if (!store.hasTree(r.root))
      evicted++;
  printf("evicted %zu of %zu cold roots\n", evicted, roots.size());
  assert(evicted == roots.size());

  assert(store.cas().has(warm_blob));
  assert(!store.cas().has(cold_blob));

  auto again = ingest(store, 1);
  assert(store.hasTree(again.root));

  store.sync();
  {
    TreeStore reopened(PackCas::open(dir), kTtl, kNoDelay, kNoDelay);
    assert(reopened.hasTree(first.root));
    uint64_t size2;
    assert(nar_sha256(reopened, first.root, size2) == nar0);
  }

#ifdef __linux__
  gc_keeps_racing_root(dir + "/gc-race-test");
  gc_idle_pass_takes_no_lock(dir + "/gc-idle-test");
  gc_refreshed_root(dir + "/gc-refresh-test");
#endif

  printf("gc test ok\n");
  return 0;
}
