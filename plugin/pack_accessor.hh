// SourceAccessor over a TreeStore root. Shared by the fetcher and the
// eval store.
#ifndef NIX_TARMAC_PACK_ACCESSOR_HH
#define NIX_TARMAC_PACK_ACCESSOR_HH

#include "ctx.hh"
#include "nix_compat.hh"
#include "tree.hpp"

#include <nix/util/canon-path.hh>
#include <nix/util/error.hh>
#include <nix/util/source-accessor.hh>

#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

inline auto tarmac_entry_type(char type) -> nix::SourceAccessor::Type {
  switch (type) {
  case 'd':
    return nix::SourceAccessor::tDirectory;
  case 's':
    return nix::SourceAccessor::tSymlink;
  default:
    return nix::SourceAccessor::tRegular;
  }
}

class PackAccessor : public nix::SourceAccessor {
public:
  PackAccessor(Ctx &ctx, std::string root)
      : ctx_(&ctx), root_(std::move(root)), walker_(ctx.store) {
    fingerprint = "tarmac:" + to_hex(root_);
  }

  TARMAC_ANCHOR_OVERRIDE

  void readFile(const nix::CanonPath &path, nix::Sink &sink,
                nix::fun<void(uint64_t)> sizeCallback) override {
    const auto entry = find(path);
    if (!entry || entry->type == 'd' || entry->type == 's') {
      throw nix::Error("path '%s' is not a regular file", path);
    }
    std::string scratch;
    std::string_view contents;
    ctx_->healing(root_, [&]() -> void {
      if (!ctx_->store.readBlobView(entry->id, scratch, contents)) {
        throw CorruptError("missing blob");
      }
    });
    sizeCallback(contents.size());
    sink(contents);
  }

  auto pathExists(const nix::CanonPath &path) -> bool override {
    return find(path).has_value();
  }

  auto maybeLstat(const nix::CanonPath &path) -> std::optional<Stat> override {
    const auto entry = find(path);
    if (!entry) {
      return std::nullopt;
    }
    Stat info;
    info.type = tarmac_entry_type(entry->type);
    if (info.type == tRegular) {
      info.isExecutable = entry->type == 'x';
      uint64_t size = 0;
      if (ctx_->healing(root_, [&]() -> bool {
            return ctx_->store.blobSize(entry->id, size);
          })) {
        info.fileSize = size;
      }
    }
    return info;
  }

  auto readDirectory(const nix::CanonPath &path) -> DirEntries override {
    const auto entry = find(path);
    if (!entry || entry->type != 'd') {
      throw nix::Error("path '%s' is not a directory", path);
    }
    DirEntries res;
    const auto children =
        ctx_->healing(root_, [&] { return ctx_->store.readTree(entry->id); });
    for (const auto &child : children) {
      res.emplace(nix_compat::toFilename(child.name),
                  tarmac_entry_type(child.type));
    }
    return res;
  }

  auto readLink(const nix::CanonPath &path) -> std::string override {
    const auto entry = find(path);
    if (!entry || entry->type != 's') {
      throw nix::Error("path '%s' is not a symlink", path);
    }
    return ctx_->healing(root_, [&]() -> std::string {
      return ctx_->store.readBlob(entry->id);
    });
  }

private:
  auto find(const nix::CanonPath &path) -> std::optional<TreeEntry> {
    return ctx_->healing(root_, [&]() -> std::optional<TreeEntry> {
      const std::scoped_lock lock(mutex_);
      TreeEntry entry;
      if (!walker_.lookup(root_, path.rel(), entry)) {
        return std::nullopt;
      }
      return entry;
    });
  }

  Ctx *ctx_;
  std::string root_;
  TreeWalker walker_;
  std::mutex mutex_; // TreeWalker cache is not thread-safe
};

#endif
