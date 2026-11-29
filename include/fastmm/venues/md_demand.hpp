#pragma once
// Market data on demand ([engine] md_on_demand, ControlCommand::MdDemand): which instruments a
// venue has released, and one connection's stream subscriptions kept in step with that.
//
//   MdDemand             per instrument, what of its data is wanted (MdLevel: none, the top of
//                        book and trades, or the whole book). Written on the venue's reactor
//                        thread, read there by its feed and by its md copies on threads of their
//                        own.
//   StreamSubscriptions  one WebSocket connection's streams per instrument: what the session
//                        carries, and the SUBSCRIBE / UNSUBSCRIBE frames that bring it to MdDemand.
//
// Binance (web-socket-streams.md, "Live Subscribing/Unsubscribing to streams"):
//   {"method":"UNSUBSCRIBE","params":["btcusdt@depth@100ms","btcusdt@bookTicker"],"id":3}
//   -> {"result":null,"id":3}
// A connection may receive 5 messages a second on Spot and 10 on USD-M, pings and pongs included,
// and is closed past that: every change waiting goes in one frame, at most one frame every
// kMinFrameGapNs per connection.
//
// A new session (a reconnect, the 24 h rollover) opens with the streams of the connection's URL,
// which names every instrument: on_open() takes them all as carried and the next frame unsubscribes
// those not wanted (a depth stream below Full, every stream at None). Their messages in between are
// dropped by the feed (MdDemand::released). Nothing here is on the hot path but released(), a
// relaxed load.
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/enums.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/strong_id.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fastmm::venues {

class MdDemand {
 public:
  // Writer (the venue's reactor thread). True when it changed.
  bool set_level(InstrumentId id, MdLevel to) noexcept {
    if (id.value >= level_.size()) return false;
    const MdLevel was = level(id);
    if (was == to) return false;
    level_[id.value].store(gap(to), std::memory_order_relaxed);
    const std::uint32_t n = count_.load(std::memory_order_relaxed);
    if ((was == MdLevel::Full) != (to == MdLevel::Full))
      count_.store(to == MdLevel::Full ? n - 1 : n + 1, std::memory_order_relaxed);
    generation_.fetch_add(1, std::memory_order_release);
    return true;
  }
  bool set_released(InstrumentId id, bool released) noexcept {
    return set_level(id, released ? MdLevel::None : MdLevel::Full);
  }
  // Any thread. Full for an instrument nothing was said about.
  [[nodiscard]] MdLevel level(InstrumentId id) const noexcept {
    return id.value < level_.size()
               ? static_cast<MdLevel>(static_cast<std::uint8_t>(MdLevel::Full) -
                                      level_[id.value].load(std::memory_order_relaxed))
               : MdLevel::Full;
  }
  // None of its market data is wanted.
  [[nodiscard]] bool released(InstrumentId id) const noexcept { return level(id) == MdLevel::None; }
  // Instruments below Full: the feeds look at an instrument's level only while some are.
  [[nodiscard]] std::uint32_t count() const noexcept {
    return count_.load(std::memory_order_relaxed);
  }
  // Moves on every change: a reader on another thread looks again when it did.
  [[nodiscard]] std::uint64_t generation() const noexcept {
    return generation_.load(std::memory_order_acquire);
  }

 private:
  // Full minus the level, so that the zero the array starts with is Full.
  [[nodiscard]] static constexpr std::uint8_t gap(MdLevel l) noexcept {
    return static_cast<std::uint8_t>(static_cast<std::uint8_t>(MdLevel::Full) -
                                     static_cast<std::uint8_t>(l));
  }
  FixedArray<std::atomic<std::uint8_t>> level_{max_instruments()};
  std::atomic<std::uint32_t> count_{0};
  std::atomic<std::uint64_t> generation_{0};
};

struct StreamSubscriptionStats {
  std::uint64_t frames = 0;        // SUBSCRIBE and UNSUBSCRIBE frames sent
  std::uint64_t subscribed = 0;    // instruments with streams subscribed again
  std::uint64_t unsubscribed = 0;  // instruments with streams unsubscribed
};

class StreamSubscriptions {
 public:
  static constexpr std::int64_t kMinFrameGapNs = 300'000'000;
  static constexpr std::size_t kMaxStreamsPerFrame = 200;
  static constexpr std::size_t kMaxStreamsPerInstrument = 16;

  // `streams`, the names of `id`'s streams on this connection ("btcusdt@bookTicker"); `need[k]`,
  // the level at which stream k is wanted (Top when not given: any data at all). `in_url`: the
  // connection's URL names them, so a new session carries them; an instrument listed after the
  // connection opened is subscribed by frames alone.
  void add(InstrumentId id,
           std::vector<std::string> streams,
           std::vector<MdLevel> need = {},
           bool in_url = true) {
    if (streams.size() > kMaxStreamsPerInstrument) streams.resize(kMaxStreamsPerInstrument);
    need.resize(streams.size(), MdLevel::Top);
    entries_.push_back(Entry{id, std::move(streams), std::move(need), 0, in_url});
  }
  [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }

  // A new session is up: it carries the streams of the connection's URL.
  void on_open() noexcept {
    live_ = true;
    for (Entry& e : entries_) e.carried = e.in_url ? all(e) : 0U;
    last_frame_ns_ = 0;
  }
  // The session is gone: the next one starts from its URL again.
  void on_close() noexcept { live_ = false; }

  // Whether the session carries what `demand` asks for (true while no session is up: the next one
  // is brought in step when it opens).
  [[nodiscard]] bool in_step(const MdDemand& demand) const noexcept {
    if (!live_) return true;
    for (const Entry& e : entries_) {
      if (e.carried != wanted(e, demand)) return false;
    }
    return true;
  }

  // The next frame that brings the session to `demand`, when one is due (`now_ns` at least
  // kMinFrameGapNs after the last): UNSUBSCRIBE of the streams no longer wanted first, then
  // SUBSCRIBE of those wanted again. Written to `out`; the streams in it are taken as done, since a
  // session that fails to send it is replaced by one that starts from its URL. False: nothing to
  // send now.
  bool next_frame(const MdDemand& demand, std::int64_t now_ns, std::string& out) {
    if (!live_ || (last_frame_ns_ != 0 && now_ns - last_frame_ns_ < kMinFrameGapNs)) return false;
    for (const bool unsubscribe : {true, false}) {
      out.clear();
      std::size_t streams = 0;
      std::size_t instruments = 0;
      for (Entry& e : entries_) {
        const std::uint32_t want = wanted(e, demand);
        const std::uint32_t change = unsubscribe ? (e.carried & ~want) : (want & ~e.carried);
        if (change == 0) continue;
        const auto n = static_cast<std::size_t>(std::popcount(change));
        if (streams != 0 && streams + n > kMaxStreamsPerFrame) break;
        for (std::size_t k = 0; k < e.streams.size(); ++k) {
          if ((change & (1U << k)) == 0) continue;
          out += streams++ == 0 ? R"({"method":")" : ",";
          if (streams == 1) {
            out += unsubscribe ? "UNSUBSCRIBE" : "SUBSCRIBE";
            out += R"(","params":[)";
          }
          out += '"';
          out += e.streams[k];
          out += '"';
        }
        e.carried = unsubscribe ? (e.carried & ~change) : (e.carried | change);
        ++instruments;
      }
      if (streams == 0) continue;
      out += R"(],"id":)";
      out += std::to_string(++next_id_);
      out += '}';
      last_frame_ns_ = now_ns;
      ++stats_.frames;
      (unsubscribe ? stats_.unsubscribed : stats_.subscribed) += instruments;
      return true;
    }
    out.clear();
    return false;
  }

  [[nodiscard]] const StreamSubscriptionStats& stats() const noexcept { return stats_; }

 private:
  struct Entry {
    InstrumentId id;
    std::vector<std::string> streams;
    std::vector<MdLevel> need;
    std::uint32_t carried;  // bit k: the session carries streams[k]
    bool in_url;
  };
  [[nodiscard]] static std::uint32_t all(const Entry& e) noexcept {
    return e.streams.empty() ? 0U : (~0U >> (32 - e.streams.size()));
  }
  [[nodiscard]] static std::uint32_t wanted(const Entry& e, const MdDemand& demand) noexcept {
    const MdLevel l = demand.level(e.id);
    std::uint32_t m = 0;
    for (std::size_t k = 0; k < e.streams.size(); ++k) {
      if (l != MdLevel::None && l >= e.need[k]) m |= 1U << k;
    }
    return m;
  }
  std::vector<Entry> entries_;
  bool live_ = false;
  std::int64_t last_frame_ns_ = 0;
  std::uint64_t next_id_ = 0;
  StreamSubscriptionStats stats_;
};

// A text frame that answers a SUBSCRIBE / UNSUBSCRIBE: {"result":null,"id":3} or
// {"error":{"code":2,"msg":"..."},"id":3}. Only looked at for frames the parser did not take.
[[nodiscard]] inline bool is_subscription_reply(std::string_view t) noexcept {
  return t.size() < 512 && t.find("\"id\"") != std::string_view::npos &&
         (t.find("\"result\"") != std::string_view::npos ||
          t.find("\"error\"") != std::string_view::npos);
}
[[nodiscard]] inline bool is_subscription_error(std::string_view t) noexcept {
  return is_subscription_reply(t) && t.find("\"error\"") != std::string_view::npos;
}

}  // namespace fastmm::venues
