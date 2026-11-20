// multi-process safety: concurrent writers must not lose data, and a
// SIGKILLed writer must never corrupt the store or lose synced batches
#include "test_tmp.hpp"

#include "tree.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#ifdef __linux__
#include <sys/mman.h>
#include <sys/syscall.h>

// interposes liblmdb's msync to count synchronous index flushes
static unsigned msyncs = 0;
extern "C" __attribute__((visibility("default"))) int
msync(void *addr, size_t len, int flags) {
  if ((flags & MS_SYNC) != 0)
    msyncs++;
  return static_cast<int>(syscall(SYS_msync, addr, len, flags));
}

// the next non-blocking flock first compacts `compact_first` in a child:
// it lands between open()'s index read and its writer flock
static const char *compact_first = nullptr;
extern "C" __attribute__((visibility("default"))) int flock(int fd, int op) {
  if ((op & LOCK_NB) != 0 && compact_first != nullptr) {
    const std::string dir = compact_first;
    compact_first = nullptr;
    const pid_t pid = fork();
    if (pid == 0) {
      PackCas::open(dir)->compact([](std::string_view) { return true; });
      _exit(0);
    }
    int st;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
           WEXITSTATUS(st) == 0);
  }
  return static_cast<int>(syscall(SYS_flock, fd, op));
}
#endif

namespace {

int data_sync(int fd) {
#ifdef __APPLE__
  return fcntl(fd, F_BARRIERFSYNC);
#else
  return fdatasync(fd);
#endif
}

std::string blob_for(unsigned child, unsigned i) {
  std::string b = "child-" + std::to_string(child) + "-" + std::to_string(i);
  b.resize(100 + (i * 37) % 5000, static_cast<char>('a' + child));
  return b;
}

void concurrent_writers(const std::string &dir) {
  constexpr unsigned kChildren = 4, kBlobs = 500;
  for (unsigned c = 0; c < kChildren; c++) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      auto cas = PackCas::open(dir);
      for (unsigned i = 0; i < kBlobs; i++) {
        (void) cas->put(blob_for(c, i));
        if (i % 100 == 0)
          cas->sync();
      }
      cas->sync();
      _exit(0);
    }
  }
  for (unsigned c = 0; c < kChildren; c++) {
    int st;
    assert(wait(&st) > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }
  auto cas = PackCas::open(dir);
  std::string out;
  for (unsigned c = 0; c < kChildren; c++)
    for (unsigned i = 0; i < kBlobs; i++)
      assert(cas->get(blake3_hash(blob_for(c, i)), out) &&
             out == blob_for(c, i));
  printf("concurrent writers ok\n");
}

// child appends the batch's hashes to the log only after sync() returned,
// so everything in the log must survive a SIGKILL
void killer(const std::string &dir, const std::string &log, uint64_t seed) {
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    FILE *f = fopen(log.c_str(), "a");
    assert(f);
    auto cas = PackCas::open(dir);
    std::mt19937_64 rng(seed);
    std::vector<std::string> batch;
    for (unsigned i = 0;; i++) {
      std::string data = "crash-" + std::to_string(seed) + "-" +
                         std::to_string(i) + "-" +
                         std::to_string(rng());
      data.resize(100 + rng() % 8000, 'x');
      batch.push_back(cas->put(data));
      if (batch.size() >= 25) {
        cas->sync();
        for (auto &h : batch)
          fprintf(f, "%s\n", to_hex(h).c_str());
        fflush(f);
        assert(data_sync(fileno(f)) == 0);
        batch.clear();
      }
    }
  }
  std::mt19937_64 rng(seed ^ 0xdead);
  usleep(2000 + rng() % 60000);
  kill(pid, SIGKILL);
  int st;
  assert(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st));
}

void crash_recovery(const std::string &dir) {
  std::string log = dir + "/../crash-log";
  remove(log.c_str());
  for (uint64_t round = 0; round < 20; round++) {
    killer(dir, log, round);
    if (round == 0) // tear a line on purpose, so the cut below always matters
      std::ofstream(log, std::ios::app) << "torn";
    // a kill can tear the last line, and the next round would append to it
    std::ifstream in(log);
    std::string s(std::istreambuf_iterator<char>(in), {});
    assert(truncate(log.c_str(), s.rfind('\n') + 1) == 0); // npos + 1 == 0
  }

  auto cas = PackCas::open(dir);
  FILE *f = fopen(log.c_str(), "r");
  assert(f);
  char line[128];
  size_t n = 0;
  std::string out;
  while (fgets(line, sizeof(line), f)) {
    assert(strlen(line) == 65);
    assert(cas->get(from_hex({line, 64}), out));
    n++;
  }
  fclose(f);
  assert(n > 0);
  printf("crash recovery: %zu synced hashes survived 20 kills\n", n);
}

// a lone commit syncs the index once, a batch's sync() at least twice
void ordered_commits([[maybe_unused]] const std::string &dir) {
#ifdef __linux__
  auto cas = PackCas::open(dir);
  unsigned before = msyncs;
  cas->meta_put("k", "v");
  assert(msyncs > before);
  (void) cas->put("ordered");
  before = msyncs;
  cas->sync();
  assert(msyncs >= before + 2);
  printf("ordered commits ok\n");
#endif
}

#ifdef __linux__
// open() removes other generations' packs: one a compaction made live
// after open() read the index must stay, or the next write starts a new
// pack at offset 0 under the entries that pointed into it
void compaction_during_open(const std::string &dir) {
  const std::string kept(50, 'k'), later(50, 'l'); // short: stored raw
  {
    auto cas = PackCas::open(dir);
    (void)cas->put(kept);
    cas->sync();
  }
  compact_first = dir.c_str();
  auto cas = PackCas::open(dir);
  assert(compact_first == nullptr);
  (void)cas->put(later);
  cas->sync();
  std::string out;
  assert(cas->get(blake3_hash(kept), out));
  assert(out == kept);
  printf("compaction during open ok\n");
}
#endif

} // namespace

int main(int argc, char **argv) {
  std::string dir = argc > 1 ? argv[1] : make_test_dir("packcas-crash-test");
  concurrent_writers(dir);
  crash_recovery(dir);
  ordered_commits(dir + "/ordered");
#ifdef __linux__
  compaction_during_open(dir + "/compact-test");
#endif
  return 0;
}
