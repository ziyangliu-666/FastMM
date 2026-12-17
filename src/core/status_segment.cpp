#include "fastmm/core/status_segment.hpp"

#include "shared_file.hpp"

#include "fastmm/core/capacity.hpp"
#include "fastmm/core/engine_runner.hpp"
#include "fastmm/core/enums.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/windows.hpp"

#include <fmt/format.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>

namespace fastmm {

namespace {

// File layout: a sequence counter (odd while a write is in progress), the fixed part of the
// snapshot, the tables' room and length, then quote_room StatusQuote rows, perp_room StatusPerp
// rows and position_room StatusPosition rows. The room is set when the writer opens the file and
// does not change.
struct SegmentLayout {
  std::atomic<std::uint64_t> seq{0};
  StatusFixed data;
  std::uint32_t quote_room = 0;
  std::uint32_t perp_room = 0;
  std::uint32_t position_room = 0;
  std::uint32_t quote_count = 0;
  std::uint32_t perp_count = 0;
  std::uint32_t position_count = 0;
};

constexpr std::size_t kSegmentBytes = sizeof(SegmentLayout);
static_assert(kSegmentBytes % alignof(StatusQuote) == 0 &&
              sizeof(StatusQuote) % alignof(StatusPerp) == 0 &&
              sizeof(StatusPerp) % alignof(StatusPosition) == 0);
// The part every version shares: sequence, magic, version.
constexpr std::size_t kHeaderBytes =
    sizeof(std::uint64_t) + offsetof(StatusFixed, version) + sizeof(std::uint32_t);

[[nodiscard]] std::size_t segment_bytes(std::size_t quotes,
                                        std::size_t perps,
                                        std::size_t positions) noexcept {
  return kSegmentBytes + quotes * sizeof(StatusQuote) + perps * sizeof(StatusPerp) +
         positions * sizeof(StatusPosition);
}

// Copies the first `n` of `rows` to `at`, at most `room`; how many.
template <class T>
std::uint32_t put_rows(std::byte* at, const std::vector<T>& rows, std::size_t room) noexcept {
  const std::size_t n = std::min(rows.size(), room);
  if (n != 0) std::memcpy(at, rows.data(), n * sizeof(T));
  return static_cast<std::uint32_t>(n);
}
template <class T>
void get_rows(std::vector<T>& rows, const std::byte* at, std::size_t n) {
  rows.resize(n);
  if (n != 0) std::memcpy(rows.data(), at, n * sizeof(T));
}

std::string errno_text(const char* what) {
  return fmt::format("{}: {}", what, std::strerror(errno));
}

std::string fmt_ns(std::uint64_t ns) {
  if (ns == 0) return "-";
  if (ns < 1'000) return fmt::format("{} ns", ns);
  if (ns < 1'000'000) return fmt::format("{:.1f} us", static_cast<double>(ns) / 1e3);
  if (ns < 1'000'000'000) return fmt::format("{:.2f} ms", static_cast<double>(ns) / 1e6);
  return fmt::format("{:.2f} s", static_cast<double>(ns) / 1e9);
}

std::string_view name_of(const char* buf, std::size_t cap) {
  return std::string_view(buf, strnlen(buf, cap));
}

// "  ends 2026-11-30 01:30Z (in 3h02m00s)" while --duration has yet to end the process.
std::string planned_end(const StatusSnapshot& s) {
  if (s.ends_ns == 0 || s.state == StatusRunState::Stopped) return {};
  return fmt::format(
      "  ends {} (in {})", utc_text(s.ends_ns), duration_text(s.ends_ns - s.updated_ns));
}

// One line per [[windows]] window: open or not, and when that next changes.
void format_windows(std::string& out, const StatusSnapshot& s) {
  const std::uint32_t n = std::min<std::uint32_t>(s.window_count, kStatusMaxWindows);
  for (std::uint32_t w = 0; w < n; ++w) {
    const StatusTimeWindow& sw = s.windows[w];
    std::string next = "never again";
    if (sw.next_edge_s == 0) {
      next = "-";
    } else if (sw.next_edge_s != kNoEdge) {
      next = fmt::format("{} {} (in {})",
                         sw.open != 0 ? "closes" : "opens",
                         utc_text(sw.next_edge_s * 1'000'000'000),
                         duration_text(sw.next_edge_s * 1'000'000'000 - s.updated_ns));
    }
    fmt::format_to(std::back_inserter(out),
                   "{}{}  {}  {}  {}\n",
                   w == 0 ? "windows    " : "           ",
                   name_of(sw.name, sizeof sw.name),
                   to_string(static_cast<WindowAction>(sw.action)),
                   sw.open != 0 ? "OPEN" : "closed",
                   next);
  }
}

std::string money(std::int64_t raw) {
  char buf[48];
  const std::size_t n = Notional::from_raw(raw).to_decimal(buf);
  return std::string(buf, n);
}

// StatusSnapshot::param_last_origin (ParamUpdateMsg::Origin).
std::string_view param_origin_name(std::uint8_t origin) {
  return to_string(static_cast<ParamUpdateMsg::Origin>(origin));
}

const char* paint(bool color, std::string_view state) {
  if (!color) return "";
  if (state == "live" || state == "running") return "\x1b[32m";
  if (state == "down" || state == "stopped" || state == "STALE") return "\x1b[31m";
  return "\x1b[33m";
}
const char* reset(bool color) {
  return color ? "\x1b[0m" : "";
}

// The quote table of an engine's frame: one line per side that asks for something, works, or
// carries a note; what the strategy asked for (price x quantity), what works and in how many
// orders, the first obstacle and how long it has held, and the strategy's reason and budget.
void append_quotes(std::string& out, const StatusSnapshot& s, std::int64_t now_ns, bool color) {
  bool header = false;
  for (std::size_t k = 0; k < s.quotes.size(); ++k) {
    const StatusQuote& sq = s.quotes[k];
    for (std::size_t sd = 0; sd < 2; ++sd) {
      const LiveQuoteSide& q = sq.q.sides[sd];
      const std::string_view note = q.note.reason_view();
      if (q.desired_qty_raw == 0 && q.working_qty_raw == 0 && note.empty()) continue;
      if (!header) {
        header = true;
        fmt::format_to(std::back_inserter(out),
                       "\n{:<14} {:<4} {:>24} {:>28} {:<16} {:>9}  {}\n",
                       "quotes",
                       "side",
                       "asked px x qty",
                       "working px x qty (orders)",
                       "obstacle",
                       "for",
                       "note (budget)");
      }
      const bool stuck = q.block != QuoteBlock::Quoting && q.block != QuoteBlock::NotWanted;
      std::string obstacle(to_string(q.block));
      if (q.block == QuoteBlock::Refused) obstacle += ":" + std::string(to_string(q.reason));
      std::string budget;
      if (q.note.budget_raw != 0) budget = " (" + money(q.note.budget_raw) + ")";
      fmt::format_to(
          std::back_inserter(out),
          "{}{:<14} {:<4} {:>24} {:>28} {:<16} {:>9}  {}{}{}\n",
          stuck && color ? "\x1b[33m" : "",
          name_of(sq.symbol, sizeof sq.symbol),
          sd == 0 ? "buy" : "sell",
          q.desired_qty_raw == 0 ? std::string("-")
                                 : money(q.desired_px_raw) + " x " + money(q.desired_qty_raw),
          q.working_qty_raw == 0 ? std::string("-")
                                 : fmt::format("{} x {} ({})",
                                               money(q.working_px_raw),
                                               money(q.working_qty_raw),
                                               q.working_orders),
          obstacle,
          q.block_since_ns == 0 ? std::string("-") : duration_text(now_ns - q.block_since_ns),
          note.empty() ? std::string_view("-") : note,
          budget,
          stuck ? reset(color) : "");
    }
  }
  // The instruments in an [ab] arm or with parameters of their own.
  header = false;
  for (std::size_t k = 0; k < s.quotes.size(); ++k) {
    const LiveQuoteInstrument& q = s.quotes[k].q;
    if (q.arm == 0 && q.own_params == 0) continue;
    if (!header) {
      header = true;
      fmt::format_to(std::back_inserter(out),
                     "\n{:<14} {:<16} {:>10}{}\n",
                     "params",
                     "arm",
                     "own",
                     s.ab_test[0] == 0
                         ? std::string()
                         : "   test " + std::string(name_of(s.ab_test, sizeof s.ab_test)));
    }
    std::string arm = "-";
    if (q.arm != 0 && q.arm <= kStatusMaxArms) {
      arm = std::string(name_of(s.ab_arms[q.arm - 1], sizeof s.ab_arms[q.arm - 1]));
      if (arm.empty()) arm = "#" + std::to_string(q.arm - 1);
    }
    fmt::format_to(std::back_inserter(out),
                   "{:<14} {:<16} {:>10}\n",
                   name_of(s.quotes[k].symbol, sizeof s.quotes[k].symbol),
                   arm,
                   q.own_params);
  }
  if (s.metric_count != 0) {
    out += "\nmetrics   ";
    for (std::uint32_t k = 0; k < s.metric_count && k < kMaxStrategyMetrics; ++k)
      fmt::format_to(std::back_inserter(out),
                     " {}={}",
                     name_of(s.metrics[k].name, sizeof s.metrics[k].name),
                     s.metrics[k].value);
    out += "\n";
  }
}

std::string_view feed_state_name(std::uint8_t s) noexcept {
  switch (s) {
    case 1:
      return "down";
    case 2:
      return "snapshot";
    case 3:
      return "live";
    case 4:
      return "lost";
    default:
      return "none";
  }
}

std::string_view xdp_mode_name(std::uint8_t m) noexcept {
  switch (m) {
    case 1:
      return "zerocopy";
    case 2:
      return "native_copy";
    case 3:
      return "generic";
    default:
      return "-";
  }
}

void json_latency(std::string& out, std::string_view key, const StatusLatency& l) {
  fmt::format_to(std::back_inserter(out),
                 "\"{}\": {{\"count\": {}, \"p50_ns\": {}, \"p99_ns\": {}, \"p999_ns\": {}, "
                 "\"max_ns\": {}}}",
                 key,
                 l.count,
                 l.p50_ns,
                 l.p99_ns,
                 l.p999_ns,
                 l.max_ns);
}

// Names come from config values; escape what JSON requires.
std::string json_string(std::string_view v) {
  std::string out = "\"";
  for (const char c : v) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      out += fmt::format("\\u{:04x}", static_cast<unsigned>(c));
    } else {
      out += c;
    }
  }
  out += '"';
  return out;
}

void append_venues(std::string& out, const StatusSnapshot& s, bool color);
void append_underlyings(std::string& out, const StatusUnderlying (&u)[kStatusMaxUnderlyings]);
void json_underlyings(std::string& out, const StatusUnderlying (&u)[kStatusMaxUnderlyings]);
void append_balances(std::string& out, const StatusSnapshot& s);
void json_balances(std::string& out, const StatusSnapshot& s);
void append_perps(std::string& out, const StatusSnapshot& s);
void json_perps(std::string& out, const StatusSnapshot& s);
void json_venues(std::string& out, const StatusSnapshot& s);
std::string format_gateway_status(const StatusSnapshot& s, std::int64_t now_ns, bool color);
std::string format_gateway_json(const StatusSnapshot& s);

}  // namespace

struct StatusWriter::Segment : SegmentLayout {};
struct StatusReader::Segment : SegmentLayout {};

std::string_view to_string(StatusRunState s) noexcept {
  switch (s) {
    case StatusRunState::Starting:
      return "starting";
    case StatusRunState::Running:
      return "running";
    case StatusRunState::Stopping:
      return "stopping";
    case StatusRunState::Stopped:
      return "stopped";
  }
  return "?";
}

std::string_view to_string(StatusKind k) noexcept {
  return k == StatusKind::Gateway ? "gateway" : "engine";
}

std::string_view channel_state_name(std::uint8_t s) noexcept {
  switch (s) {
    case 0:
      return "down";
    case 1:
      return "connecting";
    case 2:
      return "live";
    case 3:
      return "stale";
    default:
      return "?";
  }
}

void set_status_name(char* dst, std::size_t capacity, std::string_view s) noexcept {
  if (capacity == 0) return;
  const std::size_t n = std::min(s.size(), capacity - 1);
  std::memcpy(dst, s.data(), n);
  std::memset(dst + n, 0, capacity - n);
}

StatusLatency to_status_latency(const LatencyStats& s) noexcept {
  return StatusLatency{s.count, s.p50, s.p99, s.p999, s.max};
}

void to_status_perp(StatusPerp& out, const LivePerp& p, std::string_view symbol) noexcept {
  set_status_name(out.symbol, symbol);
  out.venue = p.venue;
  out.valued_at_mark = p.valued_at_mark;
  out.mark_stale = p.mark_stale;
  out.funding_stale = p.funding_stale;
  out.mark_raw = p.mark_raw;
  out.index_raw = p.index_raw;
  out.funding_rate = p.funding_rate;
  out.funding_interval_ns = p.funding_interval_ns;
  out.next_funding_ns = p.next_funding_ns;
  out.open_interest_raw = p.open_interest_raw;
  out.mark_age_ns = p.mark_age_ns;
  out.funding_age_ns = p.funding_age_ns;
  out.reports = p.reports;
}

std::string status_version_mismatch(std::uint32_t version) {
  return fmt::format(
      "status segment version {} is not readable by this build (version {}); use "
      "fastmm-top from the same build as fastmm-live",
      version,
      kStatusVersion);
}

void set_status_rejects(StatusRejectCount* dst, const RejectCounts& c) {
  const auto reasons = nonzero_rejects(c);
  for (std::size_t i = 0; i < kStatusMaxRejectReasons; ++i) {
    dst[i] = StatusRejectCount{};
    if (i < reasons.size()) {
      dst[i].reason = static_cast<std::uint8_t>(reasons[i].first);
      dst[i].count = reasons[i].second;
    }
  }
}

std::string format_status_rejects(const StatusRejectCount* entries, std::uint64_t total) {
  std::string out;
  if (total == 0) return out;
  std::uint64_t shown = 0;
  for (std::size_t i = 0; i < kStatusMaxRejectReasons; ++i) {
    const StatusRejectCount& e = entries[i];
    if (e.count == 0) continue;
    fmt::format_to(std::back_inserter(out),
                   "{}{} {}",
                   out.empty() ? "" : ", ",
                   to_string(static_cast<RejectReason>(e.reason)),
                   e.count);
    shown += e.count;
  }
  if (total > shown)
    fmt::format_to(std::back_inserter(out), "{}other {}", out.empty() ? "" : ", ", total - shown);
  return out;
}

std::string utc_text(std::int64_t wall_ns) {
  const std::int64_t s = floor_div(wall_ns, std::int64_t{1'000'000'000});
  const std::int64_t day = floor_div(s, std::int64_t{86'400});
  const std::int64_t sod = s - day * 86'400;
  const CivilDate c = civil_date(day);
  const std::string seconds = sod % 60 != 0 ? fmt::format(":{:02}", sod % 60) : std::string();
  return fmt::format(
      "{:04}-{:02}-{:02} {:02}:{:02}{}Z", c.y, c.m, c.d, sod / 3600, sod / 60 % 60, seconds);
}

std::string duration_text(std::int64_t ns) {
  const std::int64_t s = std::max<std::int64_t>(ns, 0) / 1'000'000'000;
  if (s < 60) return fmt::format("{}s", s);
  if (s < 3600) return fmt::format("{}m{:02}s", s / 60, s % 60);
  return fmt::format("{}h{:02}m{:02}s", s / 3600, (s / 60) % 60, s % 60);
}

std::string default_status_path(std::string_view engine_name) {
  return fmt::format("/dev/shm/fastmm-{}.status", engine_name);
}

std::string default_gateway_status_path(std::string_view engine_name) {
  return fmt::format("/dev/shm/fastmm-{}.gw.status", engine_name);
}

StatusWriter::~StatusWriter() {
  close();
}

bool StatusWriter::open(const std::string& path, std::string* error, StatusTables tables) {
  close();
  if (tables.quotes == 0 && tables.perps == 0 && tables.positions == 0) {
    const auto n = static_cast<std::uint32_t>(max_instruments());
    tables = {n, n, 0};
  }
  const std::size_t bytes = segment_bytes(tables.quotes, tables.perps, tables.positions);
  void* p = detail::map_new_file(path, bytes, error);
  if (p == nullptr) return false;
  seg_ = new (p) Segment();  // zeroed file: a valid, empty layout
  seg_->quote_room = tables.quotes;
  seg_->perp_room = tables.perps;
  seg_->position_room = tables.positions;
  bytes_ = bytes;
  tables_ = tables;
  return true;
}

void StatusWriter::publish(const StatusSnapshot& s) noexcept {
  if (seg_ == nullptr) return;
  const std::uint64_t seq = seg_->seq.load(std::memory_order_relaxed);
  seg_->seq.store(seq + 1, std::memory_order_release);  // odd: write in progress
  std::memcpy(&seg_->data, static_cast<const StatusFixed*>(&s), sizeof(StatusFixed));
  seg_->data.magic = kStatusMagic;
  seg_->data.version = kStatusVersion;
  std::byte* at = reinterpret_cast<std::byte*>(seg_) + kSegmentBytes;
  seg_->quote_count = put_rows(at, s.quotes, tables_.quotes);
  at += std::size_t{tables_.quotes} * sizeof(StatusQuote);
  seg_->perp_count = put_rows(at, s.perps, tables_.perps);
  at += std::size_t{tables_.perps} * sizeof(StatusPerp);
  seg_->position_count = put_rows(at, s.positions, tables_.positions);
  seg_->seq.store(seq + 2, std::memory_order_release);
}

void StatusWriter::close() noexcept {
  if (seg_ == nullptr) return;
  ::munmap(seg_, bytes_);
  seg_ = nullptr;
  bytes_ = 0;
  tables_ = {};
}

StatusReader::~StatusReader() {
  close();
}

bool StatusReader::open(const std::string& path, std::string* error) {
  close();
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (error != nullptr) *error = errno_text("open");
    return false;
  }
  const off_t size = ::lseek(fd, 0, SEEK_END);
  if (size < static_cast<off_t>(kSegmentBytes)) {
    // Possibly an older, smaller layout: say so rather than "too small".
    std::uint8_t header[kHeaderBytes];
    std::uint64_t magic = 0;
    std::uint32_t version = 0;
    if (size >= static_cast<off_t>(kHeaderBytes) &&
        ::pread(fd, header, kHeaderBytes, 0) == static_cast<ssize_t>(kHeaderBytes)) {
      std::memcpy(&magic, header + sizeof(std::uint64_t), sizeof magic);
      std::memcpy(&version, header + kHeaderBytes - sizeof version, sizeof version);
    }
    const bool other_version = magic == kStatusMagic && version != kStatusVersion;
    if (other_version) refused_version_ = version;
    if (error != nullptr) {
      *error = other_version ? status_version_mismatch(version)
                             : std::string("file too small for a status segment");
    }
    ::close(fd);
    return false;
  }
  void* p = ::mmap(nullptr, static_cast<std::size_t>(size), PROT_READ, MAP_SHARED, fd, 0);
  const detail::FileId id = detail::file_id(fd);
  ::close(fd);
  if (p == MAP_FAILED) {
    if (error != nullptr) *error = errno_text("mmap");
    return false;
  }
  seg_ = static_cast<const Segment*>(p);
  bytes_ = static_cast<std::size_t>(size);
  path_ = path;
  dev_ = id.dev;
  ino_ = id.ino;
  return true;
}

bool StatusReader::read(StatusSnapshot& out) {
  if (seg_ == nullptr) return false;
  // The next session, or an upgraded one, has put its own file there.
  if (detail::replaced(path_, {dev_, ino_, static_cast<off_t>(bytes_)}) &&
      !open(std::string(path_), nullptr))
    return false;
  const auto* base = reinterpret_cast<const std::byte*>(seg_);
  for (int attempt = 0; attempt < 1000; ++attempt) {
    const std::uint64_t s1 = seg_->seq.load(std::memory_order_acquire);
    if ((s1 & 1U) != 0) continue;
    std::memcpy(static_cast<StatusFixed*>(&out), &seg_->data, sizeof(StatusFixed));
    // The room is the writer's from open() on; a file the mapping does not cover is not read.
    const std::size_t quote_room = seg_->quote_room;
    const std::size_t perp_room = seg_->perp_room;
    const std::size_t position_room = seg_->position_room;
    if (segment_bytes(quote_room, perp_room, position_room) > bytes_) return false;
    const std::byte* at = base + kSegmentBytes;
    get_rows(out.quotes, at, std::min<std::size_t>(seg_->quote_count, quote_room));
    at += quote_room * sizeof(StatusQuote);
    get_rows(out.perps, at, std::min<std::size_t>(seg_->perp_count, perp_room));
    at += perp_room * sizeof(StatusPerp);
    get_rows(out.positions, at, std::min<std::size_t>(seg_->position_count, position_room));
    if (seg_->seq.load(std::memory_order_acquire) != s1) continue;
    return out.magic == kStatusMagic && out.version == kStatusVersion && s1 != 0;
  }
  return false;
}

std::uint32_t StatusReader::segment_version() const noexcept {
  if (seg_ == nullptr) return refused_version_;
  std::uint64_t magic = 0;
  std::uint32_t version = 0;
  const auto* base = reinterpret_cast<const std::uint8_t*>(&seg_->data);
  std::memcpy(&magic, base + offsetof(StatusFixed, magic), sizeof magic);
  std::memcpy(&version, base + offsetof(StatusFixed, version), sizeof version);
  return magic == kStatusMagic ? version : 0;
}

void StatusReader::close() noexcept {
  refused_version_ = 0;
  if (seg_ == nullptr) return;
  ::munmap(const_cast<void*>(static_cast<const void*>(seg_)), bytes_);
  seg_ = nullptr;
  bytes_ = 0;
}

std::string format_status(const StatusSnapshot& s, std::int64_t now_ns, bool color) {
  if (s.kind == StatusKind::Gateway) return format_gateway_status(s, now_ns, color);
  std::string out;
  std::string_view state = to_string(s.state);
  const std::int64_t age_ns = now_ns - s.updated_ns;
  const bool stale = s.state == StatusRunState::Running && age_ns > 3'000'000'000;
  if (stale) state = "STALE";
  fmt::format_to(std::back_inserter(out),
                 "fastmm-top  engine={} strategy={} session={} pid={}{}\n",
                 name_of(s.engine_name, sizeof s.engine_name),
                 name_of(s.strategy, sizeof s.strategy),
                 s.session_id,
                 s.pid,
                 s.dry_run != 0 ? "  [dry-run]" : "");
  // The kill switch next to the state: why the global switch tripped, or that some venue is killed.
  std::string kill;
  if ((s.kill_flags & 1U) != 0) {
    kill = fmt::format("  {}KILLED ({}){}",
                       color ? "\x1b[31m" : "",
                       to_string(static_cast<KillReason>(s.kill_reason)),
                       reset(color));
  } else if (s.kill_flags != 0) {
    kill = fmt::format("  {}VENUE KILLED{}", color ? "\x1b[33m" : "", reset(color));
  }
  if (s.kill_latched != 0) {
    kill += fmt::format("  {}LATCHED{}", color ? "\x1b[31m" : "", reset(color));
  }
  if (s.flatten_state == static_cast<std::uint8_t>(FlattenState::Working)) {
    kill += fmt::format("  {}FLATTENING ({} left){}",
                        color ? "\x1b[33m" : "",
                        s.flatten_instruments_left,
                        reset(color));
  } else if (s.flatten_state == static_cast<std::uint8_t>(FlattenState::TimedOut)) {
    kill += fmt::format("  {}FLATTEN TIMED OUT ({} left){}",
                        color ? "\x1b[31m" : "",
                        s.flatten_instruments_left,
                        reset(color));
  }
  if (s.reduce_only != 0) {
    kill += fmt::format("  {}REDUCE-ONLY{}", color ? "\x1b[33m" : "", reset(color));
  } else if (s.reduce_only_instruments != 0) {
    kill += fmt::format("  {}REDUCE-ONLY ({} instruments){}",
                        color ? "\x1b[33m" : "",
                        s.reduce_only_instruments,
                        reset(color));
  }
  std::string open_windows;
  for (std::uint32_t w = 0; w < std::min<std::uint32_t>(s.window_count, kStatusMaxWindows); ++w) {
    if (s.windows[w].open == 0) continue;
    open_windows += open_windows.empty() ? "" : ",";
    open_windows += name_of(s.windows[w].name, sizeof s.windows[w].name);
  }
  if (!open_windows.empty()) {
    kill += fmt::format("  {}WINDOW {}{}", color ? "\x1b[33m" : "", open_windows, reset(color));
  }
  fmt::format_to(std::back_inserter(out),
                 "state      {}{}{}{}  uptime={}{}  updated {:.1f}s ago\n\n",
                 paint(color, state),
                 state,
                 reset(color),
                 kill,
                 duration_text(s.updated_ns - s.started_ns),
                 planned_end(s),
                 static_cast<double>(std::max<std::int64_t>(age_ns, 0)) / 1e9);
  // A dry run's orders are on paper (live/paper_venue.hpp): what the engine would have sent.
  fmt::format_to(std::back_inserter(out),
                 "engine     events={} book_updates={} {}orders={} cancels={} replaces={} fills={} "
                 "kills={} venue_kills={} kill_flags={:#x}\n",
                 s.events,
                 s.book_updates,
                 s.dry_run != 0 ? "paper " : "",
                 s.orders_sent,
                 s.cancels_sent,
                 s.replaces_sent,
                 s.fills,
                 s.kills,
                 s.venue_kills,
                 s.kill_flags);
  if (s.flatten_state != static_cast<std::uint8_t>(FlattenState::Off)) {
    fmt::format_to(std::back_inserter(out),
                   "flatten    state={} instruments_left={} orders={}\n",
                   to_string(static_cast<FlattenState>(s.flatten_state)),
                   s.flatten_instruments_left,
                   s.flatten_orders);
  }
  if (s.reduce_only_instruments != 0) {
    fmt::format_to(std::back_inserter(out),
                   "reduce     session={} venues={:#x} instruments={}\n",
                   s.reduce_only != 0 ? "on" : "off",
                   s.reduce_only_venues,
                   s.reduce_only_instruments);
  }
  format_windows(out, s);
  const auto rejects = [](std::uint64_t total, const StatusRejectCount* entries) {
    return total == 0 ? std::string("0")
                      : fmt::format("{} ({})", total, format_status_rejects(entries, total));
  };
  fmt::format_to(std::back_inserter(out),
                 "rejects    risk_rejects={} venue_rejects={} balance_withheld={}\n",
                 rejects(s.risk_rejects, s.risk_reject_reasons),
                 rejects(s.venue_rejects, s.venue_reject_reasons),
                 s.balance_withheld);
  if (s.capacity_priced_out != 0 || s.capacity_observed != 0) {
    fmt::format_to(std::back_inserter(out),
                   "capacity   priced_out={} observed={}\n",
                   s.capacity_priced_out,
                   s.capacity_observed);
  }
  // Only after a private-stream outage: fills booked from a cumulative quantity at the order's
  // price, until an execution names them.
  if (s.estimated_fills != 0 || s.estimates_forgotten != 0) {
    fmt::format_to(std::back_inserter(out),
                   "estimates  fills={} pending={} forgotten={}\n",
                   s.estimated_fills,
                   s.estimates_pending,
                   s.estimates_forgotten);
  }
  if (s.store_enabled != 0 && (s.store_errors != 0 || s.store_dropped != 0)) {
    fmt::format_to(std::back_inserter(out),
                   "store      rows={} errors={} dropped={}\n",
                   s.store_rows,
                   s.store_errors,
                   s.store_dropped);
  }
  fmt::format_to(std::back_inserter(out),
                 "pnl        realized={} unrealized={} fees={} carried={} budget_used={}\n\n",
                 money(s.realized_pnl_raw),
                 money(s.unrealized_pnl_raw),
                 money(s.fees_raw),
                 money(s.pnl_carry_raw),
                 money(s.pnl_carry_raw + s.realized_pnl_raw + s.unrealized_pnl_raw - s.fees_raw));
  if (s.risk_tokens >= 0) {
    fmt::format_to(std::back_inserter(out),
                   "risk bucket tokens={} of burst={} at {}/s{}\n\n",
                   s.risk_tokens,
                   s.risk_burst != 0 ? s.risk_burst : s.risk_orders_per_sec,
                   s.risk_orders_per_sec,
                   s.risk_tokens == 0 ? fmt::format("  EMPTY, next in {:.1f} ms",
                                                    static_cast<double>(s.risk_token_wait_ns) / 1e6)
                                      : std::string());
  }
  if (s.param_updates != 0 || s.param_control_published != 0) {
    const std::string_view source = name_of(s.param_last_source, sizeof s.param_last_source);
    fmt::format_to(std::back_inserter(out),
                   "params     applied={} last_seq={} origin={} source={} {:.1f}s ago  "
                   "control published={} applied={}{}\n\n",
                   s.param_updates,
                   s.param_last_seq,
                   param_origin_name(s.param_last_origin),
                   source.empty() ? std::string_view("-") : source,
                   s.param_last_ns == 0 ? 0.0 : static_cast<double>(now_ns - s.param_last_ns) / 1e9,
                   s.param_control_published,
                   s.param_control_applied,
                   s.param_control_published > s.param_control_applied ? "  PENDING" : "");
  }
  if (s.lanes.pools != 0) {
    const LaneStatus& l = s.lanes;
    fmt::format_to(std::back_inserter(out),
                   "transfers  pools={} sweeping={} dry_run={} breaker={} in_flight={} held={:.2f} "
                   "hour={} day={} requested={} planned={} done={} by_flows={} failed={} "
                   "unknown={} late={} trips={} blocked={} moved={:.2f}\n\n",
                   l.pools,
                   l.sweeping,
                   l.dry_run,
                   to_string(static_cast<BreakerState>(l.breaker)),
                   l.in_flight,
                   static_cast<double>(l.held_value_raw) / 1e8,
                   l.used_hour,
                   l.used_day,
                   l.requested,
                   l.planned,
                   l.done,
                   l.done_by_flows,
                   l.failed,
                   l.unknown,
                   l.late,
                   l.trips,
                   l.blocked,
                   static_cast<double>(l.moved_value_raw) / 1e8);
  }
  if (s.treasury.pools != 0) {
    const StatusTreasury& t = s.treasury;
    fmt::format_to(std::back_inserter(out),
                   "treasury   pools={} in_flight={} sent={} done={} failed={} timed_out={} "
                   "limited={} dry_run_plans={} errors={}\n\n",
                   t.pools,
                   t.in_flight,
                   t.sent,
                   t.done,
                   t.failed,
                   t.timed_out,
                   t.limited,
                   t.dry_run_plans,
                   t.errors);
  }
  append_underlyings(out, s.underlyings);
  append_balances(out, s);
  append_perps(out, s);
  fmt::format_to(std::back_inserter(out),
                 "{:<12} {:>10} {:>10} {:>10} {:>10} {:>10}\n",
                 "latency",
                 "count",
                 "p50",
                 "p99",
                 "p99.9",
                 "max");
  for (std::size_t i = 0; i < static_cast<std::size_t>(LatencyInterval::Count); ++i) {
    const StatusLatency& l = s.latency[i];
    fmt::format_to(std::back_inserter(out),
                   "{:<12} {:>10} {:>10} {:>10} {:>10} {:>10}\n",
                   to_string(static_cast<LatencyInterval>(i)),
                   l.count,
                   fmt_ns(l.p50_ns),
                   fmt_ns(l.p99_ns),
                   fmt_ns(l.p999_ns),
                   fmt_ns(l.max_ns));
  }
  append_venues(out, s, color);
  append_quotes(out, s, now_ns, color);
  return out;
}

namespace {

// The venue table and the multicast feeds, of an engine's snapshot or a gateway's.
void append_venues(std::string& out, const StatusSnapshot& s, bool color) {
  fmt::format_to(std::back_inserter(out),
                 "\n{:<14} {:<10} {:<10} {:<10} {:>7} {:>9} {:>7} {:>8} {:>8} {:>9} {:>6} {:>7} "
                 "{:>9} {:>10} {:>10} {:>10} {}\n",
                 "venue",
                 "md",
                 "user",
                 "order",
                 "books",
                 "md_msgs",
                 "resyncs",
                 "orders",
                 "cancels",
                 "events",
                 "reconn",
                 "rest_er",
                 "clock_ms",
                 "wire_t2t50",
                 "t2t99_1m",
                 "t2t99_1h",
                 "kill");
  const std::size_t n = std::min<std::size_t>(s.venue_count, kStatusMaxVenues);
  for (std::size_t i = 0; i < n; ++i) {
    const StatusVenue& v = s.venues[i];
    const auto chan = [&](std::uint8_t c) {
      const std::string_view name = channel_state_name(c);
      return fmt::format("{}{:<10}{}", paint(color, name), name, reset(color));
    };
    // A killed venue shows the reason it was tripped for; a live one "-".
    const std::string venue_kill =
        v.killed != 0 ? fmt::format("{}{}{}",
                                    color ? "\x1b[31m" : "",
                                    to_string(static_cast<KillReason>(v.kill_reason)),
                                    reset(color))
                      : std::string("-");
    fmt::format_to(std::back_inserter(out),
                   "{:<14} {} {} {} {:>7} {:>9} {:>7} {:>8} {:>8} {:>9} {:>6} {:>7} {:>9} {:>10} "
                   "{:>10} {:>10} "
                   "{}\n",
                   name_of(v.name, sizeof v.name),
                   chan(v.md),
                   chan(v.user),
                   chan(v.order),
                   fmt::format("{}/{}", v.books_synced, v.books_total),
                   v.md_messages,
                   v.resyncs,
                   v.orders_sent,
                   v.cancels_sent,
                   v.order_events,
                   v.reconnects,
                   v.rest_errors,
                   v.clock_offset_ms,
                   fmt_ns(v.wire_tick_to_trade.p50_ns),
                   fmt_ns(v.wire_tick_to_trade_1m.p99_ns),
                   fmt_ns(v.wire_tick_to_trade_1h.p99_ns),
                   venue_kill);
  }
  // Order budgets: one line per venue whose connector published one or refused an order. These
  // are request counts in a time window against what the connector admits (and the venue's limit
  // in parentheses), not open orders.
  bool budget_header = false;
  for (std::size_t i = 0; i < n; ++i) {
    const StatusVenue& v = s.venues[i];
    const std::uint64_t refused = v.refused_weight + v.refused_orders_10s + v.refused_orders_1m +
                                  v.refused_orders_1d + v.refused_paused;
    if (v.budget_known == 0 && refused == 0) continue;
    if (!budget_header) {
      budget_header = true;
      fmt::format_to(std::back_inserter(out),
                     "\n{:<14} {:>16} {:>16} {:>18} {:>18}  {}\n",
                     "order budget",
                     "orders 10s",
                     "orders 1m",
                     "orders 1d",
                     "weight",
                     "refused weight/10s/1m/1d/paused");
    }
    const auto win = [](const StatusWindow& w) {
      if (w.limit == 0) return std::string("-");
      return fmt::format("{}/{} ({})", w.used, w.admits, w.limit);
    };
    fmt::format_to(std::back_inserter(out),
                   "{}{:<14} {:>16} {:>16} {:>18} {:>18}  {}/{}/{}/{}/{}{}{}\n",
                   v.budget_paused != 0 && color ? "\x1b[31m" : "",
                   name_of(v.name, sizeof v.name),
                   win(v.orders_10s),
                   win(v.orders_1m),
                   win(v.orders_1d),
                   win(v.weight),
                   v.refused_weight,
                   v.refused_orders_10s,
                   v.refused_orders_1m,
                   v.refused_orders_1d,
                   v.refused_paused,
                   v.budget_paused != 0 ? "  PAUSED" : "",
                   v.budget_paused != 0 ? reset(color) : "");
  }
  // Fill audits: one line per venue that ran one.
  bool audit_header = false;
  for (std::size_t i = 0; i < n; ++i) {
    const StatusVenue& v = s.venues[i];
    if (v.fill_audits == 0 && v.fill_audit_failures == 0) continue;
    if (!audit_header) {
      audit_header = true;
      fmt::format_to(std::back_inserter(out),
                     "\n{:<14} {:>7} {:>8} {:>8} {:>8} {:>8} {:>8}\n",
                     "fill audit",
                     "audits",
                     "failed",
                     "missing",
                     "phantom",
                     "differ",
                     "twice");
    }
    const bool bad = v.fill_audit_missing + v.fill_audit_phantom + v.fill_audit_mismatched +
                         v.fill_audit_duplicates !=
                     0;
    fmt::format_to(std::back_inserter(out),
                   "{}{:<14} {:>7} {:>8} {:>8} {:>8} {:>8} {:>8}{}\n",
                   bad && color ? "\x1b[31m" : "",
                   name_of(v.name, sizeof v.name),
                   v.fill_audits,
                   v.fill_audit_failures,
                   v.fill_audit_missing,
                   v.fill_audit_phantom,
                   v.fill_audit_mismatched,
                   v.fill_audit_duplicates,
                   bad ? reset(color) : "");
  }
  // Multicast feeds: one line per venue that has one.
  bool feed_header = false;
  for (std::size_t i = 0; i < n; ++i) {
    const StatusVenue& v = s.venues[i];
    const StatusFeed& f = v.feed;
    if (f.state == 0) continue;
    if (!feed_header) {
      feed_header = true;
      fmt::format_to(std::back_inserter(out),
                     "\n{:<14} {:<9} {:<18} {:>10} {:>10} {:>10} {:>9} {:>6} {:>8} {:>8} {:>6} "
                     "{:>7} {:>10} {:>10}\n",
                     "feed",
                     "state",
                     "rx",
                     "packets",
                     "pkts_a",
                     "pkts_b",
                     "skew_max",
                     "gaps",
                     "recov",
                     "lost",
                     "snaps",
                     "reorder",
                     "k2t0_p50",
                     "k2t0_p99");
    }
    const std::string_view fstate = feed_state_name(f.state);
    const std::string rx = f.backend == 1   ? fmt::format("af_xdp/{}", xdp_mode_name(f.xdp_mode))
                           : f.backend == 2 ? std::string("dpdk")
                           : f.backend == 3 ? std::string("af_packet")
                                            : std::string("kernel");
    const std::int64_t skew = std::max(f.line_skew_max_ns[0], f.line_skew_max_ns[1]);
    fmt::format_to(std::back_inserter(out),
                   "{:<14} {}{:<9}{} {:<18} {:>10} {:>10} {:>10} {:>9} {:>6} {:>8} {:>8} {:>6} "
                   "{:>7} {:>10} {:>10}\n",
                   name_of(v.name, sizeof v.name),
                   paint(color, fstate),
                   fstate,
                   reset(color),
                   rx,
                   f.packets,
                   f.line_packets[0],
                   f.line_packets[1],
                   fmt_ns(static_cast<std::uint64_t>(std::max<std::int64_t>(skew, 0))),
                   f.gaps,
                   f.recovered,
                   f.unrecovered,
                   f.snapshot_recoveries,
                   f.reorder_high_water,
                   fmt_ns(f.kernel_to_t0.p50_ns),
                   fmt_ns(f.kernel_to_t0.p99_ns));
    if (f.backend == 1) {
      fmt::format_to(std::back_inserter(out),
                     "{:<14} xdp rx_dropped={} rx_invalid_descs={} rx_ring_full={} "
                     "fill_ring_empty={} fallback={}\n",
                     "",
                     f.xdp_rx_dropped,
                     f.xdp_rx_invalid_descs,
                     f.xdp_rx_ring_full,
                     f.xdp_fill_ring_empty,
                     f.xdp_fallback);
    } else if (f.backend == 3) {
      fmt::format_to(
          std::back_inserter(out), "{:<14} af_packet ring_dropped={}\n", "", f.xdp_rx_dropped);
    }
  }
}

std::string qty_text(std::int64_t raw) {
  char buf[48];
  const std::size_t n = Qty::from_raw(raw).to_decimal(buf);
  return std::string(buf, n);
}

std::string limit_text(std::int64_t raw) {
  return raw > 0 ? money(raw) : std::string("off");
}

// One line per underlying, followed by a blank line; nothing without any.
void append_underlyings(std::string& out, const StatusUnderlying (&u)[kStatusMaxUnderlyings]) {
  bool any = false;
  for (const StatusUnderlying& e : u) {
    if (e.name[0] == '\0') continue;
    any = true;
    fmt::format_to(std::back_inserter(out),
                   "underlying {} net={} max_net={}\n",
                   name_of(e.name, sizeof e.name),
                   e.known != 0 ? qty_text(e.net_raw) : std::string("unknown (no mark)"),
                   e.max_net_raw > 0 ? qty_text(e.max_net_raw) : std::string("off"));
  }
  if (any) out += "\n";
}

// "underlyings": [{"name": "BTC", "net": 0.3, "known": true, "max_net": 0.5}]
void json_underlyings(std::string& out, const StatusUnderlying (&u)[kStatusMaxUnderlyings]) {
  out += "\"underlyings\": [";
  bool first = true;
  for (const StatusUnderlying& e : u) {
    if (e.name[0] == '\0') continue;
    fmt::format_to(std::back_inserter(out),
                   "{}{{\"name\": {}, \"net\": {}, \"known\": {}, \"max_net\": {}}}",
                   first ? "" : ", ",
                   json_string(name_of(e.name, sizeof e.name)),
                   qty_text(e.net_raw),
                   e.known != 0,
                   qty_text(e.max_net_raw));
    first = false;
  }
  out += "]";
}

std::string_view balance_venue(const StatusSnapshot& s, const StatusBalance& b) {
  return b.venue < kStatusMaxVenues ? name_of(s.venues[b.venue].name, sizeof s.venues[0].name)
                                    : std::string_view("?");
}

// One line per reported balance, followed by a blank line; nothing without any.
void append_balances(std::string& out, const StatusSnapshot& s) {
  bool any = false;
  const std::size_t n = std::min<std::size_t>(s.balance_count, kStatusMaxBalances);
  for (std::size_t i = 0; i < n; ++i) {
    const StatusBalance& b = s.balances[i];
    if (b.known == 0) continue;
    any = true;
    fmt::format_to(std::back_inserter(out),
                   "balance    {} {}{} free={} locked={} total={}",
                   balance_venue(s, b),
                   name_of(b.asset, sizeof b.asset),
                   b.account != 0 ? " (account)" : "",
                   qty_text(b.free_raw),
                   qty_text(b.locked_raw),
                   qty_text(b.total_raw));
    if (b.equity_raw != b.total_raw || b.maintenance_raw != 0)
      fmt::format_to(std::back_inserter(out),
                     " equity={} maintenance={}",
                     qty_text(b.equity_raw),
                     qty_text(b.maintenance_raw));
    out += "\n";
  }
  if (any) out += "\n";
}

// "balances": [{"venue": "binance", "asset": "USDT", "account": false, "known": true,
// "free": 10.5, "locked": 0, "total": 10.5, "equity": 10.5, "maintenance": 0, "as_of_ns": ...}]
void json_balances(std::string& out, const StatusSnapshot& s) {
  out += "\"balances\": [";
  const std::size_t n = std::min<std::size_t>(s.balance_count, kStatusMaxBalances);
  for (std::size_t i = 0; i < n; ++i) {
    const StatusBalance& b = s.balances[i];
    fmt::format_to(std::back_inserter(out),
                   "{}{{\"venue\": {}, \"asset\": {}, \"account\": {}, \"known\": {}, "
                   "\"free\": {}, \"locked\": {}, \"total\": {}, \"equity\": {}, "
                   "\"maintenance\": {}, \"as_of_ns\": {}}}",
                   i == 0 ? "" : ", ",
                   json_string(balance_venue(s, b)),
                   json_string(name_of(b.asset, sizeof b.asset)),
                   b.account != 0,
                   b.known != 0,
                   qty_text(b.free_raw),
                   qty_text(b.locked_raw),
                   qty_text(b.total_raw),
                   qty_text(b.equity_raw),
                   qty_text(b.maintenance_raw),
                   b.as_of_ns);
  }
  out += "]";
}

// One line per derivative in the perp table, followed by a blank line; nothing without any.
void append_perps(std::string& out, const StatusSnapshot& s) {
  const std::size_t n = s.perps.size();
  if (n == 0) return;
  for (std::size_t i = 0; i < n; ++i) {
    const StatusPerp& p = s.perps[i];
    const std::string_view venue = p.venue < kStatusMaxVenues
                                       ? name_of(s.venues[p.venue].name, sizeof s.venues[0].name)
                                       : std::string_view("?");
    fmt::format_to(std::back_inserter(out),
                   "perp       {} {} mark={}{}{} index={}",
                   venue,
                   name_of(p.symbol, sizeof p.symbol),
                   qty_text(p.mark_raw),
                   p.mark_stale != 0 ? " (stale)" : "",
                   p.valued_at_mark != 0 ? " (valued)" : "",
                   qty_text(p.index_raw));
    if (p.funding_age_ns >= 0) {
      fmt::format_to(std::back_inserter(out),
                     " funding={:.4f}bp/{}h{}",
                     p.funding_rate * 1e4,
                     p.funding_interval_ns / 3'600'000'000'000,
                     p.funding_stale != 0 ? " (stale)" : "");
    }
    out += "\n";
  }
  out += "\n";
}

// "perps": [{"venue": "okx", "symbol": "BTC-USDT-SWAP", "mark": 64000.1, "index": 64010.2,
// "funding_rate": 0.0001, "funding_interval_ns": ..., "next_funding_ns": ..., "open_interest": ..,
// "mark_age_ns": .., "funding_age_ns": .., "mark_stale": false, "funding_stale": false,
// "valued_at_mark": true, "reports": ..}]
void json_perps(std::string& out, const StatusSnapshot& s) {
  out += "\"perps\": [";
  const std::size_t n = s.perps.size();
  for (std::size_t i = 0; i < n; ++i) {
    const StatusPerp& p = s.perps[i];
    const std::string_view venue = p.venue < kStatusMaxVenues
                                       ? name_of(s.venues[p.venue].name, sizeof s.venues[0].name)
                                       : std::string_view("?");
    fmt::format_to(std::back_inserter(out),
                   "{}{{\"venue\": {}, \"symbol\": {}, \"mark\": {}, \"index\": {}, "
                   "\"funding_rate\": {}, \"funding_interval_ns\": {}, \"next_funding_ns\": {}, "
                   "\"open_interest\": {}, \"mark_age_ns\": {}, \"funding_age_ns\": {}, "
                   "\"mark_stale\": {}, \"funding_stale\": {}, \"valued_at_mark\": {}, "
                   "\"reports\": {}}}",
                   i == 0 ? "" : ", ",
                   json_string(venue),
                   json_string(name_of(p.symbol, sizeof p.symbol)),
                   qty_text(p.mark_raw),
                   qty_text(p.index_raw),
                   p.funding_rate,
                   p.funding_interval_ns,
                   p.next_funding_ns,
                   qty_text(p.open_interest_raw),
                   p.mark_age_ns,
                   p.funding_age_ns,
                   p.mark_stale != 0,
                   p.funding_stale != 0,
                   p.valued_at_mark != 0,
                   p.reports);
  }
  out += "]";
}

// "0", or "5 (GatewayRateLimit 3, GatewayOpenNotional 2)".
std::string refusals_text(const std::uint64_t (&r)[kStatusGatewayRefusals]) {
  std::uint64_t total = 0;
  std::string reasons;
  for (std::size_t i = 0; i < kStatusGatewayRefusals; ++i) {
    if (r[i] == 0) continue;
    total += r[i];
    fmt::format_to(std::back_inserter(reasons),
                   "{}{} {}",
                   reasons.empty() ? "" : ", ",
                   to_string(kStatusGatewayRefusalReasons[i]),
                   r[i]);
  }
  return total == 0 ? std::string("0") : fmt::format("{} ({})", total, reasons);
}

std::string_view venue_name(const StatusSnapshot& s, std::uint8_t v) {
  return v < kStatusMaxVenues ? name_of(s.venues[v].name, sizeof s.venues[v].name)
                              : std::string_view("?");
}

// "sim:BTCUSDT,sim:ETHUSDT": the instruments an attachment trades.
std::string owned_instruments(const StatusSnapshot& s, std::size_t attachment) {
  std::string out;
  for (const StatusPosition& p : s.positions) {
    if (!p.traded_by(attachment)) continue;
    fmt::format_to(std::back_inserter(out),
                   "{}{}:{}",
                   out.empty() ? "" : ",",
                   venue_name(s, p.venue),
                   name_of(p.symbol, sizeof p.symbol));
  }
  return out;
}

std::string format_gateway_status(const StatusSnapshot& s, std::int64_t now_ns, bool color) {
  const StatusGateway& g = s.gateway;
  std::string out;
  auto it = std::back_inserter(out);
  std::string_view state = to_string(s.state);
  const std::int64_t age_ns = now_ns - s.updated_ns;
  if (s.state == StatusRunState::Running && age_ns > 3'000'000'000) state = "STALE";
  fmt::format_to(it,
                 "fastmm-top  gateway={} pid={}{}\n",
                 name_of(s.engine_name, sizeof s.engine_name),
                 s.pid,
                 s.dry_run != 0 ? "  [dry-run]" : "");
  std::string kill;
  if (g.kill_active != 0) {
    kill = fmt::format("  {}ACCOUNT KILLED ({}){}",
                       color ? "\x1b[31m" : "",
                       to_string(static_cast<KillReason>(s.kill_reason)),
                       reset(color));
  }
  if (s.kill_latched != 0)
    kill += fmt::format("  {}LATCHED{}", color ? "\x1b[31m" : "", reset(color));
  fmt::format_to(it,
                 "state      {}{}{}{}  uptime={}{}  updated {:.1f}s ago\n\n",
                 paint(color, state),
                 state,
                 reset(color),
                 kill,
                 duration_text(s.updated_ns - s.started_ns),
                 planned_end(s),
                 static_cast<double>(std::max<std::int64_t>(age_ns, 0)) / 1e9);
  fmt::format_to(it,
                 "account    net_pnl={} realized={} unrealized={} fees={} carried={} "
                 "gross_exposure={} net_exposure={}\n",
                 money(g.net_pnl_raw),
                 money(s.realized_pnl_raw),
                 money(s.unrealized_pnl_raw),
                 money(s.fees_raw),
                 money(s.pnl_carry_raw),
                 money(g.gross_raw),
                 money(g.net_raw));
  fmt::format_to(it,
                 "limits     max_loss={} max_gross_notional={} max_net_notional={} "
                 "max_open_notional={}\n\n",
                 limit_text(g.max_loss_raw),
                 limit_text(g.max_gross_raw),
                 limit_text(g.max_net_raw),
                 limit_text(g.max_open_notional_raw));
  append_underlyings(out, g.underlyings);
  append_balances(out, s);
  append_perps(out, s);

  const std::size_t na = std::min<std::size_t>(g.attachment_count, kStatusMaxAttachments);
  fmt::format_to(it,
                 "{:<10} {:>5} {:<20} {:>8} {:>9} {:>10} {:<24} {}\n",
                 "attachment",
                 "epoch",
                 "engine",
                 "pid",
                 "up",
                 "md_dropped",
                 "refused",
                 "instruments");
  if (na == 0) out += "(none attached)\n";
  for (std::size_t i = 0; i < na; ++i) {
    const StatusAttachment& a = g.attachments[i];
    fmt::format_to(it,
                   "{:<10} {:>5} {:<20} {:>8} {:>9} {:>10} {:<24} {}\n",
                   a.id,
                   a.epoch,
                   name_of(a.engine, sizeof a.engine),
                   a.pid,
                   duration_text(s.updated_ns - a.attached_ns),
                   a.md_dropped,
                   refusals_text(a.refused),
                   owned_instruments(s, i));
  }

  // The instruments with a position or a strategy trading them. A shared one shows how many trade
  // it, what no strategy holds and, when the account differs from the strategies' part plus that,
  // by how much.
  fmt::format_to(it, "\n{:<14} {:<20} {:>20} {:>6}\n", "position", "instrument", "qty", "owner");
  const std::size_t np = s.positions.size();
  for (std::size_t i = 0; i < np; ++i) {
    const StatusPosition& p = s.positions[i];
    if (p.qty_raw == 0 && p.traders == 0 && p.unattributed_raw == 0 && p.unexplained_raw == 0)
      continue;
    std::string owner = p.owner_epoch != 0 ? std::to_string(p.owner_epoch) : std::string("-");
    if (p.shared != 0) owner = fmt::format("shared x{}", p.traders);
    fmt::format_to(it,
                   "{:<14} {:<20} {:>20} {:>6}",
                   venue_name(s, p.venue),
                   name_of(p.symbol, sizeof p.symbol),
                   qty_text(p.qty_raw),
                   owner);
    if (p.shared != 0) {
      fmt::format_to(it, "  unattributed={}", qty_text(p.unattributed_raw));
      if (p.unexplained_raw != 0)
        fmt::format_to(it,
                       "  {}UNEXPLAINED={}{}",
                       color ? "\x1b[31m" : "",
                       qty_text(p.unexplained_raw),
                       reset(color));
    }
    out += '\n';
  }

  append_venues(out, s, color);

  fmt::format_to(it,
                 "\n{:<14} {:>10} {:>10} {:>9} {:>10} {:>9} {:>7} {:>8} {:>10} {}\n",
                 "routing",
                 "md_discard",
                 "ord_discard",
                 "unrouted",
                 "gw_cancels",
                 "untracked",
                 "stale",
                 "skipped",
                 "books_lost",
                 "refused");
  const std::size_t nv = std::min<std::size_t>(s.venue_count, kStatusMaxVenues);
  for (std::size_t i = 0; i < nv; ++i) {
    const StatusGatewayVenue& v = g.venues[i];
    fmt::format_to(it,
                   "{:<14} {:>10} {:>10} {:>9} {:>10} {:>9} {:>7} {:>8} {:>10} {}\n",
                   name_of(s.venues[i].name, sizeof s.venues[i].name),
                   v.md_discarded,
                   v.order_discarded,
                   v.unrouted,
                   v.gateway_cancels,
                   v.untracked,
                   v.stale_replays,
                   v.account_skipped,
                   v.account_md_lost,
                   refusals_text(v.refused));
  }
  return out;
}

void json_quotes(std::string& out, const StatusSnapshot& s) {
  const auto it = std::back_inserter(out);
  out += "\"quotes\": [";
  for (std::size_t k = 0; k < s.quotes.size(); ++k) {
    const StatusQuote& sq = s.quotes[k];
    const LiveQuoteInstrument& q = sq.q;
    if (k != 0) out += ", ";
    fmt::format_to(it,
                   "{{\"symbol\": {}, \"venue\": {}, \"position\": \"{}\", \"avg_px\": \"{}\", "
                   "\"realized\": \"{}\", \"unrealized\": \"{}\", \"mid\": \"{}\", "
                   "\"reduce_only\": {}, \"arm\": {}, \"own_params\": {}, \"home\": {}, "
                   "\"pieces\": {}",
                   json_string(name_of(sq.symbol, sizeof sq.symbol)),
                   q.venue,
                   money(q.position_raw),
                   money(q.avg_px_raw),
                   money(q.realized_raw),
                   money(q.unrealized_raw),
                   money(q.mid_raw),
                   q.reduce_only != 0,
                   q.arm == 0 || q.arm > kStatusMaxArms
                       ? std::string("null")
                       : json_string(name_of(s.ab_arms[q.arm - 1], sizeof s.ab_arms[q.arm - 1])),
                   q.own_params,
                   q.home == 0xFF ? std::string("null") : std::to_string(q.home),
                   q.pieces);
    for (std::size_t sd = 0; sd < 2; ++sd) {
      const LiveQuoteSide& x = q.sides[sd];
      fmt::format_to(
          it,
          ", \"{}\": {{\"asked_px\": \"{}\", \"asked_qty\": \"{}\", \"asked_levels\": {}, "
          "\"working_px\": \"{}\", \"working_qty\": \"{}\", \"working_orders\": {}, "
          "\"account_qty\": [",
          sd == 0 ? "buy" : "sell",
          money(x.desired_px_raw),
          money(x.desired_qty_raw),
          x.desired_levels,
          money(x.working_px_raw),
          money(x.working_qty_raw),
          x.working_orders);
      // Up to the last account with leaves (the primary at least): the pool's accounts in order.
      std::size_t accounts = 1;
      for (std::size_t a = 0; a < kQuoteDiagAccounts; ++a) {
        if (x.account_qty_raw[a] != 0) accounts = a + 1;
      }
      for (std::size_t a = 0; a < accounts; ++a)
        fmt::format_to(it, "{}\"{}\"", a == 0 ? "" : ", ", money(x.account_qty_raw[a]));
      fmt::format_to(it,
                     "], \"obstacle\": \"{}\", \"refusal\": \"{}\", \"since_ns\": {}, "
                     "\"note\": {}, \"budget\": \"{}\", \"note_ns\": {}}}",
                     to_string(x.block),
                     to_string(x.reason),
                     x.block_since_ns,
                     json_string(x.note.reason_view()),
                     money(x.note.budget_raw),
                     x.note.set_ns);
    }
    out += "}";
  }
  out += "], \"metrics\": {";
  for (std::uint32_t k = 0; k < s.metric_count && k < kMaxStrategyMetrics; ++k) {
    if (k != 0) out += ", ";
    fmt::format_to(it,
                   "{}: {}",
                   json_string(name_of(s.metrics[k].name, sizeof s.metrics[k].name)),
                   s.metrics[k].value);
  }
  out += "}";
}

}  // namespace

std::string format_status_json(const StatusSnapshot& s) {
  if (s.kind == StatusKind::Gateway) return format_gateway_json(s);
  std::string out;
  auto it = std::back_inserter(out);
  fmt::format_to(it,
                 "{{\"kind\": \"engine\", \"version\": {}, \"pid\": {}, \"session_id\": {}, "
                 "\"state\": \"{}\", \"ends_ns\": {}, "
                 "\"engine\": {}, \"strategy\": {}, \"events\": {}, \"book_updates\": {}, "
                 "\"orders_sent\": {}, \"cancels_sent\": {}, \"replaces_sent\": {}, \"fills\": {}, "
                 "\"risk_rejects\": {}, \"venue_rejects\": {}, \"balance_withheld\": {}, "
                 "\"estimates\": {{\"fills\": {}, \"pending\": {}, \"forgotten\": {}}}, "
                 "\"capacity\": {{\"priced_out\": {}, \"observed\": {}}}, "
                 "\"store\": {{\"enabled\": {}, \"rows\": {}, \"errors\": {}, \"dropped\": {}}}, "
                 "\"kill_flags\": {}, "
                 "\"kill_reason\": \"{}\", \"kill_latched\": {}, \"pnl_carry_raw\": {}, "
                 "\"flatten_state\": \"{}\", \"flatten_instruments_left\": {}, "
                 "\"flatten_orders\": {}, "
                 "\"reduce_only\": {{\"session\": {}, \"venues\": {}, \"instruments\": {}}}, "
                 "\"risk_bucket\": {{\"tokens\": {}, \"wait_ns\": {}, \"orders_per_sec\": {}, "
                 "\"burst\": {}}}, "
                 "\"params\": {{\"applied\": {}, \"last_seq\": {}, \"last_ns\": {}, "
                 "\"last_origin\": \"{}\", \"last_source\": {}, \"control_published\": {}, "
                 "\"control_applied\": {}, \"pending\": {}}}, \"latency\": {{",
                 s.version,
                 s.pid,
                 s.session_id,
                 to_string(s.state),
                 s.ends_ns,
                 json_string(name_of(s.engine_name, sizeof s.engine_name)),
                 json_string(name_of(s.strategy, sizeof s.strategy)),
                 s.events,
                 s.book_updates,
                 s.orders_sent,
                 s.cancels_sent,
                 s.replaces_sent,
                 s.fills,
                 s.risk_rejects,
                 s.venue_rejects,
                 s.balance_withheld,
                 s.estimated_fills,
                 s.estimates_pending,
                 s.estimates_forgotten,
                 s.capacity_priced_out,
                 s.capacity_observed,
                 s.store_enabled != 0,
                 s.store_rows,
                 s.store_errors,
                 s.store_dropped,
                 s.kill_flags,
                 to_string(static_cast<KillReason>(s.kill_reason)),
                 s.kill_latched != 0,
                 s.pnl_carry_raw,
                 to_string(static_cast<FlattenState>(s.flatten_state)),
                 s.flatten_instruments_left,
                 s.flatten_orders,
                 s.reduce_only != 0,
                 s.reduce_only_venues,
                 s.reduce_only_instruments,
                 s.risk_tokens,
                 s.risk_token_wait_ns,
                 s.risk_orders_per_sec,
                 s.risk_burst,
                 s.param_updates,
                 s.param_last_seq,
                 s.param_last_ns,
                 param_origin_name(s.param_last_origin),
                 json_string(name_of(s.param_last_source, sizeof s.param_last_source)),
                 s.param_control_published,
                 s.param_control_applied,
                 s.param_control_published > s.param_control_applied);
  for (std::size_t i = 0; i < static_cast<std::size_t>(LatencyInterval::Count); ++i) {
    if (i != 0) out += ", ";
    json_latency(out, to_string(static_cast<LatencyInterval>(i)), s.latency[i]);
  }
  out += "}, ";
  fmt::format_to(it,
                 "\"treasury\": {{\"pools\": {}, \"in_flight\": {}, \"plans\": {}, "
                 "\"dry_run_plans\": {}, \"sent\": {}, \"done\": {}, \"failed\": {}, "
                 "\"timed_out\": {}, \"limited\": {}, \"errors\": {}}}, ",
                 s.treasury.pools,
                 s.treasury.in_flight,
                 s.treasury.plans,
                 s.treasury.dry_run_plans,
                 s.treasury.sent,
                 s.treasury.done,
                 s.treasury.failed,
                 s.treasury.timed_out,
                 s.treasury.limited,
                 s.treasury.errors);
  fmt::format_to(it,
                 "\"transfers\": {{\"pools\": {}, \"sweeping\": {}, \"dry_run\": {}, "
                 "\"breaker\": \"{}\", \"in_flight\": {}, \"held_value\": {:.8f}, "
                 "\"used_hour\": {}, \"used_day\": {}, \"planned\": {}, \"requested\": {}, "
                 "\"sent\": {}, \"done\": {}, \"done_by_flows\": {}, \"failed\": {}, "
                 "\"unknown\": {}, \"late\": {}, \"trips\": {}, \"blocked\": {}, "
                 "\"moved_value\": {:.8f}}}, ",
                 s.lanes.pools,
                 s.lanes.sweeping,
                 s.lanes.dry_run,
                 to_string(static_cast<BreakerState>(s.lanes.breaker)),
                 s.lanes.in_flight,
                 static_cast<double>(s.lanes.held_value_raw) / 1e8,
                 s.lanes.used_hour,
                 s.lanes.used_day,
                 s.lanes.planned,
                 s.lanes.requested,
                 s.lanes.sent,
                 s.lanes.done,
                 s.lanes.done_by_flows,
                 s.lanes.failed,
                 s.lanes.unknown,
                 s.lanes.late,
                 s.lanes.trips,
                 s.lanes.blocked,
                 static_cast<double>(s.lanes.moved_value_raw) / 1e8);
  json_underlyings(out, s.underlyings);
  out += ", ";
  json_balances(out, s);
  out += ", ";
  json_perps(out, s);
  out += ", ";
  json_venues(out, s);
  out += ", ";
  json_quotes(out, s);
  fmt::format_to(
      it, ", \"tzdata\": {}, \"windows\": [", json_string(name_of(s.tzdata, sizeof s.tzdata)));
  for (std::uint32_t w = 0; w < std::min<std::uint32_t>(s.window_count, kStatusMaxWindows); ++w) {
    const StatusTimeWindow& sw = s.windows[w];
    // next_edge_s: null when it never opens or closes again (or before the engine started).
    const std::string next = sw.next_edge_s == 0 || sw.next_edge_s == kNoEdge
                                 ? std::string("null")
                                 : std::to_string(sw.next_edge_s);
    fmt::format_to(it,
                   "{}{{\"name\": {}, \"action\": \"{}\", \"open\": {}, \"next_edge_s\": {}}}",
                   w == 0 ? "" : ", ",
                   json_string(name_of(sw.name, sizeof sw.name)),
                   to_string(static_cast<WindowAction>(sw.action)),
                   sw.open != 0,
                   next);
  }
  out += "]}\n";
  return out;
}

namespace {

void json_venues(std::string& out, const StatusSnapshot& s) {
  auto it = std::back_inserter(out);
  out += "\"venues\": [";
  const std::size_t n = std::min<std::size_t>(s.venue_count, kStatusMaxVenues);
  for (std::size_t i = 0; i < n; ++i) {
    const StatusVenue& v = s.venues[i];
    const StatusFeed& f = v.feed;
    if (i != 0) out += ", ";
    fmt::format_to(it,
                   "{{\"name\": {}, \"md\": \"{}\", \"order\": \"{}\", \"killed\": {}, "
                   "\"kill_reason\": \"{}\", \"books_synced\": {}, \"books_total\": {}, "
                   "\"md_messages\": {}, \"resyncs\": {}, \"orders_sent\": {}, "
                   "\"cancels_sent\": {}, \"order_events\": {}, ",
                   json_string(name_of(v.name, sizeof v.name)),
                   channel_state_name(v.md),
                   channel_state_name(v.order),
                   v.killed != 0 ? "true" : "false",
                   to_string(static_cast<KillReason>(v.kill_reason)),
                   v.books_synced,
                   v.books_total,
                   v.md_messages,
                   v.resyncs,
                   v.orders_sent,
                   v.cancels_sent,
                   v.order_events);
    fmt::format_to(it,
                   "\"fill_audit\": {{\"audits\": {}, \"failures\": {}, \"missing\": {}, "
                   "\"phantom\": {}, \"mismatched\": {}, \"duplicates\": {}}}, ",
                   v.fill_audits,
                   v.fill_audit_failures,
                   v.fill_audit_missing,
                   v.fill_audit_phantom,
                   v.fill_audit_mismatched,
                   v.fill_audit_duplicates);
    const auto window = [](const StatusWindow& w) {
      return fmt::format("{{\"window_ms\": {}, \"used\": {}, \"admits\": {}, \"limit\": {}}}",
                         w.window_ms,
                         w.used,
                         w.admits,
                         w.limit);
    };
    fmt::format_to(it,
                   "\"budget\": {{\"known\": {}, \"paused\": {}, \"orders_10s\": {}, "
                   "\"orders_1m\": {}, \"orders_1d\": {}, \"weight\": {}}}, "
                   "\"refused\": {{\"weight\": {}, \"orders_10s\": {}, \"orders_1m\": {}, "
                   "\"orders_1d\": {}, \"paused\": {}}}, ",
                   v.budget_known != 0,
                   v.budget_paused != 0,
                   window(v.orders_10s),
                   window(v.orders_1m),
                   window(v.orders_1d),
                   window(v.weight),
                   v.refused_weight,
                   v.refused_orders_10s,
                   v.refused_orders_1m,
                   v.refused_orders_1d,
                   v.refused_paused);
    json_latency(out, "wire_tick_to_trade", v.wire_tick_to_trade);
    out += ", ";
    json_latency(out, "wire_tick_to_trade_1m", v.wire_tick_to_trade_1m);
    out += ", ";
    json_latency(out, "wire_tick_to_trade_1h", v.wire_tick_to_trade_1h);
    fmt::format_to(it,
                   ", \"feed\": {{\"state\": \"{}\", \"backend\": \"{}\", \"xdp_mode\": \"{}\", "
                   "\"packets\": {}, \"bytes\": {}, \"line_packets\": [{}, {}], "
                   "\"line_duplicates\": [{}, {}], \"line_skew_mean_ns\": [{}, {}], "
                   "\"line_skew_max_ns\": [{}, {}], \"gaps\": {}, \"recovered\": {}, "
                   "\"unrecovered\": {}, \"snapshot_recoveries\": {}, \"recovery_overflows\": {}, "
                   "\"reorder_high_water\": {}, \"requests\": {}, \"malformed\": {}, "
                   "\"book_errors\": {}, \"book_recentres\": {}, \"book_recentre_failures\": {}, ",
                   feed_state_name(f.state),
                   f.backend == 1   ? "af_xdp"
                   : f.backend == 2 ? "dpdk"
                   : f.backend == 3 ? "af_packet"
                                    : "kernel",
                   xdp_mode_name(f.xdp_mode),
                   f.packets,
                   f.bytes,
                   f.line_packets[0],
                   f.line_packets[1],
                   f.line_duplicates[0],
                   f.line_duplicates[1],
                   f.line_skew_mean_ns[0],
                   f.line_skew_mean_ns[1],
                   f.line_skew_max_ns[0],
                   f.line_skew_max_ns[1],
                   f.gaps,
                   f.recovered,
                   f.unrecovered,
                   f.snapshot_recoveries,
                   f.recovery_overflows,
                   f.reorder_high_water,
                   f.requests,
                   f.malformed,
                   f.book_errors,
                   f.book_recentres,
                   f.book_recentre_failures);
    json_latency(out, "kernel_to_t0", f.kernel_to_t0);
    fmt::format_to(it,
                   ", \"xdp_rx_dropped\": {}, \"xdp_rx_invalid_descs\": {}, \"xdp_rx_ring_full\": "
                   "{}, \"xdp_fill_ring_empty\": {}, \"xdp_fallback\": {}}}}}",
                   f.xdp_rx_dropped,
                   f.xdp_rx_invalid_descs,
                   f.xdp_rx_ring_full,
                   f.xdp_fill_ring_empty,
                   f.xdp_fallback);
  }
  out += "]";
}

void json_refusals(std::string& out, const std::uint64_t (&r)[kStatusGatewayRefusals]) {
  out += "{";
  for (std::size_t i = 0; i < kStatusGatewayRefusals; ++i) {
    fmt::format_to(std::back_inserter(out),
                   "{}\"{}\": {}",
                   i == 0 ? "" : ", ",
                   to_string(kStatusGatewayRefusalReasons[i]),
                   r[i]);
  }
  out += "}";
}

std::string format_gateway_json(const StatusSnapshot& s) {
  const StatusGateway& g = s.gateway;
  std::string out;
  auto it = std::back_inserter(out);
  fmt::format_to(it,
                 "{{\"kind\": \"gateway\", \"version\": {}, \"pid\": {}, \"state\": \"{}\", "
                 "\"gateway\": {}, \"dry_run\": {}, \"started_ns\": {}, \"updated_ns\": {}, "
                 "\"ends_ns\": {}, "
                 "\"kill_active\": {}, \"kill_reason\": \"{}\", \"kill_latched\": {}, "
                 "\"account\": {{\"net_pnl\": {}, \"realized\": {}, \"unrealized\": {}, "
                 "\"fees\": {}, \"carried\": {}, \"gross_exposure\": {}, \"net_exposure\": {}, "
                 "\"trip_net_pnl\": {}, \"max_loss\": {}, \"max_gross_notional\": {}, "
                 "\"max_net_notional\": {}, \"max_open_notional\": {}}}, \"attachments\": [",
                 s.version,
                 s.pid,
                 to_string(s.state),
                 json_string(name_of(s.engine_name, sizeof s.engine_name)),
                 s.dry_run != 0,
                 s.started_ns,
                 s.updated_ns,
                 s.ends_ns,
                 g.kill_active != 0,
                 to_string(static_cast<KillReason>(s.kill_reason)),
                 s.kill_latched != 0,
                 money(g.net_pnl_raw),
                 money(s.realized_pnl_raw),
                 money(s.unrealized_pnl_raw),
                 money(s.fees_raw),
                 money(s.pnl_carry_raw),
                 money(g.gross_raw),
                 money(g.net_raw),
                 money(g.trip_net_raw),
                 money(g.max_loss_raw),
                 money(g.max_gross_raw),
                 money(g.max_net_raw),
                 money(g.max_open_notional_raw));
  const std::size_t na = std::min<std::size_t>(g.attachment_count, kStatusMaxAttachments);
  const std::size_t np = s.positions.size();
  for (std::size_t i = 0; i < na; ++i) {
    const StatusAttachment& a = g.attachments[i];
    fmt::format_to(it,
                   "{}{{\"id\": {}, \"epoch\": {}, \"engine\": {}, \"pid\": {}, \"blocks\": {}, "
                   "\"attached_ns\": {}, \"md_dropped\": {}, \"refused\": ",
                   i == 0 ? "" : ", ",
                   a.id,
                   a.epoch,
                   json_string(name_of(a.engine, sizeof a.engine)),
                   a.pid,
                   a.blocks != 0,
                   a.attached_ns,
                   a.md_dropped);
    json_refusals(out, a.refused);
    out += ", \"instruments\": [";
    bool first = true;
    for (std::size_t k = 0; k < np; ++k) {
      const StatusPosition& p = s.positions[k];
      if (!p.traded_by(i)) continue;
      fmt::format_to(it,
                     "{}{{\"venue\": {}, \"symbol\": {}}}",
                     first ? "" : ", ",
                     json_string(venue_name(s, p.venue)),
                     json_string(name_of(p.symbol, sizeof p.symbol)));
      first = false;
    }
    out += "]}";
  }
  out += "], \"positions\": [";
  for (std::size_t i = 0; i < np; ++i) {
    const StatusPosition& p = s.positions[i];
    fmt::format_to(it,
                   "{}{{\"venue\": {}, \"symbol\": {}, \"qty\": {}, \"owner_epoch\": {}, "
                   "\"shared\": {}, \"traders\": {}, \"unattributed\": {}, \"unexplained\": {}}}",
                   i == 0 ? "" : ", ",
                   json_string(venue_name(s, p.venue)),
                   json_string(name_of(p.symbol, sizeof p.symbol)),
                   qty_text(p.qty_raw),
                   p.owner_epoch,
                   p.shared != 0,
                   p.traders,
                   qty_text(p.unattributed_raw),
                   qty_text(p.unexplained_raw));
  }
  out += "], \"routing\": [";
  const std::size_t nv = std::min<std::size_t>(s.venue_count, kStatusMaxVenues);
  for (std::size_t i = 0; i < nv; ++i) {
    const StatusGatewayVenue& v = g.venues[i];
    fmt::format_to(it,
                   "{}{{\"venue\": {}, \"md_discarded\": {}, \"order_discarded\": {}, "
                   "\"unrouted\": {}, \"gateway_cancels\": {}, \"untracked\": {}, "
                   "\"stale_replays\": {}, \"account_skipped\": {}, \"account_md_lost\": {}, "
                   "\"realized\": {}, \"unrealized\": {}, \"fees\": {}, \"gross_exposure\": {}, "
                   "\"net_exposure\": {}, \"refused\": ",
                   i == 0 ? "" : ", ",
                   json_string(venue_name(s, static_cast<std::uint8_t>(i))),
                   v.md_discarded,
                   v.order_discarded,
                   v.unrouted,
                   v.gateway_cancels,
                   v.untracked,
                   v.stale_replays,
                   v.account_skipped,
                   v.account_md_lost,
                   money(v.realized_raw),
                   money(v.unrealized_raw),
                   money(v.fees_raw),
                   money(v.gross_raw),
                   money(v.net_raw));
    json_refusals(out, v.refused);
    out += "}";
  }
  out += "], ";
  json_underlyings(out, g.underlyings);
  out += ", ";
  json_balances(out, s);
  out += ", ";
  json_perps(out, s);
  out += ", ";
  json_venues(out, s);
  out += "}\n";
  return out;
}

}  // namespace

}  // namespace fastmm
