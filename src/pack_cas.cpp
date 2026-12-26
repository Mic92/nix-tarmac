#include "pack_cas.hpp"

#include <blake3.h>
#include <fcntl.h>
#include <lmdb.h>
#include <lz4.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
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
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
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
constexpr std::string_view kPackPrefix = "pack.";
constexpr const char *kMark = "poison";

[[noreturn]] void sys_err(const std::string &what) {
  throw std::system_error(errno, std::generic_category(), what);
}

// LMDB's own codes are negative, an errno is positive
struct LmdbError : std::runtime_error {
  int code;
  LmdbError(const std::string &what, int res)
      : std::runtime_error(what), code(res) {}
};

void mdb_check(int res, const char *what) {
  if (res == MDB_SUCCESS) {
    return;
  }
  const std::string msg = std::string(what) + ": " + mdb_strerror(res);
  switch (res) {
  case MDB_INVALID:
  case MDB_CORRUPTED:
  case MDB_PAGE_NOTFOUND:
  case MDB_CURSOR_FULL: // the tree is too deep to be one of LMDB's
    throw CorruptError(msg);
  default:
    throw LmdbError(msg, res);
  }
}

// Whether an open that failed so needs a new index. It reads a fresh
// environment and writes no page to a sound index, so LMDB's codes of limits
// and misuse mean damage too, but not that another LMDB made the index.
auto is_damage(const std::runtime_error &err) -> bool {
  const auto *lmdb = dynamic_cast<const LmdbError *>(&err);
  return dynamic_cast<const CorruptError *>(&err) != nullptr ||
         (lmdb != nullptr && lmdb->code < 0 &&
          lmdb->code != MDB_VERSION_MISMATCH);
}

// A process killed inside a read txn leaves its reader slot behind, and LMDB
// reuses no page freed after that reader's snapshot.
void begin_write(MDB_env *env, MDB_txn **txn) {
  mdb_check(mdb_reader_check(env, nullptr), "reader_check");
  mdb_check(mdb_txn_begin(env, nullptr, 0, txn), "txn_begin");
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
      begin_write(env, &txn_);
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
  // for Impl::check_flush()
  [[nodiscard]] auto commit() -> int {
    return owned_ ? mdb_txn_commit(std::exchange(txn_, nullptr)) : MDB_SUCCESS;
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

// Whether path still names the file that fd is. If not, another file is there
// or none: fd keeps its inode number from being used again.
auto is_at(int fd, const std::string &path) -> bool {
  struct stat opened{};
  struct stat named{};
  if (fstat(fd, &opened) < 0 ||
      (stat(path.c_str(), &named) < 0 && errno != ENOENT)) {
    sys_err("stat " + path);
  }
  return opened.st_dev == named.st_dev && opened.st_ino == named.st_ino;
}

} // namespace

struct PackCas::Impl {
  std::string dir;
  MDB_env *env = nullptr;
  MDB_dbi blobs{};
  MDB_dbi meta{};
  int dir_fd = -1;
  std::mutex threads; // with the flock: threads share dir_fd

  std::mutex map_mu;
  std::shared_ptr<Mapping> cur;
  std::vector<std::shared_ptr<Mapping>> retired;

  // writer state, valid while the flock is held. LMDB txns are bound
  // to one thread, so only the opener may join the batch.
  // Written owner first, read txn first: who sees a txn sees its owner.
  std::atomic<MDB_txn *> wtxn = nullptr;
  std::atomic<std::thread::id> writer_thread;

  [[nodiscard]] auto batch_txn() const -> MDB_txn * {
    MDB_txn *txn = wtxn;
    return writer_thread == std::this_thread::get_id() ? txn : nullptr;
  }
  uint64_t committed_end = 0; // pack size covered by committed index
  uint64_t end = 0;           // pack size including current batch
  bool dir_synced = false;    // by this handle, before its first commit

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
    if (dir_fd >= 0) {
      close(dir_fd);
    }
    if (env != nullptr) {
      mdb_env_close(env);
    }
  }

  // opened through dir_fd: dir may name another directory by now
  static auto pack_name(uint64_t gen) -> std::string {
    return std::string(kPackPrefix) + std::to_string(gen);
  }

  [[nodiscard]] auto read_gen(MDB_txn *txn) const -> uint64_t {
    MDB_val key = to_val("gen");
    MDB_val val;
    const int res = mdb_get(txn, meta, &key, &val);
    if (res == MDB_NOTFOUND) {
      throw CorruptError("the index names no pack");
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
      sys_err("open " + dir + "/" + pack_name(gen));
    }
    if (!create) {
      check_live(); // the name may be a later index's
    }
    mapping->size = mapping->file_size();
    void *base =
        mmap(nullptr, kMapSize, PROT_READ, MAP_SHARED, mapping->pack_fd, 0);
    if (base == MAP_FAILED) {
      sys_err("mmap " + dir + "/" + pack_name(gen));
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

  auto live_pack(MDB_txn *txn) -> std::shared_ptr<Mapping> {
    auto mapping = mapping_for(read_gen(txn), false);
    if (!mapping) {
      throw CorruptError("the pack that the index names is missing");
    }
    return mapping;
  }

  auto current() -> std::shared_ptr<Mapping> {
    const std::scoped_lock lock(map_mu);
    return cur;
  }

  // The writer lock: the directory's own, which nobody can take away as long
  // as a file is in it. Unlike lock_writer() it waits without a bound, as LMDB
  // does.
  void lock() {
    std::unique_lock guard(threads);
    while (flock(dir_fd, LOCK_EX) < 0) {
      if (errno != EINTR) {
        sys_err("flock");
      }
    }
    (void)guard.release();
  }

  // not left to close(): a forked child has the lock as well
  void unlock() {
    flock(dir_fd, LOCK_UN);
    threads.unlock();
  }

  void lock_writer() {
    std::unique_lock guard(threads);
    for (std::chrono::milliseconds waited{0};; waited += kLockPoll) {
      if (flock(dir_fd, LOCK_EX | LOCK_NB) == 0) {
        (void)guard.release();
        return;
      }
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

  // Under the writer lock, which a reset takes, the answer stays true.
  void check_live() const {
    mdb_filehandle_t data_fd = -1;
    mdb_check(mdb_env_get_fd(env, &data_fd), "env_get_fd");
    if (!is_at(data_fd, dir + "/index/data.mdb")) {
      throw std::runtime_error("the cache at " + dir +
                               " was reset after this process opened it; "
                               "restart the process");
    }
  }

  // LMDB's own codes are negative, so any errno counts as a failed flush. The
  // kernel reports one only once: a later flush can succeed without the lost
  // pages.
  void check_flush(int res, const char *what) {
    if (res > 0) {
      try {
        poison();
      } catch (const std::exception &err) {
        throw std::runtime_error(std::string(what) + ": " + mdb_strerror(res) +
                                 "; cannot mark the cache: " + err.what());
      }
    }
    mdb_check(res, what);
  }

  // synced: a crash must not bring the cache back without its mark
  void poison() const {
    const int fd = open_at(dir_fd, kMark, O_WRONLY | O_CREAT | O_CLOEXEC);
    if (fd < 0) {
      sys_err("open " + dir + "/" + kMark);
    }
    const int res = fsync(fd);
    close(fd);
    if (res < 0) {
      sys_err("fsync " + dir + "/" + kMark);
    }
    sync_dir();
  }

  // for a write by itself; one inside a batch has the lock already
  [[nodiscard]] auto lock_lone_write() -> std::unique_lock<Impl> {
    if (batch_txn() != nullptr) {
      return {};
    }
    std::unique_lock lock(*this);
    check_live();
    return lock;
  }

  void begin_batch() {
    lock_writer();
    try {
      check_live();
      MDB_txn *txn = nullptr;
      begin_write(env, &txn);
      writer_thread = std::this_thread::get_id();
      wtxn = txn;
      auto mapping = live_pack(txn);
      end = committed_end = mapping->file_size();
      mapping->size = end;
    } catch (...) {
      if (wtxn != nullptr) {
        mdb_txn_abort(wtxn);
        wtxn = nullptr;
      }
      unlock();
      throw;
    }
  }

  // a file's own sync need not put its directory entry on disk
  void sync_dir() const {
    if (fsync(dir_fd) < 0) {
      sys_err("fsync " + dir);
    }
  }

  // ends the batch even when it throws
  void commit_batch() {
    auto mapping = current();
    try {
      if (!dir_synced) {
        sync_dir();
        dir_synced = true;
      }
      if (data_sync(mapping->pack_fd) < 0) {
        sys_err("fdatasync pack");
      }
      // LMDB frees the txn even when the commit fails
      check_flush(mdb_txn_commit(wtxn.exchange(nullptr)), "txn_commit");
    } catch (...) {
      abort_batch();
      throw;
    }
    committed_end = end;
    mapping->size = end;
    unlock();
  }

  void abort_batch() {
    mdb_txn_abort(wtxn);
    wtxn = nullptr;
    // drop appended-but-uncommitted bytes; we still hold the flock
    auto mapping = current();
    if (ftruncate(mapping->pack_fd, static_cast<off_t>(committed_end)) == 0) {
      end = committed_end;
    }
    mapping->size = end;
    unlock();
  }

  auto lookup(std::string_view hash, IndexEntry &entry, uint64_t *gen_out) const
      -> bool {
    if (hash.size() != kHashLen) {
      throw CorruptError("bad id length");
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
      mapping = mapping_for(gen, false);
      if (mapping) {
        return true;
      }
    }
    check_live();
    throw std::runtime_error("pack generation churn");
  }

  // only safe with the writer lock
  void cleanup_orphans(uint64_t live_gen) const {
    namespace fs = std::filesystem;
    for (const auto &entry : fs::directory_iterator(dir)) {
      const auto name = entry.path().filename().string();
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
        unlinkat(dir_fd, name.c_str(), 0);
      }
    }
  }
};

PackCas::PackCas(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

PackCas::~PackCas() = default;

auto PackCas::open(const std::string &dir) -> std::unique_ptr<PackCas> {
  try {
    // Each round more means that somebody moved or removed the directory
    // meanwhile: an open descriptor pins its inode number.
    for (;;) {
      if (auto cas = open_once(dir)) {
        return cas;
      }
    }
  } catch (const std::exception &err) {
    throw std::runtime_error(
        "cannot open the cache at " + dir + ": " + err.what() +
        "; if this stays, remove the directory to start a new cache");
  }
}

// null if there is a new directory to open: this one was moved away or removed
// meanwhile, or is corrupt and we moved it away
auto PackCas::open_once(const std::string &dir) -> std::unique_ptr<PackCas> {
  auto impl = std::make_unique<Impl>();
  impl->dir = dir;
  std::filesystem::create_directories(dir);
  impl->dir_fd = open_file(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (impl->dir_fd < 0) {
    if (errno == ENOENT) {
      return nullptr;
    }
    sys_err("open " + dir);
  }
  std::unique_lock lock(*impl);
  if (!is_at(impl->dir_fd, dir)) {
    return nullptr;
  }
  const std::string replaced = dir + ".reset";
  std::error_code ignored; // a rename onto what is left will say it
  std::filesystem::remove_all(replaced, ignored);
  const bool fresh = mkdirat(impl->dir_fd, "index", kDirMode) == 0;
  if (!fresh && errno == ENOENT) {
    return nullptr;
  }
  if (!fresh && errno != EEXIST) {
    sys_err("mkdir " + dir + "/index");
  }
  try {
    if (!fresh && std::filesystem::exists(dir + "/" + kMark)) {
      throw CorruptError("marked as corrupt");
    }
    open_index(*impl);
  } catch (const std::runtime_error &err) {
    if (!is_at(impl->dir_fd, dir)) { // what failed is not what we locked
      return nullptr;
    }
    if (fresh || !is_damage(err)) {
      throw;
    }
    if (rename(dir.c_str(), replaced.c_str()) < 0) {
      sys_err(std::string(err.what()) + "; rename " + dir);
    }
    lock.unlock(); // a terminal can block
    std::fprintf(stderr,
                 "nix-tarmac: the cache at %s was corrupt (%s); starting a "
                 "new one\n",
                 dir.c_str(), err.what());
    return nullptr;
  }
  return std::unique_ptr<PackCas>(new PackCas(std::move(impl)));
}

void PackCas::open_index(Impl &impl) {
  const std::string idx_dir = impl.dir + "/index";

  mdb_check(mdb_env_create(&impl.env), "env_create");
  mdb_check(mdb_env_set_mapsize(impl.env, kIndexMapSize), "set_mapsize");
  mdb_check(mdb_env_set_maxdbs(impl.env, kNumDbs), "set_maxdbs");
  // LMDB looks for readers in lock.mdb. A running rm -r can take that file
  // first, even just before LMDB opens it, and LMDB makes another. A writer
  // would then reuse pages that a reader still uses. So look twice.
  const std::string readers = idx_dir + "/lock.mdb";
  struct stat before{};
  struct stat after{};
  (void)stat(readers.c_str(), &before);
  // NOMETASYNC flushes a commit's pages before its meta page: a crash may
  // undo the last commit but cannot corrupt the index
  mdb_check(mdb_env_open(impl.env, idx_dir.c_str(),
                         MDB_NOMETASYNC | MDB_WRITEMAP | MDB_NOTLS, kFileMode),
            "env_open");
  (void)stat(readers.c_str(), &after);
  // the index was opened by path, a pack is not
  if (!is_at(impl.dir_fd, impl.dir)) {
    throw std::runtime_error("the directory was replaced");
  }
  // LMDB sets close-on-exec on its other files, but not on the data file
  mdb_filehandle_t data_fd = -1;
  mdb_check(mdb_env_get_fd(impl.env, &data_fd), "env_get_fd");
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  if (fcntl(data_fd, F_SETFD, FD_CLOEXEC) < 0) {
    sys_err("set close-on-exec on " + idx_dir);
  }
  WriteTxn txn(impl.env, nullptr);
  MDB_stat stats;
  mdb_check(mdb_env_stat(impl.env, &stats), "env_stat");
  mdb_check(mdb_dbi_open(txn.get(), "blobs", MDB_CREATE, &impl.blobs),
            "dbi_open");
  mdb_check(mdb_dbi_open(txn.get(), "meta", MDB_CREATE, &impl.meta),
            "dbi_open");
  if (stats.ms_entries == 0) { // nothing was ever committed
    impl.mapping_for(0, true);
    impl.write_gen(txn.get(), 0);
  } else if (before.st_ino != after.st_ino) {
    throw CorruptError("lock.mdb was removed");
  }
  const uint64_t gen = impl.live_pack(txn.get())->gen;
  impl.check_flush(txn.commit(), "txn_commit");
  impl.cleanup_orphans(gen);
}

auto PackCas::put(std::string_view data) -> std::string {
  std::string hash = blake3_hash(data);
  auto &impl = *impl_;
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
  return hash;
}

// pread: immune to truncation, unlike the mmap
auto PackCas::get(std::string_view hash, std::string &out) -> bool {
  IndexEntry entry{};
  std::shared_ptr<Mapping> mapping;
  if (!impl_->locate(hash, entry, mapping)) {
    return false;
  }
  (void)mapping->view(entry.off, entry.len); // throws if the pack is shorter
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

void PackCas::batch(const std::function<void()> &fill) {
  auto &impl = *impl_;
  try {
    fill();
    if (impl.batch_txn() != nullptr) {
      impl.commit_batch();
    }
  } catch (...) {
    if (impl.batch_txn() != nullptr) {
      impl.abort_batch();
    }
    throw;
  }
}

void PackCas::sync() {
  if (impl_->wtxn != nullptr) {
    impl_->commit_batch();
  }
  impl_->check_flush(mdb_env_sync(impl_->env, 1), "env_sync");
}

void PackCas::poison() { impl_->poison(); }

auto PackCas::pack_size() -> uint64_t { return impl_->current()->file_size(); }

void PackCas::compact(const std::function<std::optional<HashSet>()> &mark) {
  auto &impl = *impl_;
  sync();
  impl.begin_batch();
  int new_fd = -1;
  std::string new_pack;
  try {
    const auto live = mark();
    if (!live) {
      impl.abort_batch();
      return;
    }
    MDB_txn *txn = impl.wtxn;
    const uint64_t gen = impl.read_gen(txn);
    auto mapping = impl.current();

    new_pack = Impl::pack_name(gen + 1);
    new_fd =
        open_at(impl.dir_fd, new_pack, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC);
    if (new_fd < 0) {
      sys_err("open " + impl.dir + "/" + new_pack);
    }

    MDB_cursor *cursor = nullptr;
    mdb_check(mdb_cursor_open(txn, impl.blobs, &cursor), "cursor_open");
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
      std::string hash(to_view(key));
      if (!live->contains(hash)) {
        continue;
      }
      buf += mapping->view(entry.off, entry.len);
      keep.emplace_back(std::move(hash),
                        IndexEntry{new_off, entry.len, entry.raw_len});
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
    impl.sync_dir();
    if (data_sync(new_fd) < 0) {
      sys_err("fdatasync new pack");
    }

    mdb_check(mdb_drop(txn, impl.blobs, 0), "mdb_drop");
    for (auto &[hash, entry] : keep) {
      MDB_val new_key = to_val(hash);
      MDB_val new_val{sizeof(entry), &entry};
      mdb_check(mdb_put(txn, impl.blobs, &new_key, &new_val, 0), "mdb_put");
    }
    impl.write_gen(txn, gen + 1);
    // LMDB frees the txn even when the commit fails
    impl.check_flush(mdb_txn_commit(impl.wtxn.exchange(nullptr)), "txn_commit");
    close(new_fd);
    new_fd = -1; // the index names the new pack now: keep it from here on
    impl.check_flush(mdb_env_sync(impl.env, 1), "env_sync");

    unlinkat(impl.dir_fd, Impl::pack_name(gen).c_str(), 0);
    impl.mapping_for(gen + 1, false);
    impl.committed_end = impl.end = new_off;
    impl.unlock();
  } catch (...) {
    if (new_fd >= 0) {
      close(new_fd);
      unlinkat(impl.dir_fd, new_pack.c_str(), 0);
    }
    // not abort_batch(): the sweep appends to no pack, so there is none to cut
    mdb_txn_abort(impl.wtxn.exchange(nullptr));
    impl.unlock();
    throw;
  }
}

void PackCas::meta_put(std::string_view key, std::string_view val) {
  auto &impl = *impl_;
  const auto lock = impl.lock_lone_write();
  WriteTxn txn(impl.env, impl.batch_txn());
  MDB_val mkey = to_val(key);
  MDB_val mval = to_val(val);
  mdb_check(mdb_put(txn.get(), impl.meta, &mkey, &mval, 0), "mdb_put meta");
  impl.check_flush(txn.commit(), "txn_commit");
}

void PackCas::meta_renew(
    const std::unordered_map<std::string, std::string> &records) {
  if (records.empty()) {
    return;
  }
  auto &impl = *impl_;
  const auto lock = impl.lock_lone_write();
  WriteTxn txn(impl.env, impl.batch_txn());
  for (const auto &[key, val] : records) {
    MDB_val mkey = to_val(key);
    MDB_val mval;
    const int res = mdb_get(txn.get(), impl.meta, &mkey, &mval);
    if (res == MDB_NOTFOUND) {
      continue;
    }
    mdb_check(res, "mdb_get meta");
    mval = to_val(val);
    mdb_check(mdb_put(txn.get(), impl.meta, &mkey, &mval, 0), "mdb_put meta");
  }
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
  const auto lock = impl.lock_lone_write();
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

auto PackCas::at(const std::string &dir) const -> bool {
  mdb_filehandle_t data_fd = -1;
  struct stat opened{};
  struct stat named{};
  return mdb_env_get_fd(impl_->env, &data_fd) == MDB_SUCCESS &&
         fstat(data_fd, &opened) == 0 &&
         stat((dir + "/index/data.mdb").c_str(), &named) == 0 &&
         opened.st_dev == named.st_dev && opened.st_ino == named.st_ino;
}
