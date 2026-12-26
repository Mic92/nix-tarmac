// per-directory store state, shared between the fetcher and the eval
// store. LMDB forbids opening the same environment twice in one
// process, so all users of a directory must go through get().
#ifndef NIX_TARMAC_CTX_HH
#define NIX_TARMAC_CTX_HH

#include "pack_cas.hpp"
#include "tree.hpp"

#include <nix/util/error.hh>
#include <nix/util/logging.hh>
#include <nix/util/users.hh>

#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

struct Ctx {
  std::mutex mutex; // single writer; reads are lock-free
  std::string dir;
  TreeStore store;

  explicit Ctx(std::string directory)
      : dir(std::move(directory)), store(PackCas::open(dir)) {
    collectGarbage();
  }

  // a failure must not fail the caller, whose own work is done
  void collectGarbage() {
    try {
      healing([&] { store.maybeGc(); });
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

  // Runs what reads or writes the store, and marks it if that finds damage.
  // What a collection took while root was being read is not damage.
  template <typename Func>
  auto healing(const std::string &root, Func func) -> decltype(func()) {
    try {
      return func();
    } catch (const CorruptError &err) {
      if (collected(root)) {
        throw nix::Error("garbage collection took this path out of the tarmac "
                         "cache; run the command again");
      }
      poison();
      throw nix::Error("tarmac cache is corrupt (%s); it resets on the next "
                       "run",
                       err.what());
    }
  }
  template <typename Func> auto healing(Func func) -> decltype(func()) {
    return healing("", func);
  }

  // a sweep keeps all of a tree or its root is gone
  auto collected(const std::string &root) -> bool {
    try {
      return !root.empty() && !store.hasTree(root);
    } catch (const CorruptError &) {
      return false;
    }
  }

  // not "tarmac": a plugin from before v3 resets that by removing it whole
  static auto defaultDir() -> std::string {
    return (nix::getCacheDir() / "tarmac-cache").string();
  }

  static auto get(const std::string &dir = defaultDir())
      -> std::shared_ptr<Ctx> {
    static std::mutex mutex;
    static std::vector<std::shared_ptr<Ctx>> instances;
    const std::scoped_lock lock(mutex);
    // canonical() needs the directory to exist
    std::filesystem::create_directories(dir);
    const auto real =
        (std::filesystem::canonical(dir) / kCacheVersion).string();
    // newest first: a store whose path names another directory or none is
    // skipped; where stat cannot say, a store keeps its own path
    for (auto it = instances.rbegin(); it != instances.rend(); ++it) {
      if ((*it)->store.cas().at(real).value_or((*it)->dir == real)) {
        return *it;
      }
    }
    return instances.emplace_back(std::make_shared<Ctx>(real));
  }
};

#endif
