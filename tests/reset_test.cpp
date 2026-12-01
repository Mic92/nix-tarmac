// A reset removes the cache directory, and the next open makes another at
// the same path with a lock file of its own. A process that still has the
// removed cache open holds the old lock, which excludes no writer of the
// new cache: it must not open, create or unlink a pack there.
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#endif

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

// Seconds after which a process of this test is ended by SIGALRM: an open
// that never ends then fails the test instead of hanging the check.
constexpr unsigned kBound = 60;

// whether body returned true in a fresh process
template <typename Body> bool in_child(Body body) {
  const pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    alarm(kBound);
    _exit(body() ? 0 : 1);
  }
  int st;
  return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

void store(PackCas &cas, const std::string &data) {
  (void) cas.put(data);
  cas.sync();
}

void compact(PackCas &cas) {
  cas.compact([](std::string_view) { return true; });
}

// whether call fails with ReplacedError; says what it did instead
template <typename Call> bool refused(const char *what, Call call) {
  try {
    call();
    fprintf(stderr, "%s: returned\n", what);
  } catch (const ReplacedError &) {
    return true;
  } catch (const std::exception &err) {
    fprintf(stderr, "%s: %s\n", what, err.what());
  }
  return false;
}

// Another process's open() finds the index damaged and resets the cache,
// stores "fresh" in the new one and compacts it up to pack.<gen>. Only the
// first meta page's magic is damaged: LMDB reads it when it opens an index
// and never again, so the process that has the cache open is not disturbed.
bool replace(const std::string &dir, int gen) {
  const int fd = open((dir + "/index/data.mdb").c_str(), O_WRONLY);
  assert(fd >= 0 && pwrite(fd, "junk", 4, 16) == 4);
  close(fd);
  return in_child([&] {
    auto cas = PackCas::open(dir);
    const bool reset = cas->pack_size() == 0;
    store(*cas, "fresh");
    for (int i = 0; i < gen; i++) {
      compact(*cas);
    }
    return reset;
  });
}

// whether a fresh process finds data in the cache; a pack that lost its
// bytes reads as corrupt
bool fresh_reads(const std::string &dir, const std::string &data) {
  return in_child([&] {
    std::string out;
    try {
      return PackCas::open(dir)->get(blake3_hash(data), out) && out == data;
    } catch (const CorruptError &) {
      return false;
    }
  });
}

// The old index names a generation that the old handle has not mapped, and
// the new cache's live pack has that number. The old handle's batch must
// not go into that pack: the old lock holds off no writer of the new cache,
// whose batch here lands between the old handle's two blobs.
void unmapped_generation(const std::string &dir) {
  auto stale = PackCas::open(dir);
  assert(in_child([&] {
    auto cas = PackCas::open(dir);
    store(*cas, "stale");
    compact(*cas);
    return true;
  }));
  assert(replace(dir, 1));
  const auto stale_put = [&](const char *data) {
    try {
      (void) stale->put(data);
    } catch (const ReplacedError &) {
    }
  };
  stale_put("a1");
  assert(in_child([&] {
    store(*PackCas::open(dir), "b1");
    return true;
  }));
  stale_put("a2");
  assert(fresh_reads(dir, "b1"));
  // a blob of the generation it cannot map is not read either
  assert(refused("get", [&] {
    std::string out;
    (void) stale->get(blake3_hash("stale"), out);
  }));
}

// The old handle compacts under the old lock, and the new cache's live
// pack, pack.<gen>, has a name the compaction uses. The reset comes before
// the compaction or inside it, run from its liveness callback. Whether the
// new cache still has its blob afterwards.
bool compaction(const std::string &dir, bool inside, bool fails, int gen) {
  auto stale = PackCas::open(dir);
  store(*stale, "stale");
  bool replaced = !inside && replace(dir, gen);
  try {
    stale->compact([&](std::string_view) {
      replaced = replaced || replace(dir, gen);
      if (fails) {
        throw std::runtime_error("liveness failed");
      }
      return true;
    });
  } catch (const std::runtime_error &) {
  }
  assert(replaced);
  return fresh_reads(dir, "fresh");
}

// An open that fails for a reason of its own removes the cache once and
// then gives up.
bool open_fails(const std::string &dir) {
  try {
    (void) PackCas::open(dir);
  } catch (const std::exception &) {
    return true;
  }
  return false;
}

// A pack that is not the live one is unlinked by an open that gets the
// writer lock; the cache is not reset for it: what else is there stays.
bool stray_pack_removed(const std::string &dir) {
  std::filesystem::create_directories(dir + "/keep");
  const std::string stray = dir + "/pack.7";
  const int fd = open(stray.c_str(), O_WRONLY | O_CREAT, 0600);
  assert(fd >= 0 && close(fd) == 0);
  (void) PackCas::open(dir);
  return !std::filesystem::exists(stray) &&
         std::filesystem::exists(dir + "/keep");
}

// Another process resets the cache inside a handle's batch. The handle's
// writes inside the batch still return; the commit, which ends them in the
// removed cache, is refused, and leaves no batch and the writer lock free.
// A write by itself is then refused, and so is a compaction, which fails.
void replaced_named(const std::string &dir) {
  auto stale = PackCas::open(dir);
  (void) stale->put("old");
  const int lock = open((dir + "/lock").c_str(), O_RDWR);
  assert(replace(dir, 0));
  stale->meta_put("record", "new");
  stale->meta_del("record");
  assert(refused("sync", [&] { stale->sync(); }));
#ifdef __linux__
  assert(syscall(SYS_flock, lock, LOCK_EX | LOCK_NB) == 0);
#endif
  close(lock);
  assert(refused("meta_put", [&] { stale->meta_put("record", "new"); }));
  assert(refused("meta_del", [&] { stale->meta_del("record"); }));
  assert(refused("compact", [&] { compact(*stale); }));
  assert(refused("check_live", [&] { stale->check_live(); }));
}

#ifdef __linux__
// the cache that another process resets when flock() is next called
const std::string *overlap = nullptr;

// Another process's reset lands inside an open that has opened the
// directory: its pack is not found there, and the path names the other
// process's new cache. The open must not remove that cache for a failure
// of its own, nor clean it up by the old cache's generation (compacted:
// the old cache's live pack is pack.1, the new one's pack.0); it opens what
// is at the path.
bool overlapped_open(const std::string &dir, bool compacted) {
  {
    auto old = PackCas::open(dir);
    store(*old, "old");
    if (compacted) {
      compact(*old);
    }
  }
  overlap = &dir;
  auto cas = PackCas::open(dir);
  assert(overlap == nullptr);
  return cas->has(blake3_hash("fresh")) && fresh_reads(dir, "fresh");
}

// how often fstat() misreported a directory's inode number; -1: it does not
int misreports = -1;

// Where a descriptor and its path never agree about a directory, open()
// must not take every failed attempt for one that a reset overlapped, and
// go round for ever. The pack's name is taken by a directory, so that the
// attempt fails after it has opened the cache directory. The open must end,
// with a new cache or with an error: the count in fstat() ends one that
// does not. That fstat() was reached is part of the row.
bool disagreeing_identities(const std::string &dir) {
  std::filesystem::create_directories(dir + "/pack.0");
  misreports = 0;
  const bool ended = in_child([&] {
    try {
      (void) PackCas::open(dir);
    } catch (const std::exception &) {
    }
    return misreports > 0;
  });
  misreports = -1;
  return ended;
}

// how often the open under test has called flock(); -1: not counted, and
// PackCas's waits between two calls are not cut short
int lock_calls = -1;
// so many of these calls, from open's try on, fail as if another process
// held the writer lock
int lock_busy = 0;
// 1: that process's batch creates the pack at the second call; 2: a
// directory takes the pack's name then
int lock_plant = 0;
// the first call at which lock_pack was there; 0: at none
int pack_since = 0;
std::string lock_pack;

void count_lock(const std::string &dir, int busy, int plant) {
  lock_pack = dir + "/pack.0";
  lock_busy = busy;
  lock_plant = plant;
  pack_since = 0;
  lock_calls = 0;
}

// A pack is created under the writer lock alone, by an open as by a batch:
// no two handles on one lock file create one name at once. Whether an open
// of dir called flock() this often, and first had its pack at the call since.
bool lock_use(const std::string &dir, int busy, bool plant, int calls,
              int since) {
  count_lock(dir, busy, plant);
  (void) PackCas::open(dir);
  const bool as_asked = lock_calls == calls && pack_since == since;
  lock_calls = -1;
  return as_asked;
}

// An open that waits for the writer lock as long as PackCas waits for it
// throws, and removes nothing: the cache is the lock's holder's to write.
bool wait_removes_nothing(const std::string &dir) {
  std::filesystem::create_directories(dir + "/keep");
  count_lock(dir, 1 << 30, 0);
  const bool threw = open_fails(dir);
  lock_calls = -1;
  return threw && std::filesystem::exists(dir + "/keep");
}

// A failure that is not the wait's is answered as without the wait: the
// pack's name is taken by a directory once a try for the lock has failed,
// and the open removes the cache and returns a new one. Under #54's rule it
// throws an error that begins with "cache ".
bool wait_keeps_reset(const std::string &dir, int busy) {
  std::filesystem::create_directories(dir + "/keep");
  count_lock(dir, busy, 2);
  bool as_before = false;
  try {
    (void) PackCas::open(dir);
    as_before = !std::filesystem::exists(dir + "/keep");
  } catch (const std::exception &err) {
    as_before = std::string_view(err.what()).starts_with("cache ");
  }
  lock_calls = -1;
  return as_before;
}
#endif

} // namespace

#ifdef __linux__
// interposes PackCas's fstat(), under the name the headers give it here.
// The count ends an open that believes the misreport and goes round.
extern "C" __attribute__((visibility("default"))) int
fstat(int fd, struct stat *out) noexcept {
  const int res = static_cast<int>(syscall(SYS_fstat, fd, out));
  if (res == 0 && misreports >= 0 && S_ISDIR(out->st_mode)) {
    assert(++misreports < 100);
    out->st_ino++;
  }
  return res;
}

// interposes PackCas's flock(): open() calls it once the index, the
// directory and the lock file are open, and maps the pack after it. In a
// namespace, so that the name does not hide fcntl.h's struct flock.
namespace interposed {
extern "C" __attribute__((visibility("default"))) int flock(int fd, int op) {
  if (overlap != nullptr) {
    const std::string &dir = *overlap;
    overlap = nullptr;
    assert(replace(dir, 0));
  }
  if (lock_calls >= 0) {
    lock_calls++;
    if (pack_since == 0 && std::filesystem::exists(lock_pack)) {
      pack_since = lock_calls;
    }
    if (lock_plant == 1 && lock_calls == 2) {
      close(open(lock_pack.c_str(), O_WRONLY | O_CREAT, 0600));
    }
    if (lock_plant == 2 && lock_calls == 2) {
      mkdir(lock_pack.c_str(), 0700);
    }
    if (lock_calls <= lock_busy) {
      errno = EWOULDBLOCK;
      return -1;
    }
  }
  return static_cast<int>(syscall(SYS_flock, fd, op));
}
} // namespace interposed

// interposes the sleep between two of PackCas's tries for the writer lock,
// so that a counted open reaches the end of that wait at once
extern "C" __attribute__((visibility("default"))) int
nanosleep(const struct timespec *req, struct timespec *rem) {
  return lock_calls >= 0 ? 0
                         : static_cast<int>(syscall(SYS_nanosleep, req, rem));
}
#endif

int main(int argc, char **argv) {
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-reset-test");
  alarm(kBound);
  unmapped_generation(dir + "/map");
  // the compaction creates pack.1, with O_TRUNC
  assert(compaction(dir + "/create", false, false, 1));
  // it unlinks pack.0 when it ends
  assert(compaction(dir + "/retire", true, false, 0));
  // and pack.1 when it fails
  assert(compaction(dir + "/fail", true, true, 1));
  // under a regular file no cache can be made
  assert(open_fails(dir + "/fail/lock/cache"));
  assert(stray_pack_removed(dir + "/stray"));
  replaced_named(dir + "/replaced");
#ifdef __linux__
  assert(overlapped_open(dir + "/open", false));
  assert(overlapped_open(dir + "/compacted", true));
  assert(disagreeing_identities(dir + "/identities"));
  // an open that did not get the lock takes it, creates the pack, and
  // gives the lock back
  assert(lock_use(dir + "/creator", 1, false, 3, 3));
  // it does not wait for the lock where the pack is there
  assert(lock_use(dir + "/creator", 1, false, 1, 1));
  // an open that got the lock gives it back once the pack is there
  assert(lock_use(dir + "/winner", 0, false, 2, 2));
  // a wait for the lock ends when its holder has created the pack
  assert(lock_use(dir + "/waiter", 3, true, 2, 0));
  assert(wait_removes_nothing(dir + "/held"));
  assert(wait_keeps_reset(dir + "/other", 2));
  // one call fails, and the directory takes the pack's name at the second,
  // which gets the lock: the create fails after the wait got the lock
  assert(wait_keeps_reset(dir + "/got", 1));
#endif
  printf("reset ok\n");
  return 0;
}
