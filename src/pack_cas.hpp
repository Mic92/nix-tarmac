#ifndef NIX_TARMAC_PACK_CAS_HPP
#define NIX_TARMAC_PACK_CAS_HPP

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

// The directory that a cache lives in, inside the one the user names. Bump it
// when IndexEntry, the pack encoding, the eval store's records or the locking
// changes: plugins since this layout keep to their own version's files. An
// older plugin's reset removes the directory the user names, this one in it.
constexpr const char *kCacheVersion = "v3";

auto blake3_hash(std::string_view data) -> std::string;

struct CorruptError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// LMDB index (BLAKE3 -> offset/length) plus an append-only packfile read
// through a shared mmap: lock-free reads from any process, writes batch
// under an flock. Blobs are LZ4-compressed when that shrinks them; hashes
// are over the raw content. compact() rewrites the pack as a new generation;
// readers remap, old mappings stay mapped until close.
// A reset moves the directory away and starts another. A handle opened before
// can still read the packs that it has mapped, but its writes throw.
class PackCas {
public:
  // waits for a running writer; resets a corrupt cache
  static auto open(const std::string &dir) -> std::unique_ptr<PackCas>;
  ~PackCas();
  // true only if stat proves dir's index to be the file this handle has
  // open; a failed stat proves nothing
  [[nodiscard]] auto at(const std::string &dir) const -> bool;

  PackCas(const PackCas &) = delete;
  PackCas(PackCas &&) = delete;
  auto operator=(const PackCas &) -> PackCas & = delete;
  auto operator=(PackCas &&) -> PackCas & = delete;

  [[nodiscard]] auto put(std::string_view data) -> std::string;
  [[nodiscard]] auto get(std::string_view hash, std::string &out) -> bool;
  // out points into the mmap (raw blobs) or into scratch (compressed)
  [[nodiscard]] auto get_view(std::string_view hash, std::string &scratch,
                              std::string_view &out) -> bool;
  [[nodiscard]] auto size(std::string_view hash, uint64_t &out) -> bool;
  [[nodiscard]] auto has(std::string_view hash) -> bool;
  // The first put() opens a batch, which holds the writer lock. batch()
  // commits what fill wrote, or drops it if fill or the commit throws.
  void batch(const std::function<void()> &fill);
  // Commits an open batch and flushes the index's meta page. Until that is
  // flushed, a system crash can undo the last commit.
  void sync();

  // the next open() resets the cache; throws if the mark cannot be made
  void poison();

  auto pack_size() -> uint64_t;
  using HashSet = std::unordered_set<std::string>;
  // Keeps only the blobs that mark returns, or changes nothing if it returns
  // nullopt or throws. mark runs in the batch that sweeps, so no other
  // process can store a root in between.
  void compact(const std::function<std::optional<HashSet>()> &mark);

  // separate dbi; writes join an open batch
  void meta_put(std::string_view key, std::string_view val);
  // Writes the records whose key is still there. One txn for all: outside a
  // batch, each txn is a flush.
  void meta_renew(const std::unordered_map<std::string, std::string> &records);
  [[nodiscard]] auto meta_get(std::string_view key, std::string &out) -> bool;
  void meta_del(std::string_view key);
  void meta_scan(
      std::string_view prefix,
      const std::function<bool(std::string_view, std::string_view)> &callback);

private:
  static auto open_once(const std::string &dir) -> std::unique_ptr<PackCas>;
  struct Impl;
  static void open_index(Impl &impl);
  explicit PackCas(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

#endif
