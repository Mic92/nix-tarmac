// a program exec'd while a cache is open inherits none of the cache's fds
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <sys/wait.h>

namespace {

// the exec'd child: names each of its fds that points below root
int held_fds(const std::string &root) {
  int held = 0;
  DIR *fds = opendir("/proc/self/fd");
  assert(fds != nullptr);
  while (const dirent *entry = readdir(fds)) {
    std::error_code ec;
    const std::string target =
        std::filesystem::read_symlink(
            std::string("/proc/self/fd/") + entry->d_name, ec)
            .string();
    if (!ec && target.starts_with(root)) {
      fprintf(stderr, "inherited fd %s -> %s\n", entry->d_name, target.c_str());
      held++;
    }
  }
  closedir(fds);
  return held;
}

// execs this test with --held-fds; returns how many fds the child held
int exec_probe(const std::string &root) {
  const pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    execl("/proc/self/exe", "cloexec_test", "--held-fds", root.c_str(),
          static_cast<char *>(nullptr));
    _exit(127);
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status));
  return WEXITSTATUS(status);
}

} // namespace
#endif

int main(int argc, char **argv) {
#ifdef __linux__
  if (argc == 3 && strcmp(argv[1], "--held-fds") == 0) {
    return held_fds(argv[2]);
  }
  const std::string dir =
      std::filesystem::canonical(make_test_dir("packcas-cloexec-test")).string();

  // control: the probe sees an fd that an exec passes on
  const int control = open((dir + "/control").c_str(), O_RDWR | O_CREAT, 0600);
  assert(control >= 0);
  assert(exec_probe(dir) == 1);
  close(control);

  auto cas = PackCas::open(dir + "/cache");
  assert(exec_probe(dir) == 0); // the index, the pack, the lock file
  (void)cas->put("blob");
  assert(exec_probe(dir) == 0); // a batch is open
  bool probed = false;
  cas->compact([&](std::string_view) {
    probed = exec_probe(dir) == 0; // the new pack is open
    return true;
  });
  assert(probed);
  assert(exec_probe(dir) == 0); // the compacted pack is mapped
  printf("cloexec ok\n");
#else
  (void)argc;
  (void)argv;
#endif
  return 0;
}
