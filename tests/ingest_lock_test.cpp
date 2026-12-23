// The pack writer (the flock on <cache>/lock and LMDB's write txn) and an
// ingest: after an ingest or a commit fails, the writer is free and the
// batch is over. Another thread writes; what the batch wrote is gone
// from the index and from the pack, or committed after a failed index
// flush alone; and what an earlier handle committed still reads back.
// A batch that the caller had open before an ingest stays the caller's.
#include "pack_cas.hpp"
#include "test_tmp.hpp"
#include "tree.hpp"

#include <archive.h>
#include <archive_entry.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/mman.h>
#include <sys/syscall.h>

// the nth fdatasync, synchronous msync or ftruncate from now fails
static int fail_fdatasync = 0;
static int fail_msync = 0;
static int fail_ftruncate = 0;
extern "C" __attribute__((visibility("default"))) int fdatasync(int fd) {
  if (fail_fdatasync > 0 && --fail_fdatasync == 0) {
    errno = EIO;
    return -1;
  }
  return static_cast<int>(syscall(SYS_fdatasync, fd));
}
extern "C" __attribute__((visibility("default"))) int
msync(void *addr, size_t len, int flags) {
  if ((flags & MS_SYNC) != 0 && fail_msync > 0 && --fail_msync == 0) {
    errno = EIO;
    return -1;
  }
  return static_cast<int>(syscall(SYS_msync, addr, len, flags));
}
extern "C" __attribute__((visibility("default"))) int
ftruncate(int fd, off_t len) noexcept {
  if (fail_ftruncate > 0 && --fail_ftruncate == 0) {
    errno = ENOSPC;
    return -1;
  }
  return static_cast<int>(syscall(SYS_ftruncate, fd, len));
}
// the boot marker's rename into place, or its removal, fails
static bool fail_mark = false;
static bool fail_unmark = false;
extern "C" __attribute__((visibility("default"))) int
renameat(int old_fd, const char *old_path, int new_fd,
         const char *new_path) noexcept {
  if (fail_mark && std::strcmp(new_path, "unsynced") == 0) {
    errno = EIO;
    return -1;
  }
  return static_cast<int>(
      syscall(SYS_renameat2, old_fd, old_path, new_fd, new_path, 0));
}
extern "C" __attribute__((visibility("default"))) int
unlinkat(int fd, const char *path, int flags) noexcept {
  if (fail_unmark && std::strcmp(path, "unsynced") == 0) {
    errno = EIO;
    return -1;
  }
  return static_cast<int>(syscall(SYS_unlinkat, fd, path, flags));
}
#endif

namespace {

void check(bool ok, const std::string &what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what.c_str());
    std::abort();
  }
}

auto random_bytes(size_t n, unsigned seed) -> std::string {
  std::mt19937_64 gen(seed);
  std::string out(n, '\0');
  for (size_t i = 0; i < n; i += sizeof(uint64_t)) {
    const uint64_t word = gen();
    std::memcpy(out.data() + i, &word, std::min(sizeof(word), n - i));
  }
  return out;
}

struct Member {
  std::string path;
  std::string data;
  std::string hardlink; // a hard link to this path when not empty
};

// a tar in memory
auto make_tar(const std::vector<Member> &members) -> std::string {
  size_t cap = 1 << 20;
  for (const auto &m : members) {
    cap += m.data.size() + 4096;
  }
  std::string buf(cap, '\0');
  size_t used = 0;
  archive *a = archive_write_new();
  archive_write_set_format_pax_restricted(a);
  check(archive_write_open_memory(a, buf.data(), buf.size(), &used) ==
            ARCHIVE_OK,
        "archive_write_open_memory");
  for (const auto &m : members) {
    archive_entry *e = archive_entry_new();
    archive_entry_set_pathname(e, m.path.c_str());
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    if (!m.hardlink.empty()) {
      archive_entry_set_hardlink(e, m.hardlink.c_str());
    }
    archive_entry_set_size(e, static_cast<int64_t>(m.data.size()));
    check(archive_write_header(a, e) == ARCHIVE_OK, "archive_write_header");
    if (!m.data.empty()) {
      check(archive_write_data(a, m.data.data(), m.data.size()) ==
                static_cast<ssize_t>(m.data.size()),
            "archive_write_data");
    }
    archive_entry_free(e);
  }
  check(archive_write_close(a) == ARCHIVE_OK, "archive_write_close");
  archive_write_free(a);
  buf.resize(used);
  return buf;
}

// whether another open file description gets the writer flock at once
auto writer_free(const std::string &dir) -> bool {
  const int fd = open((dir + "/lock").c_str(), O_RDWR | O_CLOEXEC);
  check(fd >= 0, "open lock");
  const bool got = flock(fd, LOCK_EX | LOCK_NB) == 0;
  if (got) {
    flock(fd, LOCK_UN);
  }
  close(fd);
  return got;
}

// no batch is left open on the thread that failed: another thread
// writes and commits
void other_thread_writes(PackCas &cas, const std::string &what) {
  std::string error;
  std::thread([&] {
    try {
      (void)cas.put("from another thread after " + what);
      cas.sync();
    } catch (const std::exception &err) {
      error = err.what();
    }
  }).join();
  check(error.empty(),
        "another thread could not write after " + what + ": " + error);
}

// whether the cache gives the blob back, byte for byte
auto reads_back(PackCas &cas, const std::string &blob) -> bool {
  try {
    std::string out;
    return cas.get(blake3_hash(blob), out) && out == blob;
  } catch (const std::exception &) {
    return false;
  }
}

// whether the ingest of `tar` fails
auto ingest_fails(TreeStore &store, const std::string &tar) -> bool {
  archive *arc = archive_read_new();
  archive_read_support_format_all(arc);
  check(archive_read_open_memory(arc, tar.data(), tar.size()) == ARCHIVE_OK,
        "archive_read_open_memory");
  try {
    (void)ingest_archive(store, arc);
  } catch (const std::exception &) {
    return true;
  }
  return false;
}

// `member` is the archive's first member: what the ingest wrote before
// it failed, if it got that far. The cache holds a blob that an earlier
// handle committed.
void failed_ingest_frees_writer(const std::string &dir, const std::string &tar,
                                const std::string &member,
                                const std::string &what) {
  const std::string kept = "committed by an earlier handle";
  {
    auto earlier = PackCas::open(dir);
    (void)earlier->put(kept);
    earlier->sync();
  }
  TreeStore store(PackCas::open(dir));
  const uint64_t size = store.cas().pack_size();
  check(ingest_fails(store, tar), "ingested: " + what);
  check(writer_free(dir), "the writer lock kept after " + what);
  const uint64_t size_after = store.cas().pack_size();
  other_thread_writes(store.cas(), what);
  check(!store.cas().has(blake3_hash(member)),
        "the blob written before " + what + " is still in the cache");
  check(reads_back(store.cas(), kept),
        "a blob committed earlier was lost by " + what);
  check(size_after == size, "the pack kept the bytes written before " + what);
}

// a batch that the caller had open before the ingest is the caller's: an
// ingest that fails before its commit leaves it open, and the caller's
// sync() commits it. The batch after it is the next failed ingest's own.
void failed_ingest_keeps_callers_batch(const std::string &dir,
                                       const std::string &tar) {
  TreeStore store(PackCas::open(dir));
  const std::string blob = "written by the caller before the ingest";
  const std::string id = store.putBlob(blob);
  store.registerRoot(id, false);
  bool theirs = true;
  std::thread([&] { theirs = store.cas().in_batch(); }).join();
  check(!theirs, "another thread's batch counted as the calling thread's");
  check(ingest_fails(store, tar), "ingested inside the caller's batch");
  store.sync();
  std::string stamp;
  check(reads_back(store.cas(), blob),
        "a failed ingest dropped the blob its caller wrote before it");
  check(store.cas().meta_get("B" + id, stamp),
        "a failed ingest dropped the root record its caller wrote before it");
  check(ingest_fails(store, tar), "ingested after the caller's commit");
  check(writer_free(dir),
        "the writer lock kept after an ingest that failed after a commit");
}

#ifdef __linux__
// a commit that fails at its pack flush, at its index commit or at its
// index flush; the last alone leaves the batch committed
void failed_commit_frees_writer(const std::string &dir) {
  auto cas = PackCas::open(dir);
  struct Failure {
    int *nth;
    int at;
    std::string what;
    bool committed;
  };
  const std::array<Failure, 3> failures{
      {{&fail_fdatasync, 1, "fdatasync pack", false},
       {&fail_msync, 1, "txn_commit", false},
       {&fail_msync, 2, "env_sync", true}}};
  for (const auto &failure : failures) {
    const std::string blob = "before a failed " + failure.what;
    const uint64_t size = cas->pack_size();
    (void)cas->put(blob);
    *failure.nth = failure.at;
    std::string error;
    try {
      cas->sync();
    } catch (const std::exception &err) {
      error = err.what();
    }
    check(error.starts_with(failure.what),
          "no failed " + failure.what + ": " + error);
    check(writer_free(dir), "the writer lock kept after a failed " +
                                failure.what);
    const uint64_t size_after = cas->pack_size();
    other_thread_writes(*cas, "a failed " + failure.what);
    const bool there = failure.committed ? reads_back(*cas, blob)
                                         : cas->has(blake3_hash(blob));
    check(there == failure.committed,
          "the blob written before a failed " + failure.what +
              (there ? " is still in the cache" : " does not read back"));
    check(failure.committed || size_after == size,
          "the pack kept the bytes written before a failed " + failure.what);
  }
  // the cut of the pack fails too: the error is still the pack flush's
  (void)cas->put("before a failed fdatasync and a failed ftruncate");
  fail_fdatasync = fail_ftruncate = 1;
  std::string error;
  try {
    cas->sync();
  } catch (const std::exception &err) {
    error = err.what();
  }
  check(fail_ftruncate == 0, "the cut of the pack was not reached");
  check(error.ends_with(std::strerror(EIO)),
        "the pack flush's error was renamed: " + error);
  // no batch is open now, so abort() does not reach the cut
  fail_ftruncate = 1;
  cas->abort();
  check(fail_ftruncate == 1, "abort() cut the pack with no batch open");
  fail_ftruncate = 0;
}

// an ingest whose own commit fails at its pack flush, inside a batch
// that its caller had open: the batch stays open and stays the caller's,
// whose sync() commits it. The batch after it is nobody's: the same
// failure drops it.
void failed_flush_keeps_callers_batch(const std::string &dir,
                                      const std::string &tar) {
  TreeStore store(PackCas::open(dir));
  const std::string blob = "written by the caller before the ingest";
  const std::string id = store.putBlob(blob);
  store.registerRoot(id, false);
  fail_fdatasync = 1;
  check(ingest_fails(store, tar), "ingested although its pack flush failed");
  const bool held = !writer_free(dir);
  store.sync();
  std::string stamp;
  check(reads_back(store.cas(), blob),
        "an ingest's failed pack flush dropped the blob its caller wrote");
  check(store.cas().meta_get("B" + id, stamp),
        "an ingest's failed pack flush dropped its caller's root record");
  check(held, "an ingest's failed pack flush gave up its caller's lock");
  (void)store.putBlob("written in the batch after the caller's");
  fail_fdatasync = 1;
  std::string error;
  try {
    store.sync();
  } catch (const std::exception &err) {
    error = err.what();
  }
  check(error.starts_with("fdatasync pack"), "no failed flush: " + error);
  check(writer_free(dir), "the writer lock kept after a failed fdatasync pack "
                          "in the batch after a caller's");
  // an ingest on another thread fails at its first write and does not
  // make this thread's batch a caller's: the same failure drops it too
  (void)store.putBlob("written while another thread ingests");
  bool failed = false;
  std::thread([&] { failed = ingest_fails(store, tar); }).join();
  check(failed, "ingested into another thread's batch");
  check(!writer_free(dir),
        "another thread's failed ingest freed this thread's batch");
  fail_fdatasync = 1;
  try {
    store.sync();
  } catch (const std::exception &) { // NOLINT(bugprone-empty-catch)
  }
  check(writer_free(dir), "the writer lock kept after a failed fdatasync pack "
                          "in a batch another thread's ingest met");
}

// a commit() whose boot marker is not written drops its batch, as a
// failed pack flush does; a sync() whose marker is not removed has
// committed its batch. The writer is free after both.
void failed_marker_frees_writer(const std::string &dir) {
  check(access("/proc/sys/kernel/random/boot_id", R_OK) == 0,
        "procfs names no boot, so commit() writes no marker");
  auto cas = PackCas::open(dir);
  const std::string dropped = "before a failed mark";
  (void)cas->put(dropped);
  fail_mark = true;
  std::string error;
  try {
    cas->commit();
  } catch (const std::exception &err) {
    error = err.what();
  }
  fail_mark = false;
  check(error.starts_with("mark "), "no failed mark: " + error);
  check(writer_free(dir), "the writer lock kept after a failed mark");
  check(!cas->has(blake3_hash(dropped)),
        "the blob written before a failed mark is still in the cache");
  const std::string kept = "before a failed unmark";
  (void)cas->put(kept);
  cas->commit();
  fail_unmark = true;
  error.clear();
  try {
    cas->sync();
  } catch (const std::exception &err) {
    error = err.what();
  }
  fail_unmark = false;
  check(error.starts_with("unmark "), "no failed unmark: " + error);
  check(writer_free(dir), "the writer lock kept after a failed unmark");
  check(reads_back(*cas, kept),
        "the blob committed before a failed unmark does not read back");
}

// a commit() of a batch that its caller had open before a failed ingest,
// whose marker is not written: the batch stays open and stays the
// caller's, whose sync() commits it
void failed_mark_keeps_callers_batch(const std::string &dir,
                                     const std::string &tar) {
  TreeStore store(PackCas::open(dir));
  const std::string blob = "written by the caller before a failed mark";
  (void)store.putBlob(blob);
  check(ingest_fails(store, tar), "ingested inside the caller's batch");
  fail_mark = true;
  std::string error;
  try {
    store.commit();
  } catch (const std::exception &err) {
    error = err.what();
  }
  fail_mark = false;
  check(error.starts_with("mark "), "no failed mark: " + error);
  check(!writer_free(dir), "a failed mark gave up its caller's batch");
  store.sync();
  check(reads_back(store.cas(), blob),
        "a failed mark dropped the blob its caller wrote");
}
#endif

} // namespace

int main() {
  const std::string base = make_test_dir("packcas-ingest-lock-test");

  // the first two fail after "a" was written: in the reader (truncated)
  // and in the consumer (a hard link to a directory); the third fails
  // inside "a", before any write
  const std::string a = random_bytes(200000, 3);
  const std::string whole =
      make_tar({{"a", a, {}}, {"b", random_bytes(200000, 4), {}}});
  failed_ingest_frees_writer(base + "/truncated",
                             whole.substr(0, whole.size() - 100000), a,
                             "a truncated archive");
  failed_ingest_frees_writer(base + "/bad-link",
                             make_tar({{"a", a, {}}, {"link", "", "/"}}), a,
                             "a hard link to a directory");
  failed_ingest_frees_writer(base + "/cut-first", whole.substr(0, 100000), a,
                             "an archive cut inside its first member");
  failed_ingest_keeps_callers_batch(base + "/callers-batch",
                                    whole.substr(0, whole.size() - 100000));
#ifdef __linux__
  failed_commit_frees_writer(base + "/commit");
  failed_flush_keeps_callers_batch(base + "/callers-flush", whole);
  failed_marker_frees_writer(base + "/marker");
  failed_mark_keeps_callers_batch(base + "/callers-mark",
                                  whole.substr(0, whole.size() - 100000));
#endif

  puts("ingest lock test ok");
  return 0;
}
