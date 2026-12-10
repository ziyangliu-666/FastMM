#include "fastmm/core/crc32c.hpp"
#include "fastmm/core/journal.hpp"
#include "fastmm/strategies/params.hpp"

#include <fmt/format.h>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace fastmm {

namespace {
constexpr char kFileMagic[4] = {'F', 'M', 'J', '1'};
constexpr char kBlockMagic[4] = {'F', 'M', 'J', 'B'};
constexpr Duration kSyncInterval = milliseconds(100);
constexpr std::size_t pad64(std::size_t n) noexcept {
  return (n + 63U) & ~std::size_t{63};
}
constexpr char kZeros[64] = {};
static_assert(kJournalMaxParams == kMaxParams);

// v3 parameter table: per schema index, type (u8), name length (u8) and the name.
std::string param_table(const ParamSchema* schema) {
  std::string t;
  if (schema == nullptr) return t;
  for (const ParamDesc& d : *schema) {
    const std::string_view name(d.name);
    const std::size_t len = std::min<std::size_t>(name.size(), 255);
    t.push_back(static_cast<char>(d.type));
    t.push_back(static_cast<char>(len));
    t.append(name.substr(0, len));
  }
  return t;
}
}  // namespace

// ---- JournalFileWriter ----------------------------------------------------------------

namespace {
// Appends `len` bytes of `data` to `out`.
void put_bytes(std::vector<std::byte>& out, const void* data, std::size_t len) {
  const auto* p = static_cast<const std::byte*>(data);
  out.insert(out.end(), p, p + len);
}
}  // namespace

std::string JournalFileWriter::part_path(const std::string& base, std::uint64_t n) {
  if (n == 0) return base;
  const std::size_t dot = base.rfind('.');
  const std::size_t slash = base.find_last_of('/');
  const bool has_ext = dot != std::string::npos && (slash == std::string::npos || dot > slash);
  if (!has_ext) return base + "." + std::to_string(n);
  return base.substr(0, dot) + "." + std::to_string(n) + base.substr(dot);
}

std::vector<std::string> JournalFileWriter::part_paths() const {
  const std::lock_guard<std::mutex> lock(parts_mutex_);
  return part_paths_;
}

void JournalFileWriter::set_failed(JournalError e) noexcept {
  error_ = e;
  error_code_.store(static_cast<std::uint8_t>(e), std::memory_order_release);
  failed_.store(true, std::memory_order_release);
}

JournalFileWriter::JournalFileWriter(MsgRing& ring,
                                     std::string path,
                                     const JournalSessionInfo& info,
                                     const JournalOptions& opts)
    : ring_(ring),
      base_path_(std::move(path)),
      opts_(opts),
      path_(base_path_),
      block_(new std::byte[sizeof(JournalBlockHeader) + kJournalBlockBytes]) {
  const std::uint32_t ninst =
      info.instruments == nullptr ? 0 : static_cast<std::uint32_t>(info.instruments->size());
  JournalFileHeader h{};
  std::memcpy(h.magic, kFileMagic, 4);
  h.version = kJournalVersion;
  const std::size_t config_bytes = info.config_toml.size();
  const std::string params = param_table(info.params);
  const std::size_t meta_bytes = info.strategy_meta.size();
  h.header_bytes =
      static_cast<std::uint32_t>(sizeof(JournalFileHeader) + ninst * sizeof(Instrument) +
                                 pad64(config_bytes) + pad64(params.size()) + pad64(meta_bytes));
  h.instrument_count = ninst;
  h.session_id = info.session_id;
  h.start_ts_ns = info.start_ts.ns;
  h.tsc0 = info.tsc.tsc0;
  h.tsc_ns0 = info.tsc.ns0;
  h.tsc_ns_per_cycle_q32 = info.tsc.ns_per_cycle_q32;
  h.config_hash = info.config_hash;
  h.rng_seed = info.rng_seed;
  h.message_version = kMessageVersion;
  h.block_bytes = kJournalBlockBytes;
  const std::size_t n =
      info.strategy.size() < sizeof(h.strategy) - 1 ? info.strategy.size() : sizeof(h.strategy) - 1;
  if (n > 0) std::memcpy(h.strategy, info.strategy.data(), n);  // an empty view may be null
  if (info.has_session) {
    h.header_flags |= kHeaderSession | kHeaderReplacePerVenue;
    h.session_epoch = info.session_epoch;
    h.quoting_enabled = info.quoting_enabled ? 1 : 0;
    h.replace_venues = info.replace_venues;
    h.await_reconcile = static_cast<std::uint32_t>(info.await_reconcile);
    h.await_reconcile_hi = static_cast<std::uint32_t>(info.await_reconcile >> 32);
    h.adopt_venues = static_cast<std::uint32_t>(info.adopt_venues);
    h.adopt_venues_hi = static_cast<std::uint32_t>(info.adopt_venues >> 32);
  }
  if (info.own_in_feed) h.header_flags |= kHeaderOwnInFeed;
  h.config_bytes = static_cast<std::uint32_t>(config_bytes);
  h.config_crc32c = crc32c(info.config_toml.data(), config_bytes);
  h.param_count = info.params == nullptr ? 0 : static_cast<std::uint32_t>(info.params->size());
  h.param_table_bytes = static_cast<std::uint32_t>(params.size());
  h.param_table_crc32c = crc32c(params.data(), params.size());
  h.meta_bytes = static_cast<std::uint32_t>(meta_bytes);
  h.meta_crc32c = crc32c(info.strategy_meta.data(), meta_bytes);
  h.crc32c = crc32c(&h, offsetof(JournalFileHeader, crc32c));
  // The prologue is kept so every rotated part is a complete journal on its own.
  prologue_.reserve(h.header_bytes);
  put_bytes(prologue_, &h, sizeof h);
  if (ninst > 0) put_bytes(prologue_, info.instruments->data(), ninst * sizeof(Instrument));
  if (config_bytes > 0) {
    put_bytes(prologue_, info.config_toml.data(), config_bytes);
    put_bytes(prologue_, kZeros, pad64(config_bytes) - config_bytes);
  }
  if (!params.empty()) {
    put_bytes(prologue_, params.data(), params.size());
    put_bytes(prologue_, kZeros, pad64(params.size()) - params.size());
  }
  if (meta_bytes > 0) {
    put_bytes(prologue_, info.strategy_meta.data(), meta_bytes);
    put_bytes(prologue_, kZeros, pad64(meta_bytes) - meta_bytes);
  }
  static_cast<void>(open_part());
  last_sync_ = last_flush_ = steady_now();
}

bool JournalFileWriter::open_part() noexcept {
  fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd_ < 0) {
    set_failed(JournalError::OpenFailed);
    return false;
  }
  // Held until the part is closed: the archiver (core/journal_archive.hpp), of this process or
  // another engine's sharing the directory, leaves a part it cannot lock alone.
  static_cast<void>(::flock(fd_, LOCK_EX | LOCK_NB));
  closed_ = false;
  reserved_ = 0;
  file_size_ = 0;
  {
    const std::lock_guard<std::mutex> lock(parts_mutex_);
    part_paths_.push_back(path_);
  }
  if (part_ > 0 && engine_clock_) {
    // A later part starts in the middle of the engine clock's delta chain: its header carries the
    // value the chain had, so the part reads on its own.
    JournalFileHeader h{};
    std::memcpy(&h, prologue_.data(), sizeof h);
    h.header_flags |= kHeaderEngineClock;
    h.engine_clock_ns = engine_ns_;
    h.crc32c = crc32c(&h, offsetof(JournalFileHeader, crc32c));
    std::memcpy(prologue_.data(), &h, sizeof h);
  }
  append(prologue_.data(), prologue_.size());
  return fd_ >= 0;
}

void JournalFileWriter::follow_clock(const EventHeader& h) noexcept {
  if (h.type == EventType::EngineTime) {
    engine_ns_ = msg_cast<EngineTimeMsg>(&h).engine_ts.ns;
    engine_clock_ = true;
  } else if ((h.flags & EventHeader::kEngineTime) != 0) {
    engine_ns_ += static_cast<std::int32_t>(h.reserved0);
  }
}

void JournalFileWriter::note_listed(const EventHeader& h) {
  if (h.len < sizeof(InstrumentListMsg)) return;
  Instrument inst;
  std::memcpy(static_cast<void*>(&inst),
              reinterpret_cast<const std::byte*>(&h) + offsetof(InstrumentListMsg, inst),
              sizeof inst);
  inst.id = h.instrument;
  listed_.push_back(inst);
}

// The header's table is followed by the configuration, the parameters and the metadata: the
// listed instruments go between, and the header's sizes and checksum follow.
void JournalFileWriter::grow_prologue() {
  if (listed_.empty()) return;
  JournalFileHeader h{};
  std::memcpy(&h, prologue_.data(), sizeof h);
  const std::size_t table_end = sizeof h + std::size_t{h.instrument_count} * sizeof(Instrument);
  const std::size_t add = listed_.size() * sizeof(Instrument);
  h.instrument_count += static_cast<std::uint32_t>(listed_.size());
  h.header_bytes += static_cast<std::uint32_t>(add);
  h.crc32c = crc32c(&h, offsetof(JournalFileHeader, crc32c));
  std::vector<std::byte> next;
  next.reserve(prologue_.size() + add);
  put_bytes(next, &h, sizeof h);
  const auto at = [&](std::size_t off) {
    return prologue_.begin() + static_cast<std::ptrdiff_t>(off);
  };
  next.insert(next.end(), at(sizeof h), at(table_end));
  put_bytes(next, listed_.data(), add);
  next.insert(next.end(), at(table_end), prologue_.end());
  prologue_.swap(next);
  listed_.clear();
}

// A part is rolled over only between blocks, so no message straddles two files.
void JournalFileWriter::rotate() noexcept {
  write_trailer();
  close();
  total_bytes_ += file_size_;
  ++part_;
  path_ = part_path(base_path_, part_);
  try {
    grow_prologue();
  } catch (...) {
    // Without memory the part keeps the table it had; its records of those instruments name ids
    // its table does not have, which a reader skips.
    listed_.clear();
  }
  static_cast<void>(open_part());
}

JournalFileWriter::~JournalFileWriter() {
  stop();
  close();
}

namespace {
[[nodiscard]] JournalError write_error(int err) noexcept {
  return err == ENOSPC || err == EDQUOT ? JournalError::NoSpace : JournalError::IoError;
}
}  // namespace

// The next extents, once `bytes` more would pass the reserved end. posix_fallocate reserves the
// blocks, so a full filesystem is reported a whole extent ahead of the writes that would fill it.
// It returns the error rather than setting errno.
bool JournalFileWriter::reserve(std::size_t bytes) noexcept {
  if (fd_ < 0) return false;
  if (file_size_ + bytes <= reserved_) return true;
  std::size_t new_len = reserved_;
  while (file_size_ + bytes > new_len) new_len += kJournalExtentBytes;
  if (const int err = ::posix_fallocate(fd_, 0, static_cast<off_t>(new_len)); err != 0) {
    set_failed(write_error(err));
    return false;
  }
  reserved_ = new_len;
  return true;
}

// Written with pwrite, not stored into a shared mapping of the file: the kernel's write-back of
// mapped dirty pages, and every remap as the file grows, flush the TLB of each CPU this process
// runs on, the engine's included.
void JournalFileWriter::append(const void* data, std::size_t len) noexcept {
  if (failed() || !reserve(len)) return;
  const auto* p = static_cast<const std::byte*>(data);
  while (len > 0) {
    const ssize_t n = ::pwrite(fd_, p, len, static_cast<off_t>(file_size_));
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      set_failed(n < 0 ? write_error(errno) : JournalError::IoError);
      return;
    }
    p += n;
    len -= static_cast<std::size_t>(n);
    file_size_ += static_cast<std::size_t>(n);
  }
}

void JournalFileWriter::flush_block() {
  if (block_count_ == 0) return;
  auto* bh = reinterpret_cast<JournalBlockHeader*>(block_.get());
  *bh = JournalBlockHeader{};
  std::memcpy(bh->magic, kBlockMagic, 4);
  bh->byte_len = block_used_;
  bh->seq_first = block_seq_first_;
  bh->seq_last = block_seq_last_;
  bh->count = block_count_;
  bh->crc32c = crc32c(block_.get() + sizeof(JournalBlockHeader), block_used_);
  append(block_.get(), sizeof(JournalBlockHeader) + block_used_);
  ++blocks_;
  block_used_ = 0;
  block_count_ = 0;
  last_flush_ = steady_now();
}

std::size_t JournalFileWriter::drain_once() {
  std::size_t n = 0;
  while (const std::byte* p = ring_.try_peek()) {
    const auto* h = reinterpret_cast<const EventHeader*>(p);
    const std::uint32_t len = h->len;
    if (block_used_ + len > kJournalBlockBytes) {
      flush_block();
      if (opts_.max_bytes != 0 && file_size_ >= opts_.max_bytes) rotate();
    }
    if (block_count_ == 0) block_seq_first_ = h->seq;
    block_seq_last_ = h->seq;
    std::memcpy(block_.get() + sizeof(JournalBlockHeader) + block_used_, p, len);
    block_used_ += len;
    follow_clock(*h);
    if (h->type == EventType::InstrumentList && (h->flags & EventHeader::kSynthetic) != 0)
      note_listed(*h);
    ++block_count_;
    ++messages_;
    ++n;
    ring_.release();
  }
  return n;
}

// Async leaves the written pages to the kernel's write-back.
void JournalFileWriter::sync() noexcept {
  if (opts_.sync == JournalSync::Fdatasync && fd_ >= 0) {
    if (::fdatasync(fd_) != 0) set_failed(write_error(errno));
  }
  last_sync_ = steady_now();
}

void JournalFileWriter::run() {
  constexpr int kIdleSpins = 200;
  constexpr Duration kMinIdleWait = microseconds(50);
  constexpr Duration kMaxIdleWait = milliseconds(1);
  int idle = 0;
  Duration wait{};
  while (!stop_.load(std::memory_order_acquire)) {
    const std::size_t n = drain_once();
    const Timestamp now = steady_now();
    if (block_count_ > 0 && now - last_flush_ >= kSyncInterval) flush_block();
    if (opts_.max_bytes != 0 && file_size_ >= opts_.max_bytes && block_count_ == 0) rotate();
    if (now - last_sync_ >= kSyncInterval) sync();
    if (n != 0) {
      idle = 0;
      wait = Duration{};
    } else if (++idle <= kIdleSpins) {
      __builtin_ia32_pause();
    } else {
      // Idle: timed waits growing from 50 us to 1 ms. The engine never waits for this thread and
      // does not signal it; at 1 ms the default 16 MiB ring holds 16 GiB/s of records.
      wait = wait.ns == 0 ? kMinIdleWait : std::min(wait * 2, kMaxIdleWait);
      wake_.prepare_wait();
      if (!ring_.empty_approx() || stop_.load(std::memory_order_acquire)) {
        wake_.cancel_wait();
      } else {
        wake_.wait(wait);
      }
    }
  }
  drain_once();
  flush_block();
}

void JournalFileWriter::start() {
  if (fd_ < 0 || thread_.joinable()) return;
  stop_.store(false);
  thread_ = std::thread([this] { run(); });
}

void JournalFileWriter::stop() {
  if (thread_.joinable()) {
    stop_.store(true, std::memory_order_release);
    wake_.notify();
    thread_.join();
  } else {
    drain_once();
    flush_block();
  }
  if (!closed_) {
    write_trailer();
    close();
  }
}

void JournalFileWriter::write_trailer() noexcept {
  if (fd_ < 0) return;
  JournalBlockHeader t{};
  std::memcpy(t.magic, kBlockMagic, 4);
  t.flags = kBlockFlagTrailer;
  t.seq_first = t.seq_last = block_seq_last_;
  t.crc32c = crc32c(nullptr, 0);
  append(&t, sizeof t);
}

void JournalFileWriter::close() noexcept {
  if (closed_) return;
  closed_ = true;
  if (fd_ >= 0) {
    // Releases the blocks posix_fallocate reserved past the logical end.
    if (::ftruncate(fd_, static_cast<off_t>(file_size_)) != 0) set_failed(JournalError::IoError);
    if (::fdatasync(fd_) != 0) set_failed(JournalError::IoError);
    ::close(fd_);
    fd_ = -1;
  }
}

std::size_t prune_journals(const std::string& dir, int days, std::string* error) {
  if (days <= 0) return 0;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) return 0;
  const auto cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * days);
  std::size_t removed = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) break;
    if (!entry.is_regular_file(ec) || ec) continue;
    const std::string name = entry.path().filename().string();
    const bool journal = name.size() > 4 && name.compare(name.size() - 4, 4, ".fmj") == 0;
    const bool archive = name.size() > 8 && name.compare(name.size() - 8, 8, ".fmj.zst") == 0;
    if (!journal && !archive) continue;
    const auto mtime = entry.last_write_time(ec);
    if (ec) {
      ec.clear();
      continue;
    }
    if (mtime >= cutoff) continue;
    std::filesystem::remove(entry.path(), ec);
    if (ec) {
      if (error != nullptr && error->empty())
        *error = "cannot remove " + entry.path().string() + ": " + ec.message();
      ec.clear();
      continue;
    }
    ++removed;
  }
  return removed;
}

// ---- JournalReader ----------------------------------------------------------------------

namespace {

bool is_archive(std::string_view path) noexcept {
  return path.size() > 4 && path.substr(path.size() - 4) == ".zst";
}

// A file with no name to decompress an archive into: in the archive's directory, else in $TMPDIR
// or /tmp. -1 when none of them takes one (a file system without O_TMPFILE).
int scratch_file(const char* path) noexcept {
  char dir[PATH_MAX];
  const char* slash = std::strrchr(path, '/');
  const auto n = static_cast<std::size_t>(slash == nullptr ? 0 : slash - path);
  if (slash == nullptr) {
    std::memcpy(dir, ".", 2);
  } else if (n == 0) {
    std::memcpy(dir, "/", 2);
  } else if (n < sizeof dir) {
    std::memcpy(dir, path, n);
    dir[n] = '\0';
  } else {
    dir[0] = '\0';
  }
  const int flags = O_TMPFILE | O_RDWR | O_CLOEXEC;
  int fd = dir[0] != '\0' ? ::open(dir, flags, 0600) : -1;
  if (fd >= 0) return fd;
  const char* tmp = std::getenv("TMPDIR");
  if (tmp != nullptr && tmp[0] != '\0') fd = ::open(tmp, flags, 0600);
  return fd >= 0 ? fd : ::open("/tmp", flags, 0600);
}

// The whole of the zstd file `path` decompressed into a file with no name (scratch_file) and
// mapped read-only, as a journal file is: its pages are the kernel's to drop and read again, so a
// source that opens every part of a long session at once (JournalSource) holds no more memory than
// with the parts as written. munmap() releases the mapping, and the file goes with it. Returns the
// address, `len` set to the bytes in it; nullptr on failure, with `err` set to the reason
// (nullptr: errno has it).
void* inflate(const char* path, std::size_t& len, const char*& err) noexcept {
  err = nullptr;
  len = 0;
  const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return nullptr;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size == 0) {
    ::close(fd);
    err = st.st_size == 0 ? "empty" : nullptr;
    return nullptr;
  }
  const auto in_len = static_cast<std::size_t>(st.st_size);
  void* in = ::mmap(nullptr, in_len, PROT_READ, MAP_PRIVATE, fd, 0);
  ::close(fd);
  if (in == MAP_FAILED) return nullptr;
  const int out = scratch_file(path);
  ZSTD_DCtx* dctx = ZSTD_createDCtx();
  constexpr std::size_t kChunk = std::size_t{1} << 20;
  auto* buf = static_cast<char*>(std::malloc(kChunk));
  const auto give_up = [&](const char* why) -> void* {
    const int saved = errno;
    if (dctx != nullptr) ZSTD_freeDCtx(dctx);
    std::free(buf);
    if (out >= 0) ::close(out);
    ::munmap(in, in_len);
    errno = saved;
    err = why;
    return nullptr;
  };
  if (out < 0) return give_up(nullptr);
  if (dctx == nullptr || buf == nullptr) return give_up("zstd: cannot allocate a context");
  ZSTD_inBuffer ib{in, in_len, 0};
  std::size_t produced = 0;
  for (;;) {
    ZSTD_outBuffer ob{buf, kChunk, 0};
    const std::size_t left = ZSTD_decompressStream(dctx, &ob, &ib);
    if (ZSTD_isError(left) != 0) return give_up(ZSTD_getErrorName(left));
    for (std::size_t w = 0; w < ob.pos;) {
      const ssize_t k = ::write(out, buf + w, ob.pos - w);
      if (k < 0 && errno == EINTR) continue;
      if (k <= 0) return give_up(nullptr);
      w += static_cast<std::size_t>(k);
    }
    produced += ob.pos;
    if (left == 0 && ib.pos == ib.size) break;
    // Input used up while the frame wants more: the archive is cut short.
    if (ib.pos == ib.size && ob.pos < ob.size) return give_up("the archive is truncated");
  }
  ZSTD_freeDCtx(dctx);
  dctx = nullptr;
  std::free(buf);
  buf = nullptr;
  ::munmap(in, in_len);
  if (produced == 0) {
    ::close(out);
    err = "empty";
    return nullptr;
  }
  void* map = ::mmap(nullptr, produced, PROT_READ, MAP_SHARED, out, 0);
  const int saved = errno;
  ::close(out);
  if (map == MAP_FAILED) {
    errno = saved;
    return nullptr;
  }
  len = produced;
  return map;
}

}  // namespace

bool journal_exists(const std::string& path) {
  return ::access(path.c_str(), F_OK) == 0 || ::access((path + ".zst").c_str(), F_OK) == 0;
}

JournalReader::~JournalReader() {
  if (map_ != nullptr) ::munmap(const_cast<std::byte*>(map_), map_len_);
}

JournalReader::JournalReader(JournalReader&& o) noexcept {
  *this = std::move(o);
}

JournalReader& JournalReader::operator=(JournalReader&& o) noexcept {
  if (this != &o) {
    if (map_ != nullptr) ::munmap(const_cast<std::byte*>(map_), map_len_);
    std::memcpy(static_cast<void*>(this), static_cast<const void*>(&o), sizeof(JournalReader));
    o.map_ = nullptr;
    o.map_len_ = 0;
  }
  return *this;
}

Result<void, JournalError> JournalReader::open(const std::string& path) noexcept {
  detail_len_ = 0;
  // Every refusal says which check failed and what it compared: "HeaderCorrupt" alone does not
  // tell a damaged file from one written by a build whose format this one does not read.
  const auto why = [&]<class... Args>(
                       JournalError e, fmt::format_string<Args...> f, Args&&... args) noexcept {
    detail_len_ =
        std::min(fmt::format_to_n(detail_, sizeof detail_, f, std::forward<Args>(args)...).size,
                 sizeof detail_);
    return fail(e);
  };
  // A journal the archive compressed ([engine] journal_compress) is read from x.fmj.zst, whether
  // asked for by that name or by x.fmj. x.fmj is opened first: the archive deletes it once
  // x.fmj.zst is complete, so a journal that is not there may have been compressed a moment ago.
  char zst[PATH_MAX];
  const char* file = path.c_str();
  int fd = is_archive(path) ? -1 : ::open(file, O_RDONLY | O_CLOEXEC);
  if (fd < 0 && !is_archive(path) && errno == ENOENT) {
    const auto r = fmt::format_to_n(zst, sizeof zst - 1, "{}.zst", path);
    if (r.size < sizeof zst) {
      zst[r.size] = '\0';
      if (::access(zst, F_OK) == 0) file = zst;
    }
    if (file == path.c_str()) errno = ENOENT;  // the error to report is the journal's
  }
  if (is_archive(file)) {
    std::size_t len = 0;
    const char* err = nullptr;
    void* p = inflate(file, len, err);
    if (p == nullptr) {
      return why(err == nullptr ? JournalError::IoError : JournalError::HeaderCorrupt,
                 "{}: {}",
                 file,
                 err == nullptr ? std::strerror(errno) : err);
    }
    if (len < sizeof(JournalFileHeader)) {
      ::munmap(p, len == 0 ? 1 : len);
      return why(JournalError::TooShort,
                 "{} bytes, shorter than the {}-byte file header",
                 len,
                 sizeof(JournalFileHeader));
    }
    map_ = static_cast<const std::byte*>(p);
    map_len_ = len;
    if (auto r = parse_prologue(); !r) return r;
    validate();
    reset();
    return {};
  }
  if (fd < 0) return why(JournalError::OpenFailed, "{}", std::strerror(errno));
  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    ::close(fd);
    return fail(JournalError::IoError);
  }
  const auto len = static_cast<std::size_t>(st.st_size);
  if (len < sizeof(JournalFileHeader)) {
    ::close(fd);
    return why(JournalError::TooShort,
               "{} bytes, shorter than the {}-byte file header",
               len,
               sizeof(JournalFileHeader));
  }
  void* p = ::mmap(nullptr, len, PROT_READ, MAP_PRIVATE, fd, 0);
  ::close(fd);
  if (p == MAP_FAILED) return fail(JournalError::MapFailed);
  map_ = static_cast<const std::byte*>(p);
  map_len_ = len;
  if (auto r = parse_prologue(); !r) return r;
  validate();
  reset();
  return {};
}

Result<void, JournalError> JournalReader::open_prologue(const std::string& path) noexcept {
  detail_len_ = 0;
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return fail(JournalError::OpenFailed);
  JournalFileHeader h{};
  const auto pread_all = [&](void* to, std::size_t len) {
    auto* d = static_cast<std::byte*>(to);
    std::size_t off = 0;
    while (off < len) {
      const ssize_t n = ::pread(fd, d + off, len - off, static_cast<off_t>(off));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      off += static_cast<std::size_t>(n);
    }
    return true;
  };
  if (!pread_all(&h, sizeof h)) {
    ::close(fd);
    return fail(JournalError::TooShort);
  }
  if (std::memcmp(h.magic, kFileMagic, 4) != 0) {
    ::close(fd);
    return fail(JournalError::BadMagic);
  }
  if (crc32c(&h, offsetof(JournalFileHeader, crc32c)) != h.crc32c || h.header_bytes < sizeof h) {
    ::close(fd);
    return fail(JournalError::HeaderCorrupt);
  }
  void* p =
      ::mmap(nullptr, h.header_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) {
    ::close(fd);
    return fail(JournalError::MapFailed);
  }
  const bool whole = pread_all(p, h.header_bytes);
  ::close(fd);
  if (map_ != nullptr) ::munmap(const_cast<std::byte*>(map_), map_len_);
  map_ = static_cast<const std::byte*>(p);
  map_len_ = h.header_bytes;
  if (!whole) return fail(JournalError::TooShort);
  if (auto r = parse_prologue(); !r) return r;
  valid_end_ = first_block_;
  reset();
  return {};
}

Result<void, JournalError> JournalReader::parse_prologue() noexcept {
  const std::size_t len = map_len_;
  // Every refusal says which check failed and what it compared: "HeaderCorrupt" alone does not
  // tell a damaged file from one written by a build whose format this one does not read.
  const auto why = [&]<class... Args>(
                       JournalError e, fmt::format_string<Args...> f, Args&&... args) noexcept {
    detail_len_ =
        std::min(fmt::format_to_n(detail_, sizeof detail_, f, std::forward<Args>(args)...).size,
                 sizeof detail_);
    return fail(e);
  };
  header_ = reinterpret_cast<const JournalFileHeader*>(map_);
  if (std::memcmp(header_->magic, kFileMagic, 4) != 0) return fail(JournalError::BadMagic);
  if (header_->version < kJournalMinVersion || header_->version > kJournalVersion) {
    return why(JournalError::BadVersion,
               "format version {}, this build reads {} to {}: read it with a build of the source "
               "that recorded it",
               header_->version,
               kJournalMinVersion,
               kJournalVersion);
  }
  if (crc32c(header_, offsetof(JournalFileHeader, crc32c)) != header_->crc32c)
    return why(JournalError::HeaderCorrupt, "the file header's checksum does not match");
  const std::size_t tables =
      sizeof(JournalFileHeader) + std::size_t{header_->instrument_count} * sizeof(Instrument);
  const std::size_t config_bytes = header_->version >= 2 ? header_->config_bytes : 0;
  const std::size_t param_bytes = header_->version >= 3 ? header_->param_table_bytes : 0;
  const std::size_t meta_bytes = header_->version >= 3 ? header_->meta_bytes : 0;
  const std::size_t expect = tables + pad64(config_bytes) + pad64(param_bytes) + pad64(meta_bytes);
  if (header_->header_bytes > len) {
    return why(JournalError::HeaderCorrupt,
               "the header is {} bytes and the file {}",
               header_->header_bytes,
               len);
  }
  if (header_->header_bytes != expect) {
    // The header's checksum held, so these sizes are what the writer meant: its instrument record
    // is not this build's.
    return why(JournalError::HeaderCorrupt,
               "the header is {} bytes, {} with this build's {}-byte instruments: it was "
               "recorded by a build with another Instrument layout",
               header_->header_bytes,
               expect,
               sizeof(Instrument));
  }
  instruments_ = reinterpret_cast<const Instrument*>(map_ + sizeof(JournalFileHeader));
  config_ = {};
  if (config_bytes > 0) {
    const auto* text = reinterpret_cast<const char*>(map_ + tables);
    if (crc32c(text, config_bytes) != header_->config_crc32c)
      return why(JournalError::HeaderCorrupt, "the configuration's checksum does not match");
    config_ = std::string_view(text, config_bytes);
  }
  param_count_ = 0;
  params_dropped_ = 0;
  if (header_->version >= 3) {
    const auto* table = reinterpret_cast<const char*>(map_ + tables + pad64(config_bytes));
    if (crc32c(table, param_bytes) != header_->param_table_crc32c)
      return why(JournalError::HeaderCorrupt, "the parameter table's checksum does not match");
    // A table longer than this build's limit comes from a newer writer, not damage (the limit
    // went from 32 to 64 to 128 to 256 without a format change): the entries past it are left
    // out, and updates of those fields dropped.
    std::size_t off = 0;
    for (std::size_t i = 0; i < header_->param_count; ++i) {
      if (off + 2 > param_bytes ||
          off + 2 + static_cast<std::uint8_t>(table[off + 1]) > param_bytes) {
        return why(JournalError::HeaderCorrupt,
                   "the parameter table ends inside entry {} of {}",
                   i,
                   header_->param_count);
      }
      const auto type = static_cast<std::uint8_t>(table[off]);
      const auto name_len = static_cast<std::uint8_t>(table[off + 1]);
      off += 2;
      if (i < kJournalMaxParams) {
        params_[i] = JournalParam{std::string_view(table + off, name_len), type};
      } else {
        ++params_dropped_;
      }
      off += name_len;
    }
    if (off != param_bytes) {
      return why(JournalError::HeaderCorrupt,
                 "the parameter table's {} entries take {} of its {} bytes",
                 header_->param_count,
                 off,
                 param_bytes);
    }
    param_count_ = header_->param_count - params_dropped_;
  }
  meta_ = {};
  if (meta_bytes > 0) {
    const auto* text =
        reinterpret_cast<const char*>(map_ + tables + pad64(config_bytes) + pad64(param_bytes));
    if (crc32c(text, meta_bytes) != header_->meta_crc32c)
      return why(JournalError::HeaderCorrupt, "the strategy metadata's checksum does not match");
    meta_ = std::string_view(text, meta_bytes);
  }
  first_block_ = header_->header_bytes;
  return {};
}

const JournalBlockHeader* JournalReader::block_at(std::size_t off) const noexcept {
  if (off + sizeof(JournalBlockHeader) > map_len_) return nullptr;
  const auto* b = reinterpret_cast<const JournalBlockHeader*>(map_ + off);
  if (std::memcmp(b->magic, kBlockMagic, 4) != 0) return nullptr;
  if (off + sizeof(JournalBlockHeader) + b->byte_len > map_len_) return nullptr;
  return b;
}

void JournalReader::validate() noexcept {
  std::size_t off = first_block_;
  valid_end_ = off;
  while (off < map_len_) {
    const JournalBlockHeader* b = block_at(off);
    if (b == nullptr) {
      truncated_tail_ = true;
      break;
    }
    const std::byte* payload = map_ + off + sizeof(JournalBlockHeader);
    if (crc32c(payload, b->byte_len) != b->crc32c) {
      truncated_tail_ = true;
      break;
    }
    if ((b->flags & kBlockFlagTrailer) != 0) {
      has_trailer_ = true;
      valid_end_ = off;  // the trailer itself carries no messages
      break;
    }
    // Walk messages to make sure lengths are sane.
    std::size_t m = 0;
    bool sane = true;
    while (m < b->byte_len) {
      if (m + sizeof(EventHeader) > b->byte_len) {
        sane = false;
        break;
      }
      const auto* h = reinterpret_cast<const EventHeader*>(payload + m);
      if (h->len < sizeof(EventHeader) || h->len % 64 != 0 || m + h->len > b->byte_len) {
        sane = false;
        break;
      }
      m += h->len;
    }
    if (!sane) {
      truncated_tail_ = true;
      break;
    }
    ++blocks_;
    messages_ += b->count;
    last_seq_ = b->seq_last;
    off += sizeof(JournalBlockHeader) + b->byte_len;
    valid_end_ = off;
  }
}

const EventHeader* JournalReader::next() noexcept {
  while (cur_block_ < valid_end_) {
    const auto* b = reinterpret_cast<const JournalBlockHeader*>(map_ + cur_block_);
    if (cur_off_ < b->byte_len) {
      const auto* h = reinterpret_cast<const EventHeader*>(map_ + cur_block_ +
                                                           sizeof(JournalBlockHeader) + cur_off_);
      cur_off_ += h->len;
      return h;
    }
    cur_block_ += sizeof(JournalBlockHeader) + b->byte_len;
    cur_off_ = 0;
  }
  return FASTMM_UNLIKELY(pull_ != nullptr) ? pull_(pull_ctx_) : nullptr;
}

}  // namespace fastmm
