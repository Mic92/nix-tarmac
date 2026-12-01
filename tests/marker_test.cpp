// A cache created on a system with a boot identity is of a kind of its own
// until a batch ended by sync() makes it an ordinary one, in that commit;
// an ordinary cache stays one. Without a boot identity a cache is created
// ordinary.
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <fcntl.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

const char *const kBootId = "/proc/sys/kernel/random/boot_id";
// open() of kBootId fails, as on a system without procfs
bool hide_boot = false;

auto has_boot() -> bool { return !hide_boot && access(kBootId, R_OK) == 0; }

auto format(PackCas &cas) -> std::string {
  std::string out;
  assert(cas.meta_get("format", out));
  return out;
}

void kind(const std::string &dir) {
  {
    auto cas = PackCas::open(dir);
    assert(format(*cas) == (has_boot() ? "2-eval-only" : "2"));
    (void)cas->put("fetched");
    cas->sync();
    assert(format(*cas) == "2");
  }
  assert(format(*PackCas::open(dir)) == "2");
}

} // namespace

#ifdef __linux__
// interposes PackCas's open(), under the name the headers give it here
extern "C" int open_large(const char *, int, ...) __asm__("open64");
extern "C" int open_large(const char *path, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const mode_t mode = (flags & O_CREAT) != 0 ? va_arg(args, mode_t) : 0;
  va_end(args);
  if (hide_boot && strcmp(path, kBootId) == 0) {
    errno = ENOENT;
    return -1;
  }
  return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags, mode));
}
#endif

int main(int argc, char **argv) {
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-marker-test");
  kind(dir + "/kind");
#ifdef __linux__
  hide_boot = true;
  kind(dir + "/unknown");
  hide_boot = false;
#endif
  printf("marker ok\n");
  return 0;
}
