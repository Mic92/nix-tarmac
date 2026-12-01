// A flush of the index that fails: the handle that was told takes no
// further write, and the next open of the cache holds nothing of it. A
// commit that fails with a code of LMDB's own is not taken for a flush's
// and changes nothing. Linux only: the failures are made by interposed calls.
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#ifdef __linux__
#include <dlfcn.h>
#include <fcntl.h>
#include <lmdb.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <fstream>
#include <functional>
#include <future>
#include <thread>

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

// the nth synchronous msync from now fails with EIO, after
// in_failed_msync, if set, has run
static int fail_msync = 0;
static std::function<void()> in_failed_msync;
extern "C" __attribute__((visibility("default"))) int
msync(void *addr, size_t len, int flags) {
  if ((flags & MS_SYNC) != 0 && fail_msync > 0 && --fail_msync == 0) {
    if (in_failed_msync) {
      in_failed_msync();
    }
    errno = EIO;
    return -1;
  }
  return static_cast<int>(syscall(SYS_msync, addr, len, flags));
}

// the next commit ends its transaction and returns a code of LMDB's own
static bool fail_commit = false;
extern "C" __attribute__((visibility("default"))) int
mdb_txn_commit(MDB_txn *txn) {
  static auto *const real = reinterpret_cast<int (*)(MDB_txn *)>(
      dlsym(RTLD_NEXT, "mdb_txn_commit"));
  if (fail_commit) {
    fail_commit = false;
    mdb_txn_abort(txn);
    return MDB_MAP_FULL;
  }
  return real(txn);
}

namespace {

const std::string kKept = "committed before the failure";

void check(bool ok, const std::string &what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what.c_str());
    std::abort();
  }
}

template <typename Call> auto throws(Call call) -> bool {
  try {
    call();
  } catch (const std::runtime_error &) {
    return true;
  }
  return false;
}

// whether another open file description gets the writer flock at once
auto writer_free(const std::string &dir) -> bool {
  const int fd = open((dir + "/lock").c_str(), O_RDWR | O_CLOEXEC);
  check(fd >= 0, "open lock");
  const bool got = flock(fd, LOCK_EX | LOCK_NB) == 0;
  close(fd);
  return got;
}

auto with_blob(const std::string &dir) -> std::unique_ptr<PackCas> {
  auto cas = PackCas::open(dir);
  (void)cas->put(kKept);
  cas->sync();
  return cas;
}

// `cas` was told of a failed index flush
void resets(std::unique_ptr<PackCas> cas, const std::string &dir,
            const std::string &what) {
  check(throws([&] { cas->sync(); }),
        "the next sync() returned normally after a failed " + what);
  check(throws([&] { (void)cas->put("later"); }),
        "put() was taken after a failed " + what);
  check(throws([&] { cas->meta_put("later", "v"); }),
        "meta_put() was taken after a failed " + what);
  check(throws([&] { cas->meta_del("later"); }),
        "meta_del() was taken after a failed " + what);
  check(throws([&] { cas->compact([](std::string_view) { return true; }); }),
        "compact() was taken after a failed " + what);
  cas.reset();
  check(access((dir + "/poison").c_str(), F_OK) == 0,
        "the cache was not marked after a failed " + what);
  std::string why;
  std::getline(std::ifstream(dir + "/poison"), why);
  check(why == "txn_commit: Input/output error" ||
            why == "env_sync: Input/output error",
        "the mark does not say which flush failed: " + why);
  cas = PackCas::open(dir);
  check(!cas->has(blake3_hash(kKept)),
        "the next open kept the cache after a failed " + what);
}

template <typename Write>
void write_fails(const std::string &dir, int nth, const std::string &what,
                 Write write) {
  auto cas = with_blob(dir);
  cas->meta_put("key", "v");
  (void)cas->put("in the batch");
  cas->sync();
  bool failed = false;
  try {
    fail_msync = nth;
    write(*cas);
  } catch (const std::runtime_error &err) {
    failed = std::string_view(err.what()).find("Input/output") !=
             std::string_view::npos;
  }
  check(failed && fail_msync == 0, "no failed " + what);
  resets(std::move(cas), dir, what);
}

} // namespace
#endif

int main([[maybe_unused]] int argc, [[maybe_unused]] char **argv) {
#ifdef __linux__
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-flush-poison-test");
  alarm(60);
  const auto batch = [](PackCas &cas) {
    (void)cas.put("flushed late");
    cas.sync();
  };
  // a batch's commit flushes once, then its sync() flushes the index
  write_fails(dir + "/sync", 2, "index flush of a batch", batch);
  write_fails(dir + "/commit", 1, "commit of a batch", batch);
  write_fails(dir + "/meta-put", 1, "commit of a meta_put",
              [](PackCas &cas) { cas.meta_put("other", "v"); });
  write_fails(dir + "/meta-del", 1, "commit of a meta_del",
              [](PackCas &cas) { cas.meta_del("key"); });
  write_fails(dir + "/compact", 1, "commit of a compaction", [](PackCas &cas) {
    cas.compact([](std::string_view) { return true; });
  });
  {
    // the commit that makes a new cache's index
    fail_msync = 1;
    check(throws([&] { (void)PackCas::open(dir + "/open"); }) &&
              fail_msync == 0,
          "no failed commit of an open");
    check(access((dir + "/open/poison").c_str(), F_OK) == 0,
          "the cache was not marked after a failed commit of an open");
  }
  {
    // the mark cannot be created: the error says both failures and is no
    // CorruptError, and the handle refuses all the same, promising no reset
    auto cas = with_blob(dir + "/unmarked");
    std::string error;
    try {
      fail_mark = EACCES;
      fail_msync = 2;
      batch(*cas);
    } catch (const CorruptError &) {
    } catch (const std::runtime_error &err) {
      error = err.what();
    }
    check(fail_mark == 0 && fail_msync == 0, "no failed flush and mark");
    check(error == "env_sync: Input/output error; the mark for a reset was "
                   "not created and flushed: Permission denied",
          "a failed flush's error does not say that the mark could not be "
          "made: " + error);
    try {
      error.clear();
      (void)cas->put("later");
    } catch (const std::runtime_error &err) {
      error = err.what();
    }
    check(!error.empty(),
          "put() was taken after a failed flush whose mark was not made");
    check(error.find("reset") == std::string::npos,
          "a refusal promises a reset where no mark was made: " + error);
  }
  {
    // Another thread of the handle begins a batch while a commit is
    // failing: its put() passed before the failure was known. Its sync()
    // is refused, and the refusal drops that batch, though its caller
    // keeps it open, and frees the writer.
    const std::string shared = dir + "/other-thread";
    auto cas = with_blob(shared);
    std::promise<void> told;
    std::thread other;
    bool refused = false;
    in_failed_msync = [&] {
      other = std::thread([&] {
        (void)cas->put("begun while a commit was failing");
        cas->keep_batch();
        told.get_future().wait();
        refused = throws([&] { cas->sync(); });
      });
      while (writer_free(shared)) {
        usleep(1000);
      }
    };
    fail_msync = 1;
    const bool failed = throws([&] { cas->meta_put("other", "v"); });
    in_failed_msync = nullptr;
    check(failed && other.joinable(), "no failed commit beside a thread");
    told.set_value();
    other.join();
    check(refused, "another thread's sync() was taken after a failed commit");
    check(writer_free(shared),
          "another thread's refused sync() kept its batch and the writer");
  }
  {
    auto cas = with_blob(dir + "/lmdb-code");
    fail_commit = true;
    check(throws([&] { cas->meta_put("key", "v"); }) && !fail_commit,
          "no commit failed with MDB_MAP_FULL");
    check(!throws([&] { batch(*cas); }),
          "the handle refused a write after MDB_MAP_FULL");
    cas.reset();
    check(PackCas::open(dir + "/lmdb-code")->has(blake3_hash(kKept)),
          "the cache was reset after MDB_MAP_FULL");
  }
  printf("flush poison ok\n");
#endif
  return 0;
}
