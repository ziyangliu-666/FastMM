#pragma once
// Journal `.fmj` (5.5, ADR-0010): every event the engine consumes, every outbound message
// and periodic latency samples, in consumption order, so a session can be replayed exactly.
//
//   file  := FileHeader (256 B) | Instrument[instrument_count] | Config? | Params? | Meta? |
//            Block* | Trailer?
//   block := BlockHeader (64 B, crc32c over payload) | messages (raw EventHeader-prefixed)
//
// Format v2 (readers accept v1 and v2) adds:
//   * the engine clock of every consumed event: records flagged kEngineTime carry a signed int32
//     ns delta in EventHeader::reserved0 from the previous one; EngineTimeMsg records carry the
//     absolute value (engine start, finish, and any delta that does not fit);
//   * session settings in the header (session epoch, quoting enabled, per-venue cancel-replace)
//     and the effective configuration as TOML (secrets omitted), zero-padded to 64 bytes after
//     the instrument table;
//   * kDropped on outbound copies the transport did not accept.
//
// Format v3 (readers accept v1 to v3) adds the strategy's parameter table (name and type of each
// schema index) after the configuration, so ParamUpdate records resolve their field indices by
// name, and optional strategy metadata after it (`key=value` lines; a Python strategy's class,
// hot-hook source hash and package versions).
//
// Format v4 (readers accept v1 to v4) adds AccountFlow records (money in or out of an account other
// than by trades, as the venue reported it) and the open orders of a checkpoint (StrategyStateMsg
// kOrdersPart).
//
// Format v5 (readers accept v1 to v5) adds OwnLevels records: a backtest whose simulated feed
// shows its orders (kHeaderOwnInFeed) journals the market data as recorded and our quantity in
// the feed as OwnLevels, where before v5 its market data carried our quantity.
//
// Format v6 (readers accept v1 to v6) adds InstrumentRules records (a venue changed an
// instrument's tick, lot, order limits or trading status during the session) and the trading
// status in the instrument table (Instrument::status, the high nibble of byte 119, beside
// option_type in the low one; zero, trading, in older files).
//
// Format v7 (readers accept v1 to v7) adds InstrumentList records: an instrument joined the table
// while the session ran (fastmm-ctl universe add). The venue's message has no id; the engine's
// own record (kSynthetic) carries the id it took. A part opened after the listing has the
// instrument in its header table, and a replay of the whole session finds it in the record.
// Control records may carry ListInstrument (a ControlInstrumentMsg), InstrumentListed and SetTier.
//
// Blocks are 1 MiB max; a message never straddles blocks. A trailer is an empty block with
// kBlockFlagTrailer; if it is missing the file was not closed cleanly and the reader
// discards any partial tail block (crc mismatch / short read).
//
// Split: JournalWriter (engine thread, assigns seq and copies into a MsgRing) and
// JournalFileWriter (background thread, ring -> mmap file). JournalReader mmaps a file.
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/msg_ring.hpp"
#include "fastmm/core/result.hpp"
#include "fastmm/core/thread_utils.hpp"
#include "fastmm/core/time.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fastmm {

inline constexpr std::uint32_t kJournalVersion = 7;
inline constexpr std::uint32_t kJournalMinVersion = 1;  // oldest version JournalReader opens
inline constexpr std::size_t kJournalBlockBytes = 1U << 20;
inline constexpr std::size_t kJournalExtentBytes = 64U << 20;
inline constexpr std::uint32_t kBlockFlagTrailer = 1U << 0;
inline constexpr std::uint8_t kHeaderSession = 1U << 0;  // v2 session settings are valid
// The engine replaced quotes per venue (replace_venues bit of the instrument's venue). Without it
// a session journal comes from an engine that replaced only if every traded venue could.
inline constexpr std::uint8_t kHeaderReplacePerVenue = 1U << 1;
// The session's venue feeds showed its own resting orders: a backtest with
// [backtest] own_orders_in_feed (a live session's always do; it has a TSC calibration).
inline constexpr std::uint8_t kHeaderOwnInFeed = 1U << 2;
// engine_clock_ns is valid: a part after the first, which begins in the middle of the engine
// clock's chain of kEngineTime deltas.
inline constexpr std::uint8_t kHeaderEngineClock = 1U << 3;
// Parameter table entries (kMaxParams): 32, then 64, 128 since 2026-10, 256 since 2026-12. The
// format is unchanged (the table is variable length); a reader built with 32 refuses a file with
// more entries, one built with 64 or 128 keeps its first entries and drops updates of the rest
// (params_dropped).
inline constexpr std::size_t kJournalMaxParams = 256;

class ParamSchema;

struct JournalFileHeader {
  char magic[4];               // "FMJ1"
  std::uint32_t version;       // kJournalVersion
  std::uint32_t header_bytes;  // offset of the first block (header + instrument table)
  std::uint32_t instrument_count;
  std::uint64_t session_id;
  std::int64_t start_ts_ns;
  std::uint64_t tsc0;
  std::int64_t tsc_ns0;
  std::uint64_t tsc_ns_per_cycle_q32;
  std::uint64_t config_hash;
  std::uint64_t rng_seed;
  std::uint32_t message_version;
  std::uint32_t block_bytes;
  char strategy[32];
  // ---- v2 (zero in v1 files) ----
  std::uint16_t session_epoch;   // client order id epoch (kHeaderSession)
  std::uint8_t quoting_enabled;  // 0 for a dry run (kHeaderSession)
  std::uint8_t header_flags;     // kHeaderSession, kHeaderReplacePerVenue, kHeaderOwnInFeed
  std::uint32_t config_bytes;    // effective config TOML after the instrument table (0 = none)
  std::uint64_t replace_venues;  // bit v: venue v used cancel-replace (kHeaderSession)
  std::uint32_t config_crc32c;   // of the config text
  // ---- v3 (zero in older files) ----
  std::uint32_t param_count;         // entries of the parameter table (0 = none)
  std::uint32_t param_table_bytes;   // table bytes after the padded config, before its padding
  std::uint32_t param_table_crc32c;  // of the table bytes
  std::uint32_t meta_bytes;          // strategy metadata after the padded table (0 = none)
  std::uint32_t meta_crc32c;         // of the metadata text
  // ---- zero in older files ----
  std::uint32_t await_reconcile;  // EngineConfig::await_reconcile (kHeaderSession)
  std::uint32_t adopt_venues;     // EngineConfig::adopt_venues (kHeaderSession; zero before it)
  // The engine clock at the end of the previous part, which the first kEngineTime delta of this
  // one continues from (kHeaderEngineClock).
  std::int64_t engine_clock_ns;
  // Venues 32 to 63 of await_reconcile and adopt_venues (zero in older files).
  std::uint32_t await_reconcile_hi;
  std::uint32_t adopt_venues_hi;
  std::uint8_t reserved[76];
  std::uint32_t crc32c;  // over the preceding 252 bytes
};
static_assert(sizeof(JournalFileHeader) == 256 && std::is_trivially_copyable_v<JournalFileHeader>);

// The header's venue sets, both halves.
[[nodiscard]] inline std::uint64_t await_venues(const JournalFileHeader& h) noexcept {
  return h.await_reconcile | (std::uint64_t{h.await_reconcile_hi} << 32);
}
[[nodiscard]] inline std::uint64_t adopt_venues(const JournalFileHeader& h) noexcept {
  return h.adopt_venues | (std::uint64_t{h.adopt_venues_hi} << 32);
}

static_assert(offsetof(JournalFileHeader, session_epoch) == 112 &&
              offsetof(JournalFileHeader, param_count) == 132 &&
              offsetof(JournalFileHeader, meta_bytes) == 144 &&
              offsetof(JournalFileHeader, await_reconcile) == 152 &&
              offsetof(JournalFileHeader, engine_clock_ns) == 160 &&
              offsetof(JournalFileHeader, crc32c) == 252);

// One entry of the v3 parameter table: the name and ParamType of a schema index.
struct JournalParam {
  std::string_view name;
  std::uint8_t type = 0;  // ParamType
};

// The engine clock a reader of this file starts from before its first EngineTimeMsg: the previous
// part's last value for a later part, else zero (the first part, or a part written before
// kHeaderEngineClock, whose deltas before the first EngineTimeMsg have no base).
[[nodiscard]] inline Timestamp journal_engine_clock(const JournalFileHeader& h) noexcept {
  return Timestamp{(h.header_flags & kHeaderEngineClock) != 0 ? h.engine_clock_ns : 0};
}

struct JournalBlockHeader {
  char magic[4];           // "FMJB"
  std::uint32_t byte_len;  // payload bytes following this header
  std::uint64_t seq_first;
  std::uint64_t seq_last;
  std::uint32_t count;
  std::uint32_t crc32c;  // of the payload
  std::uint32_t flags;
  std::uint8_t reserved[28];
};
static_assert(sizeof(JournalBlockHeader) == 64);

enum class JournalError : std::uint8_t {
  Disabled,
  RingFull,
  OpenFailed,
  MapFailed,
  IoError,
  NoSpace,  // the filesystem refused to reserve the next extent
  BadMagic,
  BadVersion,
  HeaderCorrupt,
  TooShort,
};
[[nodiscard]] constexpr std::string_view to_string(JournalError e) noexcept {
  switch (e) {
    case JournalError::Disabled:
      return "Disabled";
    case JournalError::RingFull:
      return "RingFull";
    case JournalError::OpenFailed:
      return "OpenFailed";
    case JournalError::MapFailed:
      return "MapFailed";
    case JournalError::IoError:
      return "IoError";
    case JournalError::NoSpace:
      return "NoSpace";
    case JournalError::BadMagic:
      return "BadMagic";
    case JournalError::BadVersion:
      return "BadVersion";
    case JournalError::HeaderCorrupt:
      return "HeaderCorrupt";
    case JournalError::TooShort:
      return "TooShort";
  }
  return "?";
}

// Engine-side: stamps the canonical sequence number and copies the message into the
// journal ring. Ring full is returned to the caller (the engine treats it as fatal per
// 5.5: kill switch + abort) and counted.
class JournalWriter {
 public:
  explicit JournalWriter(MsgRing* ring = nullptr) noexcept : ring_(ring) {}

  [[nodiscard]] bool enabled() const noexcept { return ring_ != nullptr; }
  [[nodiscard]] std::uint64_t next_seq() const noexcept { return next_seq_; }
  [[nodiscard]] std::uint64_t overflows() const noexcept { return overflows_; }
  [[nodiscard]] std::uint64_t recorded() const noexcept { return next_seq_ - 1; }
  // The ring's size, and the bytes free in it as the writer last saw it (0 without a ring).
  [[nodiscard]] std::size_t capacity() const noexcept {
    return ring_ != nullptr ? ring_->capacity() : 0;
  }
  [[nodiscard]] std::size_t room() const noexcept {
    return ring_ != nullptr ? ring_->capacity() - ring_->bytes_used_approx() : 0;
  }

  // Copies `msg` (hdr.len bytes) with hdr.seq assigned and no engine time (market-data journals,
  // latency samples). Returns the seq.
  Result<std::uint64_t, JournalError> record(const EventHeader& msg,
                                             std::uint8_t extra_flags = 0) noexcept {
    return put(msg, extra_flags, 0);
  }
  // A consumed event and the engine clock it was processed at: a kEngineTime delta, preceded by an
  // EngineTimeMsg when the delta does not fit in int32 ns or a full ring broke the chain.
  Result<std::uint64_t, JournalError> record_at(const EventHeader& msg,
                                                Timestamp engine_ts) noexcept {
    std::int64_t d = engine_ts.ns - last_engine_ns_;
    if (FASTMM_UNLIKELY(!clock_synced_ || d > INT32_MAX || d < INT32_MIN)) {
      if (auto r = record_clock(EngineTimeMsg::Kind::Sync, engine_ts); !r) return r;
      d = 0;
    }
    auto r = put(msg, EventHeader::kEngineTime, static_cast<std::uint32_t>(d));
    if (FASTMM_LIKELY(r.has_value())) last_engine_ns_ = engine_ts.ns;
    return r;
  }
  // The absolute engine clock (start, finish, delta overflow).
  Result<std::uint64_t, JournalError> record_clock(EngineTimeMsg::Kind kind,
                                                   Timestamp engine_ts) noexcept {
    EngineTimeMsg m{};
    init_header(m, EventType::EngineTime);
    m.hdr.flags = EventHeader::kSynthetic;
    m.engine_ts = engine_ts;
    m.kind = kind;
    auto r = put(m.hdr, 0, 0);
    if (FASTMM_LIKELY(r.has_value())) {
      last_engine_ns_ = engine_ts.ns;
      clock_synced_ = true;
    }
    return r;
  }
  // A record of `head` (its first 128 bytes) followed by `payload`, padded with zeros to head.len
  // (StrategyStateMsg).
  Result<std::uint64_t, JournalError> record_with(const EventHeader& head,
                                                  const std::byte* payload,
                                                  std::size_t n) noexcept {
    const std::uint64_t seq = next_seq_++;
    if (ring_ == nullptr) return seq;
    std::byte* p = ring_->try_reserve(head.len);
    if (FASTMM_UNLIKELY(p == nullptr)) {
      ++overflows_;
      clock_synced_ = false;
      return fail(JournalError::RingFull);
    }
    std::memcpy(p, &head, 128);
    if (n != 0) std::memcpy(p + 128, payload, n);
    if (head.len > 128 + n) std::memset(p + 128 + n, 0, head.len - 128 - n);
    auto* h = reinterpret_cast<EventHeader*>(p);
    h->seq = seq;
    h->flags =
        static_cast<std::uint8_t>(h->flags & ~(EventHeader::kEngineTime | EventHeader::kDropped));
    h->reserved0 = 0;
    ring_->commit();
    return seq;
  }
  // Outbound copy; `dropped` marks a message the transport did not accept.
  Result<std::uint64_t, JournalError> record_outbound(const EventHeader& msg,
                                                      bool dropped = false) noexcept {
    std::uint8_t flags = EventHeader::kOutbound;
    if (dropped) flags = static_cast<std::uint8_t>(flags | EventHeader::kDropped);
    return put(msg, flags, 0);
  }

 private:
  Result<std::uint64_t, JournalError> put(const EventHeader& msg,
                                          std::uint8_t set_flags,
                                          std::uint32_t reserved0) noexcept {
    const std::uint64_t seq = next_seq_++;
    if (ring_ == nullptr) return seq;
    std::byte* p = ring_->try_reserve(msg.len);
    if (FASTMM_UNLIKELY(p == nullptr)) {
      ++overflows_;
      clock_synced_ = false;
      return fail(JournalError::RingFull);
    }
    std::memcpy(p, &msg, msg.len);
    auto* h = reinterpret_cast<EventHeader*>(p);
    h->seq = seq;
    // The journal-only bits describe this record, never the history of a copied message.
    h->flags = static_cast<std::uint8_t>(
        (h->flags & ~(EventHeader::kEngineTime | EventHeader::kDropped)) | set_flags);
    h->reserved0 = reserved0;
    ring_->commit();
    return seq;
  }

  MsgRing* ring_;
  std::uint64_t next_seq_ = 1;
  std::uint64_t overflows_ = 0;
  std::int64_t last_engine_ns_ = 0;
  bool clock_synced_ = false;
};

struct JournalSessionInfo {
  std::uint64_t session_id = 0;
  Timestamp start_ts{};
  TscCalibration tsc{};
  std::uint64_t config_hash = 0;
  std::uint64_t rng_seed = 0;
  std::string_view strategy;
  const InstrumentTable* instruments = nullptr;
  // Engine session settings a replay restores (engine and backtest sessions; left unset for
  // market-data journals).
  bool has_session = false;
  std::uint16_t session_epoch = 0;
  bool quoting_enabled = true;
  std::uint64_t replace_venues = 0;     // bit v: venue v used cancel-replace
  std::uint64_t await_reconcile = 0;    // EngineConfig::await_reconcile
  std::uint64_t adopt_venues = 0;       // EngineConfig::adopt_venues
  bool own_in_feed = false;             // kHeaderOwnInFeed
  std::string_view config_toml;         // effective configuration (Config::effective_toml())
  const ParamSchema* params = nullptr;  // the strategy's parameter schema (v3 parameter table)
  std::string_view strategy_meta;       // `key=value` lines (v3 metadata; empty = none)
};

// How far a write is pushed before the writer moves on ([engine] journal_sync).
//   Async     no sync: the kernel writes the page cache back. A record survives the process dying
//             as soon as its block is written; a host that loses power loses whatever the page
//             cache had not written back.
//   Fdatasync fdatasync() every 100 ms and before the trailer. A record older than one tick
//             survives power loss.
// Neither makes one record durable at the instant the engine writes it: the journal batches into
// 1 MiB blocks. docs/reference/journal-format.md states the guarantee.
enum class JournalSync : std::uint8_t { Async = 0, Fdatasync = 1 };
[[nodiscard]] constexpr std::string_view to_string(JournalSync s) noexcept {
  return s == JournalSync::Fdatasync ? "fdatasync" : "async";
}
// Parses the [engine] journal_sync value; false leaves `out` untouched.
[[nodiscard]] constexpr bool parse_journal_sync(std::string_view text, JournalSync& out) noexcept {
  if (text == "async") {
    out = JournalSync::Async;
    return true;
  }
  if (text == "fdatasync") {
    out = JournalSync::Fdatasync;
    return true;
  }
  return false;
}

struct JournalOptions {
  JournalSync sync = JournalSync::Async;
  // Roll over to the next part when the current file reaches this size, bytes (0: never). Each
  // part is a complete journal: it repeats the header, instrument table, configuration and
  // parameter table, and carries the same session id.
  std::size_t max_bytes = 0;
};

// Deletes `dir`/*.fmj and *.fmj.zst last modified more than `days` days ago; 0 keeps everything.
// Returns how many files were removed; a file it cannot remove is skipped and named in `error`
// (the first one only). fastmm-live's [engine] journal_retention_days goes through
// sweep_journals (core/journal_archive.hpp), which also leaves alone a part being written.
std::size_t prune_journals(const std::string& dir, int days, std::string* error = nullptr);

// The journal `path` is there, as written or compressed by the archive (`path`.zst,
// core/journal_archive.hpp). JournalReader::open opens either.
[[nodiscard]] bool journal_exists(const std::string& path);

// Background side: drains the ring into 1 MiB blocks written (pwrite) to a file reserved in
// 64 MiB extents; syncs every 100 ms (JournalSync); stop() writes the trailer and truncates.
// The file is never mapped: write-back of a shared mapping's dirty pages, and remapping it as it
// grows, interrupt every CPU the process runs on, the engine's included, to flush its TLB.
//
// Extents are reserved with posix_fallocate, so a full filesystem fails a whole extent ahead.
// failed() latches that and every other write error; fastmm-live polls it and trips the kill
// switch.
class JournalFileWriter {
 public:
  JournalFileWriter(MsgRing& ring,
                    std::string path,
                    const JournalSessionInfo& info,
                    const JournalOptions& opts = {});
  ~JournalFileWriter();
  JournalFileWriter(const JournalFileWriter&) = delete;
  JournalFileWriter& operator=(const JournalFileWriter&) = delete;

  [[nodiscard]] Result<void, JournalError> open_error() const noexcept {
    if (error_ != JournalError::Disabled) return fail(error_);
    return {};
  }
  [[nodiscard]] bool ok() const noexcept { return fd_ >= 0; }
  // A write, an extent reservation or a sync failed; the journal is incomplete from there on.
  // Safe to poll from another thread while the drain thread runs.
  [[nodiscard]] bool failed() const noexcept { return failed_.load(std::memory_order_acquire); }
  [[nodiscard]] JournalError error() const noexcept {
    return static_cast<JournalError>(error_code_.load(std::memory_order_acquire));
  }

  void start();  // spawns the drain thread
  void stop();   // joins, flushes, writes trailer, closes

  // Single-threaded driving (tests, backtest): drain the ring now; returns messages copied.
  std::size_t drain_once();
  void flush_block();  // writes the current partial block (if any)
  void sync() noexcept;

  [[nodiscard]] std::uint64_t blocks_written() const noexcept { return blocks_; }
  [[nodiscard]] std::uint64_t messages_written() const noexcept { return messages_; }
  [[nodiscard]] std::uint64_t bytes_written() const noexcept { return total_bytes_ + file_size_; }
  [[nodiscard]] const std::string& path() const noexcept { return path_; }
  [[nodiscard]] std::uint64_t parts() const noexcept { return part_ + 1; }
  // Every part written so far, in order, the first being the configured path. Read it after
  // stop(); while the drain thread runs only the entries before parts() - 1 are final.
  [[nodiscard]] std::vector<std::string> part_paths() const;
  // The path of part `n` of `base` ("runs/x.fmj" -> "runs/x.1.fmj"); part 0 is `base` itself.
  [[nodiscard]] static std::string part_path(const std::string& base, std::uint64_t n);

 private:
  void run();
  bool reserve(std::size_t bytes) noexcept;
  void append(const void* data, std::size_t len) noexcept;
  void write_trailer() noexcept;
  void close() noexcept;
  void set_failed(JournalError e) noexcept;
  bool open_part() noexcept;  // opens path_ and writes the prologue
  void rotate() noexcept;     // closes the current part and opens the next
  // Follows the engine clock (engine_ns_) through a drained record.
  void follow_clock(const EventHeader& h) noexcept;
  // Keeps an instrument the engine listed (its InstrumentList record) for the next part's table.
  void note_listed(const EventHeader& h);
  // Adds the instruments listed since the last part to the prologue's table.
  void grow_prologue();

  MsgRing& ring_;
  std::string base_path_;
  JournalOptions opts_;
  std::vector<std::byte> prologue_;  // header + tables, rewritten at the head of every part
  std::vector<Instrument> listed_;   // listed since the prologue was last built
  mutable std::mutex parts_mutex_;   // part_paths_ is read by other threads
  std::vector<std::string> part_paths_;
  std::uint64_t part_ = 0;
  std::uint64_t total_bytes_ = 0;  // bytes of the parts already closed
  std::atomic<bool> failed_{false};
  std::atomic<std::uint8_t> error_code_{static_cast<std::uint8_t>(JournalError::Disabled)};
  std::string path_;
  int fd_ = -1;
  std::size_t reserved_ = 0;                     // bytes posix_fallocate reserved
  std::size_t file_size_ = 0;                    // logical bytes written
  JournalError error_ = JournalError::Disabled;  // Disabled == no error

  std::unique_ptr<std::byte[]> block_;  // staging buffer (header + payload)
  std::uint32_t block_used_ = 0;        // payload bytes staged
  std::uint32_t block_count_ = 0;
  std::uint64_t block_seq_first_ = 0;
  std::uint64_t block_seq_last_ = 0;

  std::uint64_t blocks_ = 0;
  std::uint64_t messages_ = 0;
  Timestamp last_sync_{};
  Timestamp last_flush_{};
  std::int64_t engine_ns_ = 0;  // the engine clock as of the last record drained
  bool engine_clock_ = false;   // an EngineTimeMsg has been drained: engine_ns_ is valid

  std::thread thread_;
  std::atomic<bool> stop_{false};
  Waker wake_;  // stop() wakes the idle writer; the engine never signals it
  bool closed_ = false;
};

// Read-only mmap of a journal. Validates the header and every block's CRC; a truncated
// or corrupt tail block is discarded (truncated_tail() reports it).
class JournalReader {
 public:
  JournalReader() noexcept = default;
  ~JournalReader();
  JournalReader(const JournalReader&) = delete;
  JournalReader& operator=(const JournalReader&) = delete;
  JournalReader(JournalReader&& o) noexcept;
  JournalReader& operator=(JournalReader&& o) noexcept;

  // `path` may name a compressed journal (x.fmj.zst), and when x.fmj is not there but x.fmj.zst
  // is, the archive is read: it is decompressed into a file with no name next to it (or in
  // $TMPDIR), mapped as a journal file is.
  [[nodiscard]] Result<void, JournalError> open(const std::string& path) noexcept;

  // The header and tables of a journal that may still be written, as a private copy: no block is
  // read and no mapping of the file is kept, so the writer can shrink it (JournalTail).
  [[nodiscard]] Result<void, JournalError> open_prologue(const std::string& path) noexcept;
  // What open() found wrong, for a message: which check failed and the values it compared (empty
  // after a successful open).
  [[nodiscard]] std::string_view error_detail() const noexcept { return {detail_, detail_len_}; }
  // `e` and error_detail(), for a message.
  [[nodiscard]] std::string describe(JournalError e) const {
    std::string s(to_string(e));
    if (detail_len_ > 0) s.append(" (").append(error_detail()).append(")");
    return s;
  }

  [[nodiscard]] const JournalFileHeader& header() const noexcept { return *header_; }
  [[nodiscard]] std::uint32_t version() const noexcept { return header_->version; }
  // The v2 session settings (session_epoch, quoting_enabled, replace_venues) are present.
  [[nodiscard]] bool has_session() const noexcept {
    return header_->version >= 2 && (header_->header_flags & kHeaderSession) != 0;
  }
  // Effective configuration TOML embedded by the recording (empty: none, e.g. a v1 file).
  [[nodiscard]] std::string_view config_text() const noexcept { return config_; }
  // The strategy's parameter table, by schema index (empty: none, e.g. a v2 file).
  // `key=value` lines about the strategy (empty when none).
  [[nodiscard]] std::string_view strategy_meta() const noexcept { return meta_; }
  [[nodiscard]] std::span<const JournalParam> params() const noexcept {
    return {params_.data(), param_count_};
  }
  // Entries of the file's parameter table past this build's kJournalMaxParams: params() leaves
  // them out, so a ParamUpdate field at such an index resolves to nothing.
  [[nodiscard]] std::size_t params_dropped() const noexcept { return params_dropped_; }
  [[nodiscard]] std::span<const Instrument> instruments() const noexcept {
    return {instruments_, header_->instrument_count};
  }
  [[nodiscard]] std::size_t block_count() const noexcept { return blocks_; }
  [[nodiscard]] std::size_t message_count() const noexcept { return messages_; }
  [[nodiscard]] bool truncated_tail() const noexcept { return truncated_tail_; }
  [[nodiscard]] bool has_trailer() const noexcept { return has_trailer_; }
  [[nodiscard]] std::uint64_t last_seq() const noexcept { return last_seq_; }
  // The file was closed cleanly: it ends in a trailer and no block was discarded. Anything else
  // means the writer died or ran out of space and the tail of the session is missing.
  [[nodiscard]] bool complete() const noexcept { return has_trailer_ && !truncated_tail_; }
  // Why it is not complete, for a message; empty when complete().
  [[nodiscard]] std::string_view incomplete_reason() const noexcept {
    if (truncated_tail_) return "its last block is truncated or corrupt";
    if (!has_trailer_) return "it has no trailer, so the writer did not close it";
    return {};
  }

  // Sequential cursor over messages. next() returns nullptr at end.
  void reset() noexcept {
    cur_block_ = first_block_;
    cur_off_ = 0;
  }
  [[nodiscard]] const EventHeader* next() noexcept;
  // Past the end of what is mapped, next() returns what `pull` returns (null: the end). A reader
  // opened with open_prologue() over a journal still being written is fed this way, a record at a
  // time, as it grows (backtest/journal_follower.hpp). reset() keeps it.
  using Pull = const EventHeader* (*)(void* ctx) noexcept;
  void set_pull(Pull pull, void* ctx) noexcept {
    pull_ = pull;
    pull_ctx_ = ctx;
  }

  template <class F>
  void for_each(F&& f) noexcept {
    reset();
    while (const EventHeader* h = next()) f(h);
  }

 private:
  // Checks and reads the header and tables at map_.
  [[nodiscard]] Result<void, JournalError> parse_prologue() noexcept;
  void validate() noexcept;  // walks blocks once, sets counts / truncated flag
  [[nodiscard]] const JournalBlockHeader* block_at(std::size_t off) const noexcept;

  const std::byte* map_ = nullptr;
  std::size_t map_len_ = 0;
  const JournalFileHeader* header_ = nullptr;
  const Instrument* instruments_ = nullptr;
  std::string_view config_;
  std::string_view meta_;
  std::array<JournalParam, kJournalMaxParams> params_{};
  std::size_t param_count_ = 0;
  std::size_t params_dropped_ = 0;
  char detail_[192] = {};
  std::size_t detail_len_ = 0;
  std::size_t first_block_ = 0;
  std::size_t valid_end_ = 0;  // byte offset one past the last valid block
  std::size_t blocks_ = 0;
  std::size_t messages_ = 0;
  std::uint64_t last_seq_ = 0;
  bool truncated_tail_ = false;
  bool has_trailer_ = false;
  std::size_t cur_block_ = 0;
  std::size_t cur_off_ = 0;  // payload offset within the current block
  Pull pull_ = nullptr;
  void* pull_ctx_ = nullptr;
};

}  // namespace fastmm
