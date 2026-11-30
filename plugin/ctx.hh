// per-directory store state, shared between the fetcher and the eval
// store. LMDB forbids opening the same environment twice in one
// process, so all users of a directory must go through get().
#ifndef NIX_TARMAC_CTX_HH
#define NIX_TARMAC_CTX_HH

#include "pack_cas.hpp"
#include "tree.hpp"

#include <nix/util/logging.hh>
#include <nix/util/users.hh>

#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>

struct Ctx {
  std::mutex mutex; // single writer; reads are lock-free
  TreeStore store;

  explicit Ctx(const std::string &dir) : store(PackCas::open(dir)) {
    collectGarbage();
  }

  // a failure must not fail the caller, whose own work is done
  void collectGarbage() {
    try {
      store.maybeGc();
    } catch (const std::exception &err) {
      nix::warn("nix-tarmac: garbage collection failed: %s", err.what());
    }
  }

  // likewise: the caller reports the corruption, or downloads again
  void poison() {
    try {
      store.cas().poison();
    } catch (const std::exception &err) {
      nix::warn("nix-tarmac: cannot mark the corrupt cache: %s", err.what());
    }
  }

  static auto defaultDir() -> std::string {
    return (nix::getCacheDir() / "tarmac").string();
  }

  static auto get(const std::string &dir = defaultDir())
      -> std::shared_ptr<Ctx> {
    static std::mutex mutex;
    static std::map<std::string, std::shared_ptr<Ctx>> instances;
    const std::scoped_lock lock(mutex);
    // canonical() needs the directory to exist
    std::filesystem::create_directories(dir);
    const auto key = (std::filesystem::canonical(dir) / kCacheVersion).string();
    auto &ctx = instances[key];
    if (!ctx) {
      ctx = std::make_shared<Ctx>(key);
    }
    return ctx;
  }
};

#endif
