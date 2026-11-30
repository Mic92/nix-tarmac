// ingest_spooled(): the archive is written to a file that has no name
// before any of it is ingested. While it is written the caller's writer
// mutex is free; the ingest that follows takes the pack writer under
// that mutex, and gives the tree the same archive gives from a named
// file, a zip's symlinks included.
#include "test_tmp.hpp"
#include "tree.hpp"

#include <archive.h>
#include <archive_entry.h>
#include <sys/file.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <string>
#include <system_error>

namespace {

void check(bool ok, const char *what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what);
    std::abort();
  }
}

// whether another thread gets the mutex at once
auto free_now(std::mutex &mutex) -> bool {
  return std::async(std::launch::async, [&mutex] {
    const bool got = mutex.try_lock();
    if (got) {
      mutex.unlock();
    }
    return got;
  }).get();
}

std::mutex *watched = nullptr;
unsigned locks = 0;
unsigned locks_without_mutex = 0;

} // namespace

#ifdef __linux__
#include <sys/syscall.h>

// the pack writer's flock, which PackCas (linked in statically) calls
// here: counts the exclusive ones taken while `watched` is free
extern "C" __attribute__((visibility("default"))) int flock(int fd, int op) {
  if (watched != nullptr && (op & LOCK_EX) != 0) {
    locks++;
    if (free_now(*watched)) {
      locks_without_mutex++;
    }
  }
  return static_cast<int>(syscall(SYS_flock, fd, op));
}
#endif

namespace {

// a regular file, an executable and a symlink under top/
auto make_archive(bool zip) -> std::string {
  std::string buf(1 << 16, '\0');
  size_t used = 0;
  archive *a = archive_write_new();
  check((zip ? archive_write_set_format_zip(a)
             : archive_write_set_format_pax_restricted(a)) == ARCHIVE_OK,
        "archive format");
  check(archive_write_open_memory(a, buf.data(), buf.size(), &used) ==
            ARCHIVE_OK,
        "archive_write_open_memory");
  struct Member {
    const char *path;
    mode_t type;
    mode_t perm;
    const char *data;
  };
  for (const Member &m : {Member{"top/file", AE_IFREG, 0644, "data"},
                          Member{"top/tool", AE_IFREG, 0755, "#!/bin/sh\n"},
                          Member{"top/link", AE_IFLNK, 0777, "file"}}) {
    archive_entry *e = archive_entry_new();
    archive_entry_set_pathname(e, m.path);
    archive_entry_set_filetype(e, m.type);
    archive_entry_set_perm(e, m.perm);
    const size_t len = strlen(m.data);
    if (m.type == AE_IFLNK) {
      archive_entry_set_symlink(e, m.data);
    } else {
      archive_entry_set_size(e, static_cast<int64_t>(len));
    }
    check(archive_write_header(a, e) == ARCHIVE_OK, "archive_write_header");
    if (m.type != AE_IFLNK) {
      check(archive_write_data(a, m.data, len) == static_cast<ssize_t>(len),
            "archive_write_data");
    }
    archive_entry_free(e);
  }
  check(archive_write_close(a) == ARCHIVE_OK, "archive_write_close");
  archive_write_free(a);
  buf.resize(used);
  return buf;
}

void spooled(const std::string &base, bool zip) {
  const std::string dir = base + (zip ? "/zip" : "/tar");
  TreeStore store(PackCas::open(dir));
  const std::string bytes = make_archive(zip);
  std::mutex writer;
  bool filled = false;
  watched = &writer;
  const std::string root =
      ingest_spooled(store, dir, "the archive", writer, [&](int fd) {
        check(write(fd, bytes.data(), bytes.size()) ==
                  static_cast<ssize_t>(bytes.size()),
              "write");
        check(free_now(writer),
              "the writer mutex is held while the file is written");
        for (const auto &entry : std::filesystem::directory_iterator(dir)) {
          check(!entry.path().filename().string().starts_with("spool."),
                "the file has a name while it is written");
        }
        filled = true;
      }).root;
  watched = nullptr;
  check(filled, "the file was not written");
#ifdef __linux__
  check(locks > 0, "the ingest did not take the pack writer");
  check(locks_without_mutex == 0,
        "the ingest took the pack writer without the writer mutex");
#endif

  const std::string named = base + (zip ? "/named.zip" : "/named.tar");
  std::ofstream(named, std::ios::binary) << bytes;
  check(root == ingest_tarball_file(store, named).root,
        "not the tree the same archive gives from a named file");
  TreeWalker walker(store);
  TreeEntry entry;
  check(walker.lookup(root, "top/link", entry) && entry.type == 's',
        "top/link is not a symlink");
  check(walker.lookup(root, "top/tool", entry) && entry.type == 'x',
        "top/tool is not executable");

  bool reported = false;
  try {
    (void)ingest_spooled(store, dir + "/absent", "the archive", writer,
                         [](int) { check(false, "written without a file"); });
  } catch (const std::system_error &err) {
    reported =
        std::string(err.what()).starts_with("mkostemp " + dir + "/absent/");
  }
  check(reported, "a directory that is missing is not mkostemp's error");
}

} // namespace

int main() {
  const std::string base = make_test_dir("packcas-ingest-spooled-test");
  spooled(base, false);
  spooled(base, true);
  puts("ingest spooled test ok");
  return 0;
}
