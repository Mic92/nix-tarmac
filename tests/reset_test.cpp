// A reset removes the cache directory, and the next open makes another at
// the same path with a lock file of its own. A process that still has the
// removed cache open holds the old lock, which excludes no writer of the
// new cache: it must not open, create or unlink a pack there.
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace {

// whether body returned true in a fresh process
template <typename Body> bool in_child(Body body) {
  const pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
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
    } catch (const std::system_error &) {
    }
  };
  stale_put("a1");
  assert(in_child([&] {
    store(*PackCas::open(dir), "b1");
    return true;
  }));
  stale_put("a2");
  assert(fresh_reads(dir, "b1"));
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

} // namespace

int main(int argc, char **argv) {
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-reset-test");
  unmapped_generation(dir + "/map");
  // the compaction creates pack.1, with O_TRUNC
  assert(compaction(dir + "/create", false, false, 1));
  // it unlinks pack.0 when it ends
  assert(compaction(dir + "/retire", true, false, 0));
  // and pack.1 when it fails
  assert(compaction(dir + "/fail", true, true, 1));
  printf("reset ok\n");
  return 0;
}
