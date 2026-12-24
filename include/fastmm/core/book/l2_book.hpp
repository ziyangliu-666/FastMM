#pragma once
// L2Book<kMaxDepth>: price-aggregated book for crypto feeds (5.4).
//
// Each side is a sorted StaticVector<Level> with the BEST level at back(): top-of-book is
// O(1), and the common near-top insert/erase only memmoves a handful of 16-byte levels; an
// insert or erase moves the levels better than its own (into a full side, the ones worse than
// it, as the worst level goes), and a snapshot loads in O(levels).
// Bids are stored ascending by price, asks descending, so both sides share one code path
// keyed on "distance from best". Lookups scan the top 16 linearly and bisect the rest.
//
// Depth is capped at kMaxDepth: levels worse than the worst stored one are dropped and the
// side is flagged truncated() until the next snapshot (crypto venues resend snapshots on
// resync; we deliberately do not try to repair). Crossed books are tolerated (Binance can
// cross for ~100 ms between updates); the engine polls crossed_for(now) against a grace.
#include "fastmm/core/book/book_view.hpp"
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/containers/static_vector.hpp"
#include "fastmm/core/messages.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace fastmm {

template <std::size_t kMaxDepth = 256>
class L2Book {
  static_assert(kMaxDepth >= 2);

 public:
  static constexpr std::size_t kDepth = kMaxDepth;
  static constexpr std::size_t kLinearScan = 16;

  L2Book() noexcept = default;

  // ---- mutation --------------------------------------------------------------------------

  void clear() noexcept {
    bids_.clear();
    asks_.clear();
    truncated_[0] = truncated_[1] = false;
    have_snapshot_ = false;
    crossed_since_ = Timestamp{};
    seq_ = 0;
  }

  // Sets/updates/deletes (qty == 0) one level. Returns false if the level was dropped
  // because the side is full and the price is worse than everything stored.
  FASTMM_FORCE_INLINE bool apply_level(Side side, Price price, Qty qty) noexcept {
    Qty old;
    return apply_level(side, price, qty, old);
  }
  // The same; `old` is the quantity the level had (zero when absent).
  FASTMM_FORCE_INLINE bool apply_level(Side side, Price price, Qty qty, Qty& old) noexcept {
    old = Qty{};
    auto& v = levels(side);
    bool found = false;
    const std::size_t i = locate(v, side, price, found);
    if (found) {
      old = v[i].qty;
      if (qty.is_zero()) {
        v.erase_at(i);
      } else {
        v[i].qty = qty;
      }
      return true;
    }
    if (qty.is_zero()) return true;  // delete of an unknown level: no-op
    if (FASTMM_UNLIKELY(v.size() >= kMaxDepth)) {
      truncated_[static_cast<std::size_t>(side)] = true;
      if (i == 0) return false;  // worse than everything we hold
      // Drop the worst level and insert in one shift: only the i - 1 levels worse than the
      // new one move, as an insert into a side with room moves the ones better than it.
      std::copy(v.begin() + 1, v.begin() + i, v.begin());
      v[i - 1] = Level{price, qty};
      return true;
    }
    v.insert_at(i, Level{price, qty});
    return true;
  }

  // Our own quantity shown in a book that is otherwise the market's (the engine's view of a
  // simulated feed that shows our orders, OwnLevelsMsg): add_own() adds `qty` at `price`, a level
  // of its own where there is none, beyond kMaxDepth if the side is full (a side has room for
  // kOwnLevels more); remove_own() takes it out again, which leaves the book as it was when nothing
  // else changed it in between. add_own() returns false, adding nothing, when there is no room.
  static constexpr std::size_t kOwnLevels = 32;
  bool add_own(Side side, Price price, Qty qty, bool& inserted) noexcept {
    auto& v = levels(side);
    bool found = false;
    const std::size_t i = locate(v, side, price, found);
    inserted = !found;
    if (found) {
      v[i].qty += qty;
      return true;
    }
    return v.insert_at(i, Level{price, qty});
  }
  void remove_own(Side side, Price price, Qty qty, bool inserted) noexcept {
    auto& v = levels(side);
    bool found = false;
    const std::size_t i = locate(v, side, price, found);
    if (!found) return;
    if (inserted) {
      v.erase_at(i);
    } else {
      v[i].qty -= qty;
    }
  }

  // O(levels) for a snapshot sorted best-first or worst-first with no empty level (what every
  // parser sends); any other input is applied level by level.
  void apply_snapshot(std::span<const Level> bids,
                      std::span<const Level> asks,
                      std::uint64_t seq,
                      Timestamp ts) noexcept {
    clear();
    load_side(Side::Buy, bids);
    load_side(Side::Sell, asks);
    have_snapshot_ = true;
    seq_ = seq;
    last_update_ = ts;
    update_crossed(ts);
  }

  // Applies a BookDeltaMsg (or snapshot with kSnapshot). Uses last_update_id as seq and
  // exch_ts (falling back to recv_ts) as the update time.
  FASTMM_HOT void apply_delta(const BookDeltaMsg& d) noexcept {
    const Timestamp ts = d.hdr.exch_ts.valid() ? d.hdr.exch_ts : d.hdr.recv_ts;
    if (d.is_snapshot()) {
      apply_snapshot(d.bids(), d.asks(), d.last_update_id, ts);
      return;
    }
    for (const Level& l : d.bids()) apply_level(Side::Buy, l.price, l.qty);
    for (const Level& l : d.asks()) apply_level(Side::Sell, l.price, l.qty);
    constexpr std::uint8_t kCut = EventHeader::kTruncatedBids | EventHeader::kTruncatedAsks;
    if (FASTMM_UNLIKELY((d.hdr.flags & kCut) != 0)) trim_truncated(d);
    seq_ = d.last_update_id;
    last_update_ = ts;
    update_crossed(ts);
  }

  void set_seq(std::uint64_t s) noexcept { seq_ = s; }
  void set_last_update(Timestamp t) noexcept { last_update_ = t; }
  void mark_snapshot() noexcept { have_snapshot_ = true; }

  // ---- BookView --------------------------------------------------------------------------

  [[nodiscard]] FASTMM_FORCE_INLINE Level best_bid() const noexcept {
    return bids_.empty() ? Level{} : bids_.back();
  }
  [[nodiscard]] FASTMM_FORCE_INLINE Level best_ask() const noexcept {
    return asks_.empty() ? Level{} : asks_.back();
  }
  [[nodiscard]] Price mid() const noexcept {
    if (bids_.empty() || asks_.empty()) return Price{};
    return Price::from_raw((bids_.back().price.raw + asks_.back().price.raw) / 2);
  }
  [[nodiscard]] Price spread() const noexcept {
    if (bids_.empty() || asks_.empty()) return Price{};
    return asks_.back().price - bids_.back().price;
  }
  // i == 0 is best. Level{} if out of range.
  [[nodiscard]] Level level(Side side, std::size_t i) const noexcept {
    const auto& v = levels(side);
    return i < v.size() ? v[v.size() - 1 - i] : Level{};
  }
  [[nodiscard]] std::size_t depth(Side side) const noexcept { return levels(side).size(); }
  [[nodiscard]] std::size_t depth() const noexcept { return bids_.size() + asks_.size(); }

  // Total quantity on `side` at prices at-or-better than `limit`.
  [[nodiscard]] Qty qty_at_or_better(Side side, Price limit) const noexcept {
    const auto& v = levels(side);
    Qty sum{};
    for (std::size_t i = v.size(); i > 0; --i) {
      const Level& l = v[i - 1];
      if (!at_or_better(side, l.price, limit)) break;
      sum += l.qty;
    }
    return sum;
  }
  // Price of the level at which cumulative quantity from the best reaches `qty`;
  // Price{} if the side is too thin.
  [[nodiscard]] Price price_for_qty(Side side, Qty qty) const noexcept {
    const auto& v = levels(side);
    Qty cum{};
    for (std::size_t i = v.size(); i > 0; --i) {
      cum += v[i - 1].qty;
      if (cum >= qty) return v[i - 1].price;
    }
    return Price{};
  }
  // Visits levels best-first. F(const Level&) may return bool (false stops) or void.
  template <class F>
  void for_each_level(Side side, F&& f) const noexcept {
    const auto& v = levels(side);
    for (std::size_t i = v.size(); i > 0; --i) {
      if constexpr (std::is_same_v<std::invoke_result_t<F, const Level&>, bool>) {
        if (!f(v[i - 1])) return;
      } else {
        f(v[i - 1]);
      }
    }
  }
  template <std::size_t N>
  [[nodiscard]] TopLevels<N> top(Side side) const noexcept {
    TopLevels<N> out;
    const auto& v = levels(side);
    const std::size_t n = v.size() < N ? v.size() : N;
    for (std::size_t i = 0; i < n; ++i) out.levels[i] = v[v.size() - 1 - i];
    out.count = static_cast<std::uint32_t>(n);
    return out;
  }

  [[nodiscard]] bool crossed() const noexcept {
    return !bids_.empty() && !asks_.empty() && bids_.back().price >= asks_.back().price;
  }
  // How long the book has been crossed as of `now` (zero if not crossed).
  [[nodiscard]] Duration crossed_for(Timestamp now) const noexcept {
    return crossed_since_.valid() ? now - crossed_since_ : Duration{};
  }
  [[nodiscard]] bool truncated(Side side) const noexcept {
    return truncated_[static_cast<std::size_t>(side)];
  }
  [[nodiscard]] bool truncated() const noexcept { return truncated_[0] || truncated_[1]; }
  [[nodiscard]] bool has_snapshot() const noexcept { return have_snapshot_; }
  [[nodiscard]] bool is_valid() const noexcept {
    return have_snapshot_ && !bids_.empty() && !asks_.empty() && !crossed();
  }
  [[nodiscard]] std::uint64_t seq() const noexcept { return seq_; }
  [[nodiscard]] Timestamp last_update() const noexcept { return last_update_; }

  // Raw access (worst..best order) for tests/tools.
  using Levels = StaticVector<Level, kMaxDepth + kOwnLevels>;
  [[nodiscard]] const Levels& raw(Side side) const noexcept { return levels(side); }

 private:
  FASTMM_FORCE_INLINE Levels& levels(Side s) noexcept { return s == Side::Buy ? bids_ : asks_; }
  FASTMM_FORCE_INLINE const Levels& levels(Side s) const noexcept {
    return s == Side::Buy ? bids_ : asks_;
  }
  // The index of the first level at or better than `price` counted from the worst (front): a
  // lower_bound in "goodness" order; `found` when that level is at `price`. Scans the top
  // kLinearScan levels from the best (back); a price behind them goes to locate_deep().
  FASTMM_FORCE_INLINE static std::size_t locate(const Levels& v,
                                                Side side,
                                                Price price,
                                                bool& found) noexcept {
    found = false;
    std::size_t i = v.size();
    if (i > kLinearScan && better(side, v[i - kLinearScan].price, price))
      return locate_deep(v, side, price, found);
    for (; i > 0; --i) {
      const Price p = v[i - 1].price;
      if (p == price) {
        found = true;
        return i - 1;
      }
      if (better(side, price, p)) return i;  // insert after v[i-1]
    }
    return 0;
  }
  // Out of line, so that the search near the top stays small where it is inlined.
  FASTMM_NOINLINE static std::size_t locate_deep(const Levels& v,
                                                 Side side,
                                                 Price price,
                                                 bool& found) noexcept {
    // Venues publish far more levels than a side holds, so half the updates of a deep feed are
    // behind the worst one.
    if (better(side, v[0].price, price)) return 0;
    // No branch on which half: it is a coin toss, and a wrong guess costs more than the step.
    // Flipping the bits of an ask's price orders the asks as the bids are.
    const std::int64_t flip = side == Side::Buy ? 0 : -1;
    const std::int64_t key = price.raw ^ flip;
    std::size_t lo = 0;
    std::size_t n = v.size() - kLinearScan;
    while (n > 1) {
      const std::size_t half = n / 2;
      const bool above = (v[lo + half - 1].price.raw ^ flip) < key;
      lo += half & (std::size_t{0} - static_cast<std::size_t>(above));
      n -= half;
    }
    lo += static_cast<std::size_t>((v[lo].price.raw ^ flip) < key);
    found = v[lo].price == price;
    return lo;
  }
  // A side flagged kTruncatedBids/Asks left out the venue's changes behind the last level it
  // carries: the book's levels behind that one may be stale, so they go (the side is truncated()
  // until the next snapshot). A no-op for a book at most half as deep as the side carried
  // (level_spill.hpp), such as the engine's.
  [[gnu::noinline, gnu::cold]] void trim_truncated(const BookDeltaMsg& d) noexcept {
    if ((d.hdr.flags & EventHeader::kTruncatedBids) != 0) trim_behind(Side::Buy, d.bids());
    if ((d.hdr.flags & EventHeader::kTruncatedAsks) != 0) trim_behind(Side::Sell, d.asks());
  }
  void trim_behind(Side side, std::span<const Level> carried) noexcept {
    if (carried.empty()) return;
    Price bound = carried[0].price;
    for (const Level& l : carried) {
      if (better(side, bound, l.price)) bound = l.price;
    }
    auto& v = levels(side);
    std::size_t k = 0;
    while (k < v.size() && better(side, bound, v[k].price)) ++k;
    if (k == 0) return;
    v.erase_front(k);
    truncated_[static_cast<std::size_t>(side)] = true;
  }
  // Snapshot side into an empty side. Levels arrive one at a time best-first would each go to
  // the front of the array (the worst end) and move everything stored: O(levels^2).
  void load_side(Side side, std::span<const Level> in) noexcept {
    auto& v = levels(side);
    const std::size_t n = in.size();
    int order = 0;  // 1: best-first, -1: worst-first, 0: neither
    if (n > 0 && in[0].qty.is_positive()) {
      order = n == 1 ? 1 : better(side, in[0].price, in[1].price) ? 1 : -1;
      for (std::size_t k = 1; k < n && order != 0; ++k) {
        const bool ok =
            in[k].qty.is_positive() && (order == 1 ? better(side, in[k - 1].price, in[k].price)
                                                   : better(side, in[k].price, in[k - 1].price));
        if (!ok) order = 0;
      }
    }
    if (order == 0) {
      for (const Level& l : in) apply_level(side, l.price, l.qty);
      return;
    }
    const std::size_t m = n < kMaxDepth ? n : kMaxDepth;  // the best m levels
    v.resize_uninitialized(m);
    if (order == 1) {
      for (std::size_t k = 0; k < m; ++k) v[m - 1 - k] = in[k];
    } else {
      for (std::size_t k = 0; k < m; ++k) v[k] = in[n - m + k];
    }
    if (n > m) truncated_[static_cast<std::size_t>(side)] = true;
  }
  void update_crossed(Timestamp ts) noexcept {
    if (crossed()) {
      if (!crossed_since_.valid()) crossed_since_ = ts;
    } else {
      crossed_since_ = Timestamp{};
    }
  }

  Levels bids_;
  Levels asks_;
  std::uint64_t seq_ = 0;
  Timestamp last_update_{};
  Timestamp crossed_since_{};
  bool truncated_[2] = {false, false};
  bool have_snapshot_ = false;
};

static_assert(BookView<L2Book<256>>);

}  // namespace fastmm
