#pragma once
// BasicBinanceMdFeed: the MarketDataFeed (feed.hpp) machinery Binance Spot and Binance USDⓈ-M
// share. Both read combined JSON streams whose decoded BookDeltas drive one
// BasicBinanceDepthSync per instrument while every other event goes straight to the market-data
// EventSink, and both take their depth snapshot over REST. What differs is the parser, the sync
// traits and the stream names, which is what the template parameters and stream_target_for()
// are for; BinanceMdFeed adds the SBE binary frame path and BinanceUsdmMdFeed the second
// (trades) connection.
//
// Everything here runs on the venue's reactor thread; after add_instrument() nothing allocates.
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/venues/binance/binance_depth_sync.hpp"
#include "fastmm/venues/event_sink.hpp"
#include "fastmm/venues/feed.hpp"
#include "fastmm/venues/md_copy.hpp"
#include "fastmm/venues/md_demand.hpp"
#include "fastmm/venues/symbology.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace fastmm::venues::binance {

struct MdFeedStats {
  std::uint64_t messages = 0;
  std::uint64_t pushed = 0;
  std::uint64_t dropped = 0;  // ring overflow on ticker/trade, or a frame too large to decode
  std::uint64_t malformed = 0;
  std::uint64_t ignored = 0;
  std::uint64_t unknown_symbol = 0;
  std::uint64_t snapshots_ok = 0;
  std::uint64_t snapshots_failed = 0;
  // A bookTicker another connection had delivered already, or older than one pushed (md_copies).
  std::uint64_t stale_tickers = 0;
  // Messages of an instrument whose market data the engine released, still on their way.
  std::uint64_t released = 0;
};

// Parser: decode(json, recv, t0, out) and decode_depth_snapshot(json, id, recv, t0, out).
// Sync:   a BasicBinanceDepthSync instantiation (Spot U/u chaining or futures pu chaining).
template <class Parser, class Sync>
class BasicBinanceMdFeed {
 public:
  BasicBinanceMdFeed(const SymbolTable& symbols,
                     VenueId venue,
                     EventSink& sink,
                     SnapshotRequester requester,
                     std::int64_t min_snapshot_interval_ns)
      : symbols_(symbols),
        venue_(venue),
        sink_(sink),
        requester_(requester),
        min_interval_(min_snapshot_interval_ns),
        parser_(symbols, venue) {
    index_.fill(-1);
  }

  // Startup, or an instrument listed while the session runs (allocates). `level`: what of its data
  // is wanted from the start (an instrument listed later starts with none).
  bool add_instrument(InstrumentId id, MdLevel level = MdLevel::Full) {
    if (!add_sync(id)) return false;
    if (level != MdLevel::Full) set_level(id, level, false, 0);
    return true;
  }
  bool add_sync(InstrumentId id) {
    if (!symbols_.contains(id) || id.value >= index_.size() || index_[id.value] >= 0) return false;
    index_[id.value] = static_cast<std::int32_t>(syncs_.size());
    syncs_.push_back(std::make_unique<Sync>(id, venue_, sink_, requester_, min_interval_));
    syncs_.back()->set_log_names(log_name_, symbols_.venue_symbol(id));
    ids_.push_back(id);
    return true;
  }
  // The connector's name for the syncs' log lines; it must outlive the feed.
  void set_log_name(std::string_view venue) noexcept {
    log_name_ = venue;
    for (std::size_t i = 0; i < syncs_.size(); ++i)
      syncs_[i]->set_log_names(venue, symbols_.venue_symbol(ids_[i]));
  }
  [[nodiscard]] std::span<const InstrumentId> instruments() const noexcept { return ids_; }

  // Other connections carry the same bookTicker streams (md_copies, venues/md_copy.hpp): only the
  // first copy of each update id is pushed, the rest and anything older are counted in
  // stale_tickers. The update id ("u") is the order book's, increasing per symbol. nullptr: no
  // copies, every bookTicker is pushed.
  void set_update_filter(UpdateFilter* filter) noexcept { filter_ = filter; }
  [[nodiscard]] UpdateFilter* update_filter() const noexcept { return filter_; }

  // ---- market data on demand (ControlCommand::MdDemand, venues/md_demand.hpp) -----------------
  // The engine released `id` (`released`) or needs it again. A released instrument's book sync
  // stops and its messages are dropped until it is needed again; then, with the stream connected
  // (`connected`), the sync starts over: buffer, snapshot, book. False: not one of the feed's, or
  // unchanged.
  bool set_released(InstrumentId id, bool released, bool connected, std::int64_t now_ns) noexcept {
    return set_level(id, released ? MdLevel::None : MdLevel::Full, connected, now_ns);
  }
  // The same with the top of book between: at Top the book sync stops and the depth messages are
  // dropped, while the best bid and ask and the trades go on.
  bool set_level(InstrumentId id, MdLevel level, bool connected, std::int64_t now_ns) noexcept {
    Sync* s = sync(id);
    const MdLevel was = demand_->level(id);
    if (s == nullptr || !demand_->set_level(id, level)) return false;
    if (level != MdLevel::Full) {
      if (was == MdLevel::Full) s->release();
    } else if (connected) {
      s->start(now_ns);
    }
    return true;
  }
  [[nodiscard]] MdLevel level(InstrumentId id) const noexcept { return demand_->level(id); }
  [[nodiscard]] bool released(InstrumentId id) const noexcept { return demand_->released(id); }
  [[nodiscard]] std::uint32_t released_count() const noexcept { return demand_->count(); }
  // Shared with the md copies, which follow it on their own threads.
  [[nodiscard]] const std::shared_ptr<MdDemand>& demand() const noexcept { return demand_; }

  // ---- MarketDataFeed ----------------------------------------------------------------------
  ParseStatus on_message(std::string_view json, std::int64_t rx_ts) noexcept {
    ++stats_.messages;
    const Cycles t0 = rdtscp();
    const Timestamp recv = wall_now();
    const DecodeResult r = parser_.decode(json, recv, t0, scratch_);
    switch (r.status) {
      case ParseStatus::Ok:
        break;
      case ParseStatus::Malformed:
        ++stats_.malformed;
        return r.status;
      case ParseStatus::UnknownSymbol:
        ++stats_.unknown_symbol;
        return r.status;
      case ParseStatus::Overflow:  // a frame too large to decode: lost like a full ring
        ++stats_.dropped;
        return r.status;
      default:
        ++stats_.ignored;
        return r.status;
    }
    auto* h = reinterpret_cast<EventHeader*>(scratch_);
    if (FASTMM_UNLIKELY(demand_->count() != 0) && dropped(h->instrument, r.kind)) {
      ++stats_.released;
      return ParseStatus::Ok;
    }
    h->t1_delta = static_cast<std::uint32_t>(rdtscp() - t0);
    if (r.kind == MdKind::BookDelta) {
      Sync* s = sync(h->instrument);
      if (s == nullptr) return ParseStatus::UnknownSymbol;
      note_truncated(parser_.stats().truncated);
      s->on_delta(*reinterpret_cast<const BookDeltaMsg*>(scratch_), rx_ts);
      ++stats_.pushed;
      return ParseStatus::Ok;
    }
    if (r.kind == MdKind::BookTicker && filter_ != nullptr &&
        !filter_->first(r.kind, h->instrument, h->venue_seq)) {
      ++stats_.stale_tickers;
      return ParseStatus::Ok;
    }
    if (!sink_.push(*h)) {
      ++stats_.dropped;
      return ParseStatus::Overflow;
    }
    ++stats_.pushed;
    return ParseStatus::Ok;
  }
  // Starts every book sync but the released instruments'.
  void on_connected() noexcept {
    const std::int64_t now = steady_now().ns;
    for (auto& s : syncs_) {
      if (!s->released()) s->start(now);
    }
  }
  void on_disconnected() noexcept {
    for (auto& s : syncs_) s->stop();
  }
  [[nodiscard]] std::span<const std::string> subscription_payloads() const noexcept {
    return {};  // streams are selected in the URL; no SUBSCRIBE frames needed
  }

  // ---- REST snapshot plumbing ---------------------------------------------------------------
  void on_snapshot_body(InstrumentId id, std::string_view json, std::int64_t now_ns) noexcept {
    Sync* s = sync(id);
    if (s == nullptr) return;
    const Cycles t0 = rdtscp();
    const DecodeResult r = parser_.decode_depth_snapshot(json, id, wall_now(), t0, scratch_);
    if (r.status != ParseStatus::Ok) {
      ++stats_.snapshots_failed;
      s->on_snapshot_failed(now_ns);
      return;
    }
    auto* h = reinterpret_cast<EventHeader*>(scratch_);
    h->t1_delta = static_cast<std::uint32_t>(rdtscp() - t0);
    note_truncated(parser_.stats().truncated);
    ++stats_.snapshots_ok;
    s->on_snapshot(*reinterpret_cast<const BookDeltaMsg*>(scratch_), now_ns);
  }
  void on_snapshot_failed(InstrumentId id, std::int64_t now_ns) noexcept {
    ++stats_.snapshots_failed;
    if (Sync* s = sync(id)) s->on_snapshot_failed(now_ns);
  }
  void on_timer(std::int64_t now_ns) noexcept {
    for (auto& s : syncs_) s->on_timer(now_ns);
  }

  [[nodiscard]] Sync* sync(InstrumentId id) noexcept {
    if (id.value >= index_.size() || index_[id.value] < 0) return nullptr;
    return syncs_[static_cast<std::size_t>(index_[id.value])].get();
  }
  // A message of an instrument below Full: none of its data wanted, or depth at the top of book.
  [[nodiscard]] bool dropped(InstrumentId id, MdKind kind) const noexcept {
    const MdLevel l = demand_->level(id);
    return l == MdLevel::None || (l == MdLevel::Top && kind == MdKind::BookDelta);
  }
  // The books expected: every instrument's but those below Full.
  [[nodiscard]] std::uint32_t book_count() const noexcept {
    return static_cast<std::uint32_t>(syncs_.size()) - demand_->count();
  }
  [[nodiscard]] std::uint32_t synced_count() const noexcept {
    std::uint32_t n = 0;
    for (const auto& s : syncs_) n += s->synced() ? 1U : 0U;
    return n;
  }
  [[nodiscard]] std::uint64_t resync_count() const noexcept {
    std::uint64_t n = 0;
    for (const auto& s : syncs_) n += s->resync_count();
    return n;
  }
  [[nodiscard]] const MdFeedStats& stats() const noexcept { return stats_; }
  [[nodiscard]] const auto& parser_stats() const noexcept { return parser_.stats(); }

 protected:
  // A depth update or snapshot with a side longer than a BookDeltaMsg holds was cut to the levels
  // nearest the touch (LevelSpill): `n` is the parser's count of them.
  void note_truncated(std::uint64_t n) noexcept {
    if (FASTMM_LIKELY(n == truncated_logged_)) return;
    truncated_logged_ = n;
    if (n <= 5 || n % 100 == 0)
      FASTMM_LOG_WARN(
          "{}: depth update with more than {} levels on a side; kept the {} nearest the touch "
          "({} so far)",
          log_name_,
          kMaxBookLevelsPerMsg,
          kMaxBookLevelsPerMsg,
          n);
  }

  // "<path>?streams=btcusdt@depth@100ms/btcusdt@bookTicker" over every subscribed symbol
  // (web-socket-streams.md: combined streams, lowercase symbols, 1024 streams per connection).
  [[nodiscard]] std::string stream_target_for(std::string_view path,
                                              std::span<const char* const> suffixes) const {
    std::string t(path);
    t += "?streams=";
    bool first = true;
    for (InstrumentId id : ids_) {
      const std::string sym(symbols_.lower_symbol(id));
      for (const char* suffix : suffixes) {
        if (!first) t += '/';
        first = false;
        t += sym;
        t += suffix;
      }
    }
    return t;
  }

  // The streams of stream_target_for(path, suffixes), per instrument, for a connection that follows
  // the demand (StreamSubscriptions).
  [[nodiscard]] StreamSubscriptions subscriptions_for(std::span<const char* const> suffixes) const {
    StreamSubscriptions subs;
    for (InstrumentId id : ids_) add_subscription(subs, id, suffixes, true);
    return subs;
  }

 public:
  // `id`'s streams with `suffixes` into `subs`: a depth stream is wanted at Full, the others at
  // Top. `in_url`: the connection's URL names them (false for an instrument listed after it
  // opened).
  void add_subscription(StreamSubscriptions& subs,
                        InstrumentId id,
                        std::span<const char* const> suffixes,
                        bool in_url) const {
    const std::string sym(symbols_.lower_symbol(id));
    std::vector<std::string> streams;
    std::vector<MdLevel> need;
    for (const char* suffix : suffixes) {
      streams.push_back(sym + suffix);
      need.push_back(std::string_view(suffix).starts_with("@depth") ? MdLevel::Full : MdLevel::Top);
    }
    subs.add(id, std::move(streams), std::move(need), in_url);
  }

 protected:
  const SymbolTable& symbols_;
  VenueId venue_;
  EventSink& sink_;
  SnapshotRequester requester_;
  std::int64_t min_interval_;
  std::string_view log_name_ = "binance";
  std::uint64_t truncated_logged_ = 0;
  Parser parser_;
  FixedArray<std::int32_t> index_{max_instruments()};
  std::vector<std::unique_ptr<Sync>> syncs_;
  std::vector<InstrumentId> ids_;
  UpdateFilter* filter_ = nullptr;
  std::shared_ptr<MdDemand> demand_ = std::make_shared<MdDemand>();
  alignas(64) std::byte scratch_[kDecoderScratchBytes];
  MdFeedStats stats_;
};

}  // namespace fastmm::venues::binance
