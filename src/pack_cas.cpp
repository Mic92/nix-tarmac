#include "pack_cas.hpp"

#include <blake3.h>
#include <dirent.h>
#include <fcntl.h>
#include <lmdb.h>
#include <lz4.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <syslog.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

auto blake3_hash(std::string_view data) -> std::string {
  blake3_hasher hasher;
  blake3_hasher_init(&hasher);
  blake3_hasher_update(&hasher, data.data(), data.size());
  std::array<uint8_t, BLAKE3_OUT_LEN> digest{};
  blake3_hasher_finalize(&hasher, digest.data(), digest.size());
  return {digest.begin(), digest.end()};
}

namespace {

auto data_sync(int fd) -> int {
#ifdef __APPLE__
  return fcntl(fd, F_BARRIERFSYNC);
#else
  return fdatasync(fd);
#endif
}

constexpr size_t kMapSize = 1UL << 40;
constexpr size_t kIndexMapSize = 32UL << 30;
constexpr uint64_t kAutoSyncBytes = 256UL << 20;
constexpr size_t kCompactChunk = 4UL << 20;
constexpr size_t kHashLen = 32;
constexpr unsigned kNumDbs = 2;
constexpr mode_t kFileMode = 0644;
constexpr mode_t kDirMode = 0755;
constexpr auto kLockTimeout = std::chrono::minutes(10);
constexpr auto kLockPoll = std::chrono::milliseconds(50);
// a compaction can retire a generation between index lookup and mapping
constexpr int kMaxGenerationRetries = 8;
constexpr size_t kMinCompressSize = 64;
// the most of a poison's reason a reset reads and reports; not measured
constexpr size_t kPoisonReasonMax = 4096;
constexpr std::string_view kPackPrefix = "pack.";
// mismatch wipes the cache; bump when IndexEntry or the pack encoding changes
constexpr std::string_view kFormat = "2";

[[noreturn]] void sys_err(const std::string &what) {
  throw std::system_error(errno, std::generic_category(), what);
}

void mdb_check(int res, const char *what) {
  // lmdb.h: the index is damaged, or in a format this LMDB does not read
  if (res == MDB_INVALID || res == MDB_CORRUPTED || res == MDB_PAGE_NOTFOUND ||
      res == MDB_VERSION_MISMATCH) {
    throw CorruptError(std::string(what) + ": " + mdb_strerror(res));
  }
  if (res != MDB_SUCCESS) {
    throw std::runtime_error(std::string(what) + ": " + mdb_strerror(res));
  }
}

struct IndexEntry {
  uint64_t off;
  uint64_t len;
  uint64_t raw_len; // == len means stored raw

  [[nodiscard]] auto compressed() const -> bool { return raw_len != len; }
};
static_assert(sizeof(IndexEntry) == 3 * sizeof(uint64_t));

auto decode_entry(const MDB_val &val) -> IndexEntry {
  if (val.mv_size != sizeof(IndexEntry)) {
    throw CorruptError("corrupt index entry");
  }
  IndexEntry entry{};
  memcpy(&entry, val.mv_data, sizeof(entry));
  if (entry.off + entry.len < entry.off) {
    throw CorruptError("pack index out of bounds");
  }
  return entry;
}

void decompress(std::string_view stored, uint64_t raw_len, std::string &out) {
  if (raw_len > static_cast<uint64_t>(LZ4_MAX_INPUT_SIZE) ||
      stored.size() > static_cast<size_t>(INT32_MAX)) {
    throw CorruptError("corrupt index entry: blob too large");
  }
  out.resize(raw_len);
  const int produced = LZ4_decompress_safe(stored.data(), out.data(),
                                           static_cast<int>(stored.size()),
                                           static_cast<int>(raw_len));
  if (produced < 0 || std::cmp_not_equal(produced, raw_len)) {
    throw CorruptError("corrupt compressed blob");
  }
}

// aborts the txn unless it is the caller-owned write txn
class ReadTxn {
public:
  ReadTxn(MDB_env *env, MDB_txn *wtxn) : owned_(wtxn == nullptr), txn_(wtxn) {
    if (owned_) {
      mdb_check(mdb_txn_begin(env, nullptr, MDB_RDONLY, &txn_), "txn_begin");
    }
  }
  ~ReadTxn() {
    if (owned_) {
      mdb_txn_abort(txn_);
    }
  }
  ReadTxn(const ReadTxn &) = delete;
  ReadTxn(ReadTxn &&) = delete;
  auto operator=(const ReadTxn &) -> ReadTxn & = delete;
  auto operator=(ReadTxn &&) -> ReadTxn & = delete;
  [[nodiscard]] auto get() const -> MDB_txn * { return txn_; }

private:
  bool owned_;
  MDB_txn *txn_;
};

// commits or aborts an owned write txn; joins an open batch txn instead
class WriteTxn {
public:
  WriteTxn(MDB_env *env, MDB_txn *wtxn) : owned_(wtxn == nullptr), txn_(wtxn) {
    if (owned_) {
      mdb_check(mdb_txn_begin(env, nullptr, 0, &txn_), "txn_begin");
    }
  }
  ~WriteTxn() {
    if (owned_ && txn_ != nullptr) {
      mdb_txn_abort(txn_);
    }
  }
  WriteTxn(const WriteTxn &) = delete;
  WriteTxn(WriteTxn &&) = delete;
  auto operator=(const WriteTxn &) -> WriteTxn & = delete;
  auto operator=(WriteTxn &&) -> WriteTxn & = delete;
  [[nodiscard]] auto get() const -> MDB_txn * { return txn_; }
  // LMDB's result: a caller checks it with Impl::check_flush
  [[nodiscard]] auto commit() -> int {
    if (owned_) {
      MDB_txn *txn = txn_;
      txn_ = nullptr;
      return mdb_txn_commit(txn);
    }
    return MDB_SUCCESS;
  }

private:
  bool owned_;
  MDB_txn *txn_;
};

} // namespace

namespace pack_cas_detail {

struct Mapping {
  char *base = static_cast<char *>(MAP_FAILED);
  int pack_fd = -1;
  uint64_t gen = 0;
  std::atomic<uint64_t> size{0};

  Mapping() = default;
  Mapping(const Mapping &) = delete;
  Mapping(Mapping &&) = delete;
  auto operator=(const Mapping &) -> Mapping & = delete;
  auto operator=(Mapping &&) -> Mapping & = delete;
  ~Mapping() {
    if (base != MAP_FAILED) {
      munmap(base, kMapSize);
    }
    if (pack_fd >= 0) {
      close(pack_fd);
    }
  }

  // bytes known to be committed; refreshes from the file once if needed
  auto view(uint64_t off, uint64_t len) -> std::string_view {
    if (off + len > kMapSize) {
      throw CorruptError("pack index out of bounds");
    }
    uint64_t known = size;
    if (off + len > known) {
      struct stat info{};
      if (fstat(pack_fd, &info) < 0) {
        sys_err("fstat pack");
      }
      known = static_cast<uint64_t>(info.st_size);
      size = known;
      if (off + len > known) {
        throw CorruptError("pack index out of bounds");
      }
    }
    return std::string_view(base, known).substr(off, len);
  }

  [[nodiscard]] auto file_size() const -> uint64_t {
    struct stat info{};
    if (fstat(pack_fd, &info) < 0) {
      sys_err("fstat pack");
    }
    return static_cast<uint64_t>(info.st_size);
  }
};

} // namespace pack_cas_detail

namespace {

using pack_cas_detail::Mapping;

void write_all(int out_fd, std::string_view data) {
  while (!data.empty()) {
    const ssize_t written = write(out_fd, data.data(), data.size());
    if (written < 0) {
      sys_err("write pack");
    }
    data.remove_prefix(static_cast<size_t>(written));
  }
}

void pwrite_all(int out_fd, std::string_view data, uint64_t off) {
  while (!data.empty()) {
    const ssize_t written =
        pwrite(out_fd, data.data(), data.size(), static_cast<off_t>(off));
    if (written < 0) {
      sys_err("pwrite pack");
    }
    data.remove_prefix(static_cast<size_t>(written));
    off += static_cast<uint64_t>(written);
  }
}

void pread_all(int in_fd, std::span<char> dst, uint64_t off) {
  while (!dst.empty()) {
    const ssize_t got =
        pread(in_fd, dst.data(), dst.size(), static_cast<off_t>(off));
    if (got < 0) {
      sys_err("pread pack");
    }
    if (got == 0) {
      throw CorruptError("pack truncated");
    }
    dst = dst.subspan(static_cast<size_t>(got));
    off += static_cast<uint64_t>(got);
  }
}

// LMDB takes non-const pointers even for reads
auto to_val(std::string_view str) -> MDB_val {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
  return {str.size(), const_cast<char *>(str.data())};
}

auto to_view(const MDB_val &val) -> std::string_view {
  return {static_cast<const char *>(val.mv_data), val.mv_size};
}

auto open_file(const std::string &path, int flags) -> int {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) is variadic
  return ::open(path.c_str(), flags, kFileMode);
}

auto open_at(int dir_fd, const std::string &name, int flags) -> int {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat(2) is variadic
  return ::openat(dir_fd, name.c_str(), flags, kFileMode);
}

// whether path still names the directory that dir_fd has open
auto names_dir(const std::string &path, int dir_fd) -> bool {
  struct stat named {};
  if (stat(path.c_str(), &named) != 0) {
    return false;
  }
  const auto is_named = [&named](int fd) {
    struct stat held {};
    return fstat(fd, &held) == 0 && held.st_dev == named.st_dev &&
           held.st_ino == named.st_ino;
  };
  if (is_named(dir_fd)) {
    return true;
  }
  // A difference is believed only if a descriptor of what the path names
  // now shows none. Where a descriptor and its path never agree, every
  // attempt would look replaced and open() would go round for ever.
  const int now = open_file(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  const bool believed = now >= 0 && is_named(now);
  if (now >= 0) {
    close(now);
  }
  return !believed;
}

} // namespace

struct PackCas::Impl {
  std::string dir;
  // The directory open() opened; the packs are named
  // through it. After a reset dir names another cache, whose writers this
  // handle's flock does not exclude, while a removed directory has no names
  // left to open or unlink.
  int dir_fd = -1;
  MDB_env *env = nullptr;
  MDB_dbi blobs{};
  MDB_dbi meta{};
  int lock_fd = -1;
  // the last thing lock_writer() did was fail to get the lock
  mutable bool lock_denied = false;

  std::mutex map_mu;
  std::shared_ptr<Mapping> cur;
  std::vector<std::shared_ptr<Mapping>> retired;

  // writer state, valid while the flock is held. LMDB txns are bound
  // to one thread, so only the opener may join the batch.
  MDB_txn *wtxn = nullptr;
  std::thread::id writer_thread;

  [[nodiscard]] auto batch_txn() const -> MDB_txn * {
    return (wtxn != nullptr && writer_thread == std::this_thread::get_id())
               ? wtxn
               : nullptr;
  }
  uint64_t committed_end = 0; // pack size covered by committed index
  uint64_t end = 0;           // pack size including current batch
  uint64_t batch_bytes = 0;
  // the batch was open when an ingest began: it is that caller's, and a
  // failed pack flush leaves it open
  bool callers_batch = false;
  // a flush of the index failed: this handle takes no further write
  std::atomic<bool> flush_failed{false};

  std::string compress_buf;

  Impl() = default;
  Impl(const Impl &) = delete;
  Impl(Impl &&) = delete;
  auto operator=(const Impl &) -> Impl & = delete;
  auto operator=(Impl &&) -> Impl & = delete;
  ~Impl() {
    if (wtxn != nullptr) {
      abort_batch();
    }
    retired.clear();
    cur.reset();
    if (lock_fd >= 0) {
      close(lock_fd);
    }
    if (dir_fd >= 0) {
      close(dir_fd);
    }
    if (env != nullptr) {
      mdb_env_close(env);
    }
  }

  [[nodiscard]] static auto pack_name(uint64_t gen) -> std::string {
    return std::string(kPackPrefix) + std::to_string(gen);
  }

  [[nodiscard]] auto pack_path(uint64_t gen) const -> std::string {
    return dir + "/" + pack_name(gen);
  }

  [[nodiscard]] auto read_gen(MDB_txn *txn) const -> uint64_t {
    MDB_val key = to_val("gen");
    MDB_val val;
    const int res = mdb_get(txn, meta, &key, &val);
    if (res == MDB_NOTFOUND) {
      return 0;
    }
    mdb_check(res, "mdb_get gen");
    uint64_t gen = 0;
    if (val.mv_size != sizeof(gen)) {
      throw CorruptError("corrupt generation record");
    }
    memcpy(&gen, val.mv_data, sizeof(gen));
    return gen;
  }

  void write_gen(MDB_txn *txn, uint64_t gen) const {
    MDB_val key = to_val("gen");
    MDB_val val{sizeof(gen), &gen};
    mdb_check(mdb_put(txn, meta, &key, &val, 0), "mdb_put gen");
  }

  [[nodiscard]] auto map_pack(uint64_t gen, bool create) const
      -> std::shared_ptr<Mapping> {
    auto mapping = std::make_shared<Mapping>();
    mapping->gen = gen;
    const int flags = O_RDWR | O_CLOEXEC | (create ? O_CREAT : 0);
    mapping->pack_fd = open_at(dir_fd, pack_name(gen), flags);
    if (mapping->pack_fd < 0) {
      if (!create && errno == ENOENT) {
        return nullptr;
      }
      sys_err("open " + pack_path(gen));
    }
    mapping->size = mapping->file_size();
    void *base =
        mmap(nullptr, kMapSize, PROT_READ, MAP_SHARED, mapping->pack_fd, 0);
    if (base == MAP_FAILED) {
      sys_err("mmap pack");
    }
    mapping->base = static_cast<char *>(base);
    return mapping;
  }

  // never unmaps: in-flight views into old generations must stay valid
  auto mapping_for(uint64_t gen, bool create) -> std::shared_ptr<Mapping> {
    const std::scoped_lock lock(map_mu);
    if (cur && cur->gen == gen) {
      return cur;
    }
    for (auto &old : retired) {
      if (old->gen == gen) {
        return old;
      }
    }
    auto mapping = map_pack(gen, create);
    if (!mapping) {
      return nullptr;
    }
    if (!cur || gen > cur->gen) {
      if (cur) {
        retired.push_back(cur);
      }
      cur = mapping;
    } else {
      retired.push_back(mapping);
    }
    return mapping;
  }

  auto current() -> std::shared_ptr<Mapping> {
    const std::scoped_lock lock(map_mu);
    return cur;
  }

  void lock_writer() const {
    (void)lock_writer([] { return false; });
  }

  // false, without the lock, once done() says there is no more need of it.
  // The lock is the writer's, or the one on another descriptor of the handle.
  template <typename Done>
  auto lock_writer(Done done, const int Impl::*fd = &Impl::lock_fd) const
      -> bool {
    for (std::chrono::milliseconds waited{0};; waited += kLockPoll) {
      lock_denied = false;
      if (done()) {
        return false;
      }
      if (flock(this->*fd, LOCK_EX | LOCK_NB) == 0) {
        return true;
      }
      lock_denied = true;
      if (errno != EWOULDBLOCK) {
        sys_err("flock");
      }
      if (waited >= kLockTimeout) {
        throw std::runtime_error("timed out waiting for the pack writer "
                                 "lock; is another process stuck?");
      }
      std::this_thread::sleep_for(kLockPoll);
    }
  }

  void unlock_writer() const { flock(lock_fd, LOCK_UN); }

  void begin_batch() {
    lock_writer();
    try {
      mdb_check(mdb_txn_begin(env, nullptr, 0, &wtxn), "txn_begin");
      writer_thread = std::this_thread::get_id();
      auto mapping = mapping_for(read_gen(wtxn), true);
      end = committed_end = mapping->file_size();
      mapping->size = end;
      batch_bytes = 0;
      callers_batch = false;
    } catch (...) {
      if (wtxn != nullptr) {
        mdb_txn_abort(wtxn);
        wtxn = nullptr;
      }
      unlock_writer();
      throw;
    }
  }

  // On a failure the flock is released, and the batch is discarded
  // unless its index commit was already done (a failed flush). Only a
  // failed pack flush of an ingest's caller's batch ends nothing.
  void commit_batch() {
    auto mapping = current();
    if (data_sync(mapping->pack_fd) < 0) {
      const int err = errno;
      if (!callers_batch) {
        abort_batch();
      }
      errno = err;
      sys_err("fdatasync pack");
    }
    const int res = mdb_txn_commit(wtxn);
    wtxn = nullptr; // freed by LMDB, committed or not
    if (res != MDB_SUCCESS) {
      abort_batch();
      check_flush(res, "txn_commit");
    }
    committed_end = end;
    mapping->size = end;
    const int synced = mdb_env_sync(env, 1);
    unlock_writer();
    check_flush(synced, "env_sync");
  }

  // The result of a commit or of mdb_env_sync. A positive one is taken as
  // a failed flush of the index: the cache is marked, this handle takes no
  // further write, and the next open resets the cache. A commit flushes
  // too (lmdb.h, on MDB_NOMETASYNC). LMDB's own codes are negative and
  // change nothing here. No list of errno values is kept: ENOMEM and EINTR
  // are answered as EIO is. Where a call of the mark fails too the handle
  // still refuses, and the error says both failures.
  void check_flush(int res, const char *what) {
    if (res > 0) {
      flush_failed = true;
      std::string both = std::string(what) + ": " + mdb_strerror(res);
      if (const int err = poison(both); err != 0) {
        both += "; the mark for a reset was not created and flushed: ";
        both += strerror(err);
        throw std::runtime_error(both);
      }
    }
    mdb_check(res, what);
  }

  // A batch that this thread began while another thread's commit was
  // failing is dropped here, so that the refusal leaves the writer free.
  void check_writable() {
    if (flush_failed) {
      if (batch_txn() != nullptr) {
        abort_batch();
      }
      throw std::runtime_error("a flush of the cache's index failed: this "
                               "handle takes no more writes");
    }
  }

  void abort_batch() {
    if (wtxn != nullptr) {
      mdb_txn_abort(wtxn);
      wtxn = nullptr;
    }
    // drop appended-but-uncommitted bytes; we still hold the flock
    auto mapping = current();
    if (ftruncate(mapping->pack_fd, static_cast<off_t>(committed_end)) == 0) {
      end = committed_end;
    }
    mapping->size = end;
    unlock_writer();
  }

  auto lookup(std::string_view hash, IndexEntry &entry, uint64_t *gen_out) const
      -> bool {
    if (hash.size() != kHashLen) {
      throw std::invalid_argument("bad hash length");
    }
    const ReadTxn txn(env, batch_txn());
    if (gen_out != nullptr) {
      *gen_out = read_gen(txn.get());
    }
    MDB_val key = to_val(hash);
    MDB_val val;
    const int res = mdb_get(txn.get(), blobs, &key, &val);
    if (res == MDB_NOTFOUND) {
      return false;
    }
    mdb_check(res, "mdb_get");
    entry = decode_entry(val);
    return true;
  }

  // entry and its mapping from a consistent generation
  auto locate(std::string_view hash, IndexEntry &entry,
              std::shared_ptr<Mapping> &mapping) -> bool {
    for (int attempt = 0; attempt < kMaxGenerationRetries; attempt++) {
      uint64_t gen = 0;
      if (!lookup(hash, entry, &gen)) {
        return false;
      }
      mapping = mapping_for(gen, wtxn != nullptr);
      if (mapping) {
        return true;
      }
    }
    throw std::runtime_error("pack generation churn");
  }

  void check_format(MDB_txn *txn) const {
    MDB_val key = to_val("format");
    MDB_val val;
    const int res = mdb_get(txn, meta, &key, &val);
    if (res == MDB_SUCCESS) {
      if (to_view(val) != kFormat) {
        throw CorruptError("unsupported cache format");
      }
      return;
    }
    if (res != MDB_NOTFOUND) {
      mdb_check(res, "mdb_get format");
    }
    MDB_stat stats;
    mdb_check(mdb_stat(txn, blobs, &stats), "mdb_stat");
    if (stats.ms_entries != 0) {
      throw CorruptError("cache predates format versioning");
    }
    val = to_val(kFormat);
    mdb_check(mdb_put(txn, meta, &key, &val, 0), "mdb_put format");
  }

  // only safe with the writer lock. Lists and unlinks through the
  // descriptor, as the packs are opened: after a reset dir names another
  // cache, whose live pack may have another number.
  void cleanup_orphans(uint64_t live_gen) const {
    DIR *entries =
        fdopendir(open_at(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (entries == nullptr) {
      return;
    }
    while (const dirent *entry = readdir(entries)) {
      const std::string_view name = entry->d_name;
      if (!name.starts_with(kPackPrefix)) {
        continue;
      }
      const auto num = std::string_view(name).substr(kPackPrefix.size());
      uint64_t gen = 0;
      const char *num_end = std::to_address(num.end());
      auto [last, err] =
          std::from_chars(std::to_address(num.begin()), num_end, gen);
      if (err != std::errc{} || last != num_end) {
        continue;
      }
      if (gen != live_gen) {
        unlinkat(dir_fd, entry->d_name, 0);
      }
    }
    closedir(entries);
  }

  // The file's name is the mark. Each call writes `why` and a newline at
  // its start in one write, so its first line is the last call's reason,
  // which the reset reports. It is created through the descriptor, so a
  // handle of a cache that a reset removed cannot mark the new one, and
  // the file and then the directory are flushed, as fsync(2) asks for a
  // new name. Returns 0, or the errno of one of the four calls that
  // failed, which also goes to the system log unless it is a removed
  // cache's ENOENT.
  [[nodiscard]] auto poison(std::string_view why) const noexcept -> int {
    const auto said = [this](int err) {
      if (err != 0) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): it is variadic
        syslog(LOG_WARNING, "nix-tarmac: poisoning the cache %s failed: %s",
               dir.c_str(), strerror(err));
      }
      return err;
    };
    const int fd = open_at(dir_fd, "poison", O_WRONLY | O_CREAT | O_CLOEXEC);
    if (fd < 0) {
      // ENOENT: a reset removed this handle's cache, and nothing is left
      // to mark
      return errno == ENOENT ? ENOENT : said(errno);
    }
    char newline = '\n';
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): writev reads it
    const std::array<iovec, 2> line{{{const_cast<char *>(why.data()),
                                      why.size()},
                                     {&newline, 1}}};
    const int wrote = writev(fd, line.data(), line.size()) < 0 ? errno : 0;
    const int file = fsync(fd) < 0 ? errno : wrote;
    close(fd);
    const int name = fsync(dir_fd) < 0 ? errno : 0;
    return said(file != 0 ? file : name);
  }
};

PackCas::PackCas(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

PackCas::~PackCas() = default;

auto PackCas::open(const std::string &dir) -> std::unique_ptr<PackCas> {
  for (bool reset = false;;) {
    auto impl = std::make_unique<Impl>();
    try {
      open_once(dir, impl.get());
    } catch (const std::exception &failure) {
      // Another process's reset removed the directory this attempt had
      // opened, so its pack was not found there. The path may name that
      // process's new cache by now, and the failure says nothing about it:
      // open again and remove nothing. While the descriptor is open, no new
      // directory gets the old one's inode number.
      if (impl->dir_fd >= 0 && !names_dir(dir, impl->dir_fd)) {
        continue;
      }
      // A wait for the writer lock that failed says nothing about the cache
      // either, which is the lock's holder's to write: remove nothing.
      if (reset || impl->lock_denied) {
        throw;
      }
      if (dynamic_cast<const CorruptError *>(&failure) == nullptr) {
        // any other failure says nothing about the cache's content: the cache
        // stays, and the error says where it is
        throw std::runtime_error("cache " + dir + ": " + failure.what());
      }
      // Openers that found this directory's index damaged take turns on a
      // lock of the directory, which no writer takes. The first takes the
      // name from it with one rename and removes it under a name that no
      // open() uses, after what a reset that was killed left there; the
      // others find that the path names it no more, and open what is there.
      // The lock goes with the attempt's descriptor; a wait for it ends as a
      // wait for the writer lock ends, and its error is thrown. Where the
      // directory cannot be locked or renamed, as under a parent that is not
      // writable, the cache is emptied in place.
      const auto gone = [&] { return !names_dir(dir, impl->dir_fd); };
      bool locked = false;
      try {
        if (!impl->lock_writer(gone, &Impl::dir_fd) || gone()) {
          continue;
        }
        locked = true;
      } catch (const std::system_error &) {
      }
      reset = true;
      // the cache is lost: say why, on stderr and in the system log
      const std::string line =
          "nix-tarmac: resetting the cache " + dir + ": " + failure.what();
      std::fputs((line + "\n").c_str(), stderr);
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): it is variadic
      syslog(LOG_WARNING, "%s", line.c_str());
      const std::string aside = dir + ".reset";
      std::error_code err;
      std::filesystem::remove_all(aside, err);
      const bool moved = locked && rename(dir.c_str(), aside.c_str()) == 0;
      std::filesystem::remove_all(moved ? aside : dir, err);
      continue;
    }
    // The index and the lock were opened by path after the directory. A
    // reset in between took the name from the directory: its packs are not
    // the ones of the index at the path.
    if (names_dir(dir, impl->dir_fd)) {
      return std::unique_ptr<PackCas>(new PackCas(std::move(impl)));
    }
  }
}

void PackCas::open_once(const std::string &dir, Impl *impl) {
  impl->dir = dir;
  // Before the index, whose damage is answered through this descriptor. A
  // reset that takes the name between the two calls asks for both again.
  do {
    std::filesystem::create_directories(dir);
    impl->dir_fd = open_file(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  } while (impl->dir_fd < 0 && errno == ENOENT);
  if (impl->dir_fd < 0) {
    sys_err("open " + dir);
  }
  if (faccessat(impl->dir_fd, "poison", F_OK, 0) == 0) {
    std::string why;
    if (const int fd = open_at(impl->dir_fd, "poison", O_RDONLY | O_CLOEXEC);
        fd >= 0) {
      why.resize(kPoisonReasonMax);
      const ssize_t got = read(fd, why.data(), why.size());
      why.resize(got > 0 ? static_cast<size_t>(got) : 0);
      close(fd);
    }
    why = why.substr(0, why.find('\n'));
    throw CorruptError("the cache is marked for a reset" +
                       (why.empty() ? "" : ": " + why));
  }
  const std::string idx_dir = dir + "/index";
  if (mkdir(idx_dir.c_str(), kDirMode) < 0 && errno != EEXIST) {
    sys_err("mkdir " + idx_dir);
  }

  mdb_check(mdb_env_create(&impl->env), "env_create");
  mdb_check(mdb_env_set_mapsize(impl->env, kIndexMapSize), "set_mapsize");
  mdb_check(mdb_env_set_maxdbs(impl->env, kNumDbs), "set_maxdbs");
  // NOMETASYNC flushes a commit's pages before its meta page: a crash may
  // undo the last commit but cannot corrupt the index
  mdb_check(mdb_env_open(impl->env, idx_dir.c_str(),
                         MDB_NOMETASYNC | MDB_WRITEMAP | MDB_NOTLS, kFileMode),
            "env_open");
  MDB_txn *txn = nullptr;
  mdb_check(mdb_txn_begin(impl->env, nullptr, 0, &txn), "txn_begin");
  uint64_t gen = 0;
  try {
    // The main database holds nothing but the two names created here, and
    // its flags are never set: for a sound index mdb_dbi_open cannot return
    // these two codes. Elsewhere MDB_INCOMPATIBLE is a caller's error.
    const auto open_dbi = [&](const char *name, MDB_dbi *dbi) {
      const int res = mdb_dbi_open(txn, name, MDB_CREATE, dbi);
      if (res == MDB_INCOMPATIBLE || res == MDB_PAGE_FULL) {
        throw CorruptError(std::string("dbi_open: ") + mdb_strerror(res));
      }
      mdb_check(res, "dbi_open");
    };
    open_dbi("blobs", &impl->blobs);
    open_dbi("meta", &impl->meta);
    impl->check_format(txn);
    gen = impl->read_gen(txn);
  } catch (...) {
    mdb_txn_abort(txn);
    throw;
  }
  impl->check_flush(mdb_txn_commit(txn), "txn_commit");

  const std::string lock = dir + "/lock";
  impl->lock_fd = open_file(lock, O_RDWR | O_CREAT | O_CLOEXEC);
  if (impl->lock_fd < 0) {
    sys_err("open " + lock);
  }

  // A pack is created under the writer lock alone, here as in a batch and a
  // compaction, so that no two handles on one lock file create one name at
  // once. An open that does not get the lock waits for it, or for the pack
  // that its holder creates.
  if (flock(impl->lock_fd, LOCK_EX | LOCK_NB) == 0) {
    impl->cleanup_orphans(gen);
  } else if (!impl->lock_writer(
                 [&] { return impl->mapping_for(gen, false) != nullptr; })) {
    return;
  }
  if (!impl->mapping_for(gen, true)) {
    throw std::runtime_error("cannot map pack");
  }
  impl->unlock_writer();
}

auto PackCas::put(std::string_view data) -> std::string {
  std::string hash = blake3_hash(data);
  auto &impl = *impl_;
  impl.check_writable();
  if (impl.wtxn == nullptr) {
    impl.begin_batch();
  } else if (impl.batch_txn() == nullptr) {
    throw std::logic_error(
        "pack write batch is open in another thread; serialize writers");
  }
  IndexEntry entry{};
  if (impl.lookup(hash, entry, nullptr)) {
    return hash;
  }
  std::string_view stored = data;
  std::string &cbuf = impl.compress_buf;
  if (data.size() >= kMinCompressSize &&
      data.size() <= static_cast<size_t>(LZ4_MAX_INPUT_SIZE)) {
    // capacity < input: LZ4 fails instead of producing a larger blob
    cbuf.resize(data.size() - 1);
    const int packed = LZ4_compress_default(data.data(), cbuf.data(),
                                            static_cast<int>(data.size()),
                                            static_cast<int>(cbuf.size()));
    if (packed > 0) {
      stored = {cbuf.data(), static_cast<size_t>(packed)};
    }
  }
  pwrite_all(impl.current()->pack_fd, stored, impl.end);
  entry = {impl.end, stored.size(), data.size()};
  MDB_val key = to_val(hash);
  MDB_val val{sizeof(entry), &entry};
  mdb_check(mdb_put(impl.wtxn, impl.blobs, &key, &val, MDB_NOOVERWRITE),
            "mdb_put");
  impl.end += stored.size();
  impl.batch_bytes += stored.size();
  if (impl.batch_bytes >= kAutoSyncBytes) {
    sync();
  }
  return hash;
}

// pread: immune to truncation, unlike the mmap
auto PackCas::get(std::string_view hash, std::string &out) -> bool {
  IndexEntry entry{};
  std::shared_ptr<Mapping> mapping;
  if (!impl_->locate(hash, entry, mapping)) {
    return false;
  }
  if (!entry.compressed()) {
    out.resize(entry.len);
    pread_all(mapping->pack_fd, out, entry.off);
    return true;
  }
  std::string stored(entry.len, '\0');
  pread_all(mapping->pack_fd, stored, entry.off);
  decompress(stored, entry.raw_len, out);
  return true;
}

auto PackCas::get_view(std::string_view hash, std::string &scratch,
                       std::string_view &out) -> bool {
  IndexEntry entry{};
  std::shared_ptr<Mapping> mapping;
  if (!impl_->locate(hash, entry, mapping)) {
    return false;
  }
  const std::string_view stored = mapping->view(entry.off, entry.len);
  if (!entry.compressed()) {
    out = stored;
    return true;
  }
  decompress(stored, entry.raw_len, scratch);
  out = scratch;
  return true;
}

auto PackCas::size(std::string_view hash, uint64_t &out) -> bool {
  IndexEntry entry{};
  if (!impl_->lookup(hash, entry, nullptr)) {
    return false;
  }
  out = entry.raw_len;
  return true;
}

auto PackCas::has(std::string_view hash) -> bool {
  IndexEntry entry{};
  return impl_->lookup(hash, entry, nullptr);
}

void PackCas::sync() {
  impl_->check_writable();
  if (impl_->wtxn != nullptr) {
    impl_->commit_batch();
  }
}

void PackCas::abort() noexcept {
  if (impl_->batch_txn() != nullptr) {
    impl_->abort_batch();
  }
}

auto PackCas::in_batch() const -> bool { return impl_->batch_txn() != nullptr; }

void PackCas::keep_batch() { impl_->callers_batch = true; }

auto PackCas::poison(std::string_view why) noexcept -> int {
  return impl_->poison(why);
}

auto PackCas::pack_size() -> uint64_t { return impl_->current()->file_size(); }

void PackCas::compact(const std::function<bool(std::string_view)> &live) {
  auto &impl = *impl_;
  sync();
  impl.lock_writer();
  int new_fd = -1;
  std::string new_name;
  try {
    WriteTxn txn(impl.env, nullptr);
    const uint64_t gen = impl.read_gen(txn.get());
    auto mapping = impl.mapping_for(gen, true);
    mapping->size = mapping->file_size();

    new_name = Impl::pack_name(gen + 1);
    new_fd =
        open_at(impl.dir_fd, new_name, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC);
    if (new_fd < 0) {
      sys_err("open " + impl.pack_path(gen + 1));
    }

    MDB_cursor *cursor = nullptr;
    mdb_check(mdb_cursor_open(txn.get(), impl.blobs, &cursor), "cursor_open");
    std::vector<std::pair<std::string, IndexEntry>> keep;
    std::string buf;
    buf.reserve(kCompactChunk);
    uint64_t new_off = 0;
    MDB_val key;
    MDB_val val;
    int res = 0;
    while ((res = mdb_cursor_get(cursor, &key, &val, MDB_NEXT)) ==
           MDB_SUCCESS) {
      const IndexEntry entry = decode_entry(val);
      const std::string_view hash = to_view(key);
      if (!live(hash)) {
        continue;
      }
      buf += mapping->view(entry.off, entry.len);
      keep.emplace_back(hash, IndexEntry{new_off, entry.len, entry.raw_len});
      new_off += entry.len;
      if (buf.size() >= kCompactChunk) {
        write_all(new_fd, buf);
        buf.clear();
      }
    }
    if (res != MDB_NOTFOUND) {
      mdb_check(res, "cursor_get");
    }
    mdb_cursor_close(cursor);
    write_all(new_fd, buf);
    if (data_sync(new_fd) < 0) {
      sys_err("fdatasync new pack");
    }

    mdb_check(mdb_drop(txn.get(), impl.blobs, 0), "mdb_drop");
    for (auto &[hash, entry] : keep) {
      MDB_val new_key = to_val(hash);
      MDB_val new_val{sizeof(entry), &entry};
      mdb_check(mdb_put(txn.get(), impl.blobs, &new_key, &new_val, 0),
                "mdb_put");
    }
    impl.write_gen(txn.get(), gen + 1);
    impl.check_flush(txn.commit(), "txn_commit");
    // the index names the new pack now: a failed flush must not remove it
    close(new_fd);
    new_fd = -1;
    impl.check_flush(mdb_env_sync(impl.env, 1), "env_sync");

    unlinkat(impl.dir_fd, Impl::pack_name(gen).c_str(), 0);
    impl.mapping_for(gen + 1, true);
    impl.committed_end = impl.end = new_off;
    impl.unlock_writer();
  } catch (...) {
    if (new_fd >= 0) {
      close(new_fd);
      unlinkat(impl.dir_fd, new_name.c_str(), 0);
    }
    impl.unlock_writer();
    throw;
  }
}

void PackCas::meta_put(std::string_view key, std::string_view val) {
  auto &impl = *impl_;
  impl.check_writable();
  WriteTxn txn(impl.env, impl.batch_txn());
  MDB_val mkey = to_val(key);
  MDB_val mval = to_val(val);
  mdb_check(mdb_put(txn.get(), impl.meta, &mkey, &mval, 0), "mdb_put meta");
  impl.check_flush(txn.commit(), "txn_commit");
}

auto PackCas::meta_get(std::string_view key, std::string &out) -> bool {
  auto &impl = *impl_;
  const ReadTxn txn(impl.env, impl.batch_txn());
  MDB_val mkey = to_val(key);
  MDB_val mval;
  const int res = mdb_get(txn.get(), impl.meta, &mkey, &mval);
  if (res == MDB_NOTFOUND) {
    return false;
  }
  mdb_check(res, "mdb_get meta");
  out = to_view(mval);
  return true;
}

void PackCas::meta_del(std::string_view key) {
  auto &impl = *impl_;
  impl.check_writable();
  WriteTxn txn(impl.env, impl.batch_txn());
  MDB_val mkey = to_val(key);
  const int res = mdb_del(txn.get(), impl.meta, &mkey, nullptr);
  if (res != MDB_NOTFOUND) {
    mdb_check(res, "mdb_del meta");
  }
  impl.check_flush(txn.commit(), "txn_commit");
}

void PackCas::meta_scan(
    std::string_view prefix,
    const std::function<bool(std::string_view, std::string_view)> &callback) {
  auto &impl = *impl_;
  const ReadTxn txn(impl.env, impl.batch_txn());
  MDB_cursor *cursor = nullptr;
  mdb_check(mdb_cursor_open(txn.get(), impl.meta, &cursor), "cursor_open");
  MDB_val mkey = to_val(prefix);
  MDB_val mval;
  int res = mdb_cursor_get(cursor, &mkey, &mval, MDB_SET_RANGE);
  while (res == MDB_SUCCESS) {
    const std::string_view key = to_view(mkey);
    if (!key.starts_with(prefix) || !callback(key, to_view(mval))) {
      break;
    }
    res = mdb_cursor_get(cursor, &mkey, &mval, MDB_NEXT);
  }
  mdb_cursor_close(cursor);
  if (res != MDB_SUCCESS && res != MDB_NOTFOUND) {
    mdb_check(res, "cursor_get");
  }
}
