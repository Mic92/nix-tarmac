// An ingest that is committed in pieces keeps its blobs when another
// process collects between a piece's commit and the ingest's root.

#include "pack_cas.hpp"
#include "test_tmp.hpp"
#include "tree.hpp"

#include <archive.h>
#include <archive_entry.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

extern char **environ; // NOLINT(readability-redundant-declaration)

namespace {

constexpr auto kTtl = std::chrono::hours(1);
// members of 4 MiB that do not compress: the 64th put brings a batch to
// the 256 MiB at which put() commits it
constexpr size_t kMember = 4 << 20;
constexpr unsigned kMembers = 64;
// no wait below rests on time; this ends a run whose event never comes
constexpr auto kBound = std::chrono::seconds(240);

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

// two hours old, in the store's stamp format
auto old_stamp() -> std::string {
  auto t = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          (std::chrono::system_clock::now() - std::chrono::hours(2))
              .time_since_epoch())
          .count());
  std::string stamp(8, '\0');
  for (int i = 7; i >= 0; i--, t >>= 8) {
    stamp[i] = static_cast<char>(t & 0xff);
  }
  return stamp;
}

void write_all(int fd, std::string_view data) {
  while (!data.empty()) {
    const ssize_t n = write(fd, data.data(), data.size());
    check(n > 0, "write");
    data.remove_prefix(static_cast<size_t>(n));
  }
}

// polls for an event; false when it has not come within the bound
auto within_bound(const std::function<bool()> &event) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + kBound;
  while (!event()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

// a tar of regular files: names[i] holds data(i)
auto make_tar(const std::vector<std::string> &names, size_t room,
              const std::function<std::string(size_t)> &data) -> std::string {
  std::string tar(room, '\0');
  size_t used = 0;
  archive *out = archive_write_new();
  archive_write_set_format_pax_restricted(out);
  check(archive_write_open_memory(out, tar.data(), tar.size(), &used) ==
            ARCHIVE_OK,
        "archive_write_open_memory");
  for (size_t i = 0; i < names.size(); i++) {
    const std::string bytes = data(i);
    archive_entry *entry = archive_entry_new();
    archive_entry_set_pathname(entry, names[i].c_str());
    archive_entry_set_filetype(entry, AE_IFREG);
    archive_entry_set_perm(entry, 0644);
    archive_entry_set_size(entry, static_cast<int64_t>(bytes.size()));
    check(archive_write_header(out, entry) == ARCHIVE_OK, "write header");
    check(archive_write_data(out, bytes.data(), bytes.size()) ==
              static_cast<ssize_t>(bytes.size()),
          "write data");
    archive_entry_free(entry);
  }
  check(archive_write_close(out) == ARCHIVE_OK, "archive_write_close");
  archive_write_free(out);
  tar.resize(used);
  return tar;
}

// the roots a store holds, as "<trees> <blobs>"
auto roots(TreeStore &store) -> std::string {
  std::string out;
  for (const char *kind : {"R", "B"}) {
    size_t count = 0;
    store.cas().meta_scan(kind,
                          [&](std::string_view, std::string_view) -> bool {
                            count++;
                            return true;
                          });
    out += (out.empty() ? "" : " ") + std::to_string(count);
  }
  return out;
}

// another process: a collection that finds an expired root, so it sweeps
auto child_gc(const std::string &dir) -> int {
  TreeStore store(PackCas::open(dir), kTtl, TreeStore::Duration(0));
  store.maybeGc();
  return 0;
}

void piece_keeps_its_blobs(const std::string &self_path,
                           const std::string &dir) {
  TreeStore store(PackCas::open(dir));
  const std::string expired = store.putBlob("a root that has expired");
  store.cas().meta_put("B" + expired, old_stamp());
  store.sync();

  // the first member sits in a subdirectory; a small one follows the 64
  std::vector<std::string> names{"d/m0"};
  for (unsigned i = 1; i <= kMembers; i++) {
    names.push_back("m" + std::to_string(i));
  }
  const std::string tar = make_tar(
      names, names.size() * (kMember + 4096), [](size_t i) -> std::string {
        return random_bytes(i < kMembers ? kMember : 1000, i);
      });
  const std::string last_blob =
      blake3_hash(random_bytes(kMember, kMembers - 1));
  const std::string tail = random_bytes(1000, kMembers);
  // the input stalls inside the small member's data: the 64 are whole,
  // the archive is not
  const size_t at = tar.rfind(tail);
  check(at != std::string::npos && at > kMembers * kMember, "the split");
  const size_t split = at + tail.size() / 2;

  std::array<int, 2> fds{};
  check(pipe(fds.data()) == 0, "pipe");
  std::atomic<bool> release{false};
  std::atomic<bool> written{false};
  std::thread writer([&] {
    write_all(fds[1], std::string_view(tar).substr(0, split));
    while (!release) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    write_all(fds[1], std::string_view(tar).substr(split));
    close(fds[1]);
    written = true;
  });
  std::string root;
  std::string error;
  std::atomic<bool> ended{false};
  std::thread ingest([&] {
    try {
      archive *arc = archive_read_new();
      archive_read_support_format_all(arc);
      if (archive_read_open_fd(arc, fds[0], 10240) != ARCHIVE_OK) {
        throw std::runtime_error("archive_read_open_fd");
      }
      root = ingest_archive(store, arc).root;
    } catch (const std::exception &err) {
      error = err.what();
    }
    ended = true;
  });
  // the 64th member is committed: a read from this thread sees it. The
  // input has stalled, so the ingest has no root yet.
  const bool committed = within_bound(
      [&] -> bool { return ended || store.cas().has(last_blob); });
  check(!ended, "the ingest ended before its input did: " + error);

  // the other process must get the writer while the input is stalled
  bool collected = false;
  int status = 0;
  if (committed) {
    std::string self = self_path;
    std::string flag = "--gc";
    std::string arg = dir;
    std::array<char *, 4> argv{self.data(), flag.data(), arg.data(), nullptr};
    pid_t pid = 0;
    check(posix_spawn(&pid, self.c_str(), nullptr, nullptr, argv.data(),
                      environ) == 0,
          "posix_spawn");
    collected = within_bound(
        [&] -> bool { return waitpid(pid, &status, WNOHANG) == pid; });
    if (!collected) {
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
    }
  }

  release = true;
  check(within_bound([&] -> bool { return ended && written; }),
        "the ingest did not end with its input");
  writer.join();
  ingest.join();
  close(fds[0]);
  check(committed, "the 64th member was not committed while the input was "
                   "stalled");
  check(collected, "the collecting process did not end while the input was "
                   "stalled");
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "the collecting process failed");
  check(error.empty(), "the ingest failed: " + error);
  check(!store.cas().has(expired), "the other process did not collect");
  size_t files = 0;
  std::vector<std::string> trees{root};
  for (size_t pos = 0; pos < trees.size(); pos++) {
    for (const auto &entry : store.readTree(trees[pos])) {
      if (entry.type == 'd') {
        trees.push_back(entry.id);
        continue;
      }
      files++;
      check(store.cas().has(entry.id),
            entry.name + " is gone: another process's collection dropped a "
                         "blob the ingest had committed and not yet rooted");
    }
  }
  check(files == kMembers + 1, "the tree's files");
  // the piece left its tree and its last blob; the other tree is the root
  check(roots(store) == "2 1", "roots after one piece: " + roots(store));
}

// A batch that reaches the size while the finished tree is written is
// committed as it is: the tree in memory is spent by then, and nothing of
// it is registered.
void last_write_roots_nothing(const std::string &dir) {
  TreeStore store(PackCas::open(dir));
  for (unsigned i = 0; i < kMembers; i++) {
    store.putBlob(random_bytes(kMember - (i + 1 == kMembers ? 8 : 0), i));
  }
  const std::string tar = make_tar(
      {"f"}, 1 << 16, [](size_t) -> std::string { return "x"; });
  archive *arc = archive_read_new();
  archive_read_support_format_all(arc);
  check(archive_read_open_memory(arc, tar.data(), tar.size()) == ARCHIVE_OK,
        "archive_read_open_memory");
  ingest_archive(store, arc);
  check(roots(store) == "1 0", "roots after the last write: " + roots(store));
}

} // namespace

int main(int argc, char **argv) {
  if (argc == 3 && std::strcmp(argv[1], "--gc") == 0) {
    return child_gc(argv[2]);
  }
  const std::string base = make_test_dir("packcas-ingest-root-test");
  piece_keeps_its_blobs(argv[0], base + "/piece");
  last_write_roots_nothing(base + "/last");
  printf("ingest root test ok\n");
  return 0;
}
