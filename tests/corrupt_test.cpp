// corruption test: truncated/flipped pack must error or misread, never crash
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

#ifdef __linux__
#include <dlfcn.h>
#include <lmdb.h>

// the next mdb_dbi_open returns this instead, if nonzero
static int dbi_open_result = 0;
extern "C" __attribute__((visibility("default"))) int
mdb_dbi_open(MDB_txn *txn, const char *name, unsigned flags, MDB_dbi *dbi) {
  static const auto real = reinterpret_cast<decltype(&mdb_dbi_open)>(
      dlsym(RTLD_NEXT, "mdb_dbi_open"));
  if (const int res = dbi_open_result; res != 0) {
    dbi_open_result = 0;
    return res;
  }
  return real(txn, name, flags, dbi);
}
#endif

int main(int argc, char **argv) {
  std::string dir = argc > 1 ? argv[1] : make_test_dir("packcas-corrupt-test");

  std::mt19937_64 rng(7);
  std::vector<std::string> hashes;
  {
    auto cas = PackCas::open(dir);
    for (int i = 0; i < 1000; i++) {
      std::string data(rng() % 4096, char('a' + i % 26));
      hashes.push_back(cas->put(data));
    }
    cas->sync();
  }

  // flip random bytes in the pack: gets must not crash
  {
    int fd = open((dir + "/pack.0").c_str(), O_RDWR);
    assert(fd >= 0);
    off_t size = lseek(fd, 0, SEEK_END);
    for (int i = 0; i < 100; i++) {
      char c = rng();
      if (pwrite(fd, &c, 1, rng() % size) != 1)
        return 1;
    }
    close(fd);
    auto cas = PackCas::open(dir);
    std::string out;
    size_t rejected = 0;
    for (auto &h : hashes) {
      try {
        (void) cas->get(h, out);
      } catch (const CorruptError &) {
        rejected++;
      }
    }
    printf("bit flips: %zu rejected\n", rejected);
  }

  // truncate the pack: out-of-bounds entries must throw, not SIGBUS
  {
    if (truncate((dir + "/pack.0").c_str(), 100) != 0)
      return 1;
    auto cas = PackCas::open(dir);
    std::string out;
    size_t errors = 0, ok = 0;
    for (auto &h : hashes) {
      try {
        if (cas->get(h, out))
          ok++;
      } catch (std::exception &) {
        errors++;
      }
    }
    assert(errors > 0);
    printf("corrupt test ok: %zu bounds errors, %zu reads\n", errors, ok);
  }

  // truncation while the store is open: get() must throw, never SIGBUS
  {
    std::string dir2 = dir + "/live";
    auto cas = PackCas::open(dir2);
    std::vector<std::string> hs;
    for (int i = 0; i < 100; i++)
      hs.push_back(cas->put(std::string(3000, char('a' + i % 26))));
    cas->sync();
    if (truncate((dir2 + "/pack.0").c_str(), 50) != 0)
      return 1;
    std::string out;
    size_t errors = 0;
    for (auto &h : hs) {
      try {
        (void) cas->get(h, out);
      } catch (std::exception &) {
        errors++;
      }
    }
    assert(errors > 0);
    printf("live truncation ok: %zu errors\n", errors);
  }

  // trashed index: open() must wipe and start fresh
  {
    std::string dir3 = dir + "/heal";
    {
      auto cas = PackCas::open(dir3);
      (void) cas->put("hello");
      cas->sync();
    }
    int fd = open((dir3 + "/index/data.mdb").c_str(), O_WRONLY);
    assert(fd >= 0);
    std::string junk(4096, char(0x5a));
    assert(pwrite(fd, junk.data(), junk.size(), 0) > 0);
    close(fd);
    auto cas = PackCas::open(dir3);
    std::string h = cas->put("fresh start");
    std::string out;
    assert(cas->get(h, out) && out == "fresh start");
    printf("self-heal ok\n");
  }

  // a damaged main database, which LMDB reports from mdb_dbi_open with codes
  // that mean other things elsewhere: open() must wipe as well
  for (bool flags : {true, false}) {
    std::string dir6 = dir + (flags ? "/flags" : "/full");
    std::string h;
    {
      auto cas = PackCas::open(dir6);
      h = cas->put("hello");
      cas->sync();
    }
    int fd = open((dir6 + "/index/data.mdb").c_str(), O_RDWR);
    assert(fd >= 0);
    auto get = [&](uint64_t off, size_t len) {
      uint64_t val = 0;
      assert(pread(fd, &val, len, static_cast<off_t>(off)) == ssize_t(len));
      return val;
    };
    auto set = [&](uint64_t off, uint64_t val, size_t len) {
      assert(pwrite(fd, &val, len, static_cast<off_t>(off)) == ssize_t(len));
    };
    // LMDB's two meta pages hold the page size at 40, the main database's
    // flags at 92 and root page at 128, the transaction id at 144
    const uint64_t psize = get(40, 4);
    const uint64_t meta = get(psize + 144, 8) > get(144, 8) ? psize : 0;
    if (flags) {
      // flags that exclude named databases: MDB_INCOMPATIBLE
      set(meta + 92, 0xffff, 2);
    } else {
      // the root page claims to be full (its bounds are at 12 and 14) and
      // its second key (node offsets from 16, a key's size at 6) to be
      // larger than a page: MDB_PAGE_FULL
      const uint64_t root = get(meta + 128, 8) * psize;
      set(root + 14, get(root + 12, 2), 2);
      set(root + get(root + 18, 2) + 6, 0xfff0, 2);
    }
    close(fd);
    assert(!PackCas::open(dir6)->has(h));
  }
  printf("damaged main database ok\n");

  // an open that fails without corruption must leave the cache as it is and
  // say where it is
  {
    std::string dir4 = dir + "/keep";
    std::string h;
    {
      auto cas = PackCas::open(dir4);
      h = cas->put("kept");
      cas->sync();
    }
    // two free descriptors can remove the cache but cannot open it; with one,
    // it is LMDB's own open that fails, and its error names no path
    for (int spare : {2, 1}) {
      pid_t pid = fork();
      assert(pid >= 0);
      if (pid == 0) {
        int next = open(dir4.c_str(), O_RDONLY);
        close(next);
        struct rlimit lim {};
        if (next < 0 || getrlimit(RLIMIT_NOFILE, &lim) != 0)
          _exit(2);
        lim.rlim_cur = static_cast<rlim_t>(next + spare);
        if (setrlimit(RLIMIT_NOFILE, &lim) != 0)
          _exit(2);
        try {
          (void) PackCas::open(dir4);
        } catch (std::exception &err) {
          const std::string text = err.what();
          _exit(text.find(dir4) == std::string::npos ? 3 : 0);
        }
        _exit(1);
      }
      int st;
      assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
             WEXITSTATUS(st) == 0);
      std::string out;
      assert(PackCas::open(dir4)->get(h, out) && out == "kept");
    }
    printf("failed open keeps the cache ok\n");
  }

#ifdef __linux__
  // LMDB's corruption codes reset the cache, others do not; a version
  // mismatch names the remedy
  {
    std::string dir5 = dir + "/codes";
    for (int code : {MDB_INVALID, MDB_CORRUPTED, MDB_PAGE_NOTFOUND,
                     MDB_VERSION_MISMATCH, MDB_MAP_RESIZED, MDB_READERS_FULL}) {
      std::string h;
      {
        auto cas = PackCas::open(dir5);
        h = cas->put("kept");
        cas->sync();
      }
      dbi_open_result = code;
      bool threw = false;
      std::string text;
      try {
        (void) PackCas::open(dir5);
      } catch (std::exception &err) {
        threw = true;
        text = err.what();
      }
      const bool resets = code != MDB_VERSION_MISMATCH &&
                          code != MDB_MAP_RESIZED && code != MDB_READERS_FULL;
      assert(threw != resets);
      assert(code != MDB_VERSION_MISMATCH ||
             text.find("remove the cache directory") != std::string::npos);
      assert(PackCas::open(dir5)->has(h) != resets);
    }
    printf("lmdb codes ok\n");
  }
#endif
  return 0;
}
