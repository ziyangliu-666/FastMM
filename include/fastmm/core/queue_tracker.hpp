#pragma once
// QueueTracker: the engine's estimate of the quantity resting ahead of each of our orders at its
// price, with the queue model of the l2_queue fill model (core/queue_model.hpp) on the market data
// the engine sees.
//
//   ack          ahead = displayed quantity at the price, less our own (OwnQuantity), as of the
//                book's last update; the touch's quantity instead when a newer BookTicker has the
//                price as its touch (queue_join)
//   replace ack  same price and a quantity no larger than the leaves keeps `ahead` (as the
//                simulator does); anything else joins the back again
//   depth delta  each level at one of our prices: queue_after_level_change(ahead, old, new) with
//                old and new displayed quantities less our own
//   snapshot     ahead is capped at what the level now shows
//   trade        queue_after_trade: consumed ahead first, a trade through our price empties it and
//                fills the print's quantity; our orders share a print in price priority (best for
//                the aggressor first), each taking from what the better ones left;
//                one newer than the depth book takes its quantity from the level as the next
//                delta's old quantity, and from the depth book and the touch at placement
//                (TradeTape)
//   own fills    a print carries our maker fills at its venue time first: the venue's fill reaches
//                us before or after the print, and either way only the rest of the print is
//                others' queue. In the simulator a historical print is shared with orders the
//                fill model already filled (and the OMS closed), so this is what keeps the
//                estimate equal to the fill model's.
//   ticker       a BookTicker newer than the depth book (update id, else venue time), less our
//                own quantity at its venue time: queue_after_touch
//   own quantity others_shown(): a level showing less than ours there predates our order
//
// Off until enable() (the strategy's first queue_ahead), which allocates its state: an engine whose
// strategy never asks holds none of it. State is a side array by OMS slot, one
// list and one trade tape per instrument. A trade newer than the depth book goes on the tape, and a
// book update drops what it now shows; a delta also costs, for each of our orders on the
// instrument, a price compare per level on its side, and a trade one step per order plus a sort
// of those on its maker side.
#include "fastmm/core/book/l2_book.hpp"
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/oms.hpp"
#include "fastmm/core/order.hpp"
#include "fastmm/core/queue_model.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

namespace fastmm {

class QueueTracker {
 public:
  static constexpr std::uint32_t kNone = 0xFFFF'FFFFU;

  // `slots`: the engine's order slots ([engine] order_slots); an order is tracked by its slot.
  explicit QueueTracker(std::int64_t conservatism_bps = 10'000,
                        std::size_t slots = kDefaultOrderSlots)
      : bps_(conservatism_bps < 0        ? 0
             : conservatism_bps > 10'000 ? 10'000
                                         : conservatism_bps),
        slots_n_(slots) {
    head_.fill(kNone);
  }

  [[nodiscard]] std::int64_t conservatism_bps() const noexcept { return bps_; }
  [[nodiscard]] bool enabled() const noexcept { return enabled_; }
  void enable() {
    if (enabled_) return;
    slots_ = std::make_unique<Slot[]>(slots_n_);
    touch_ = std::make_unique<QueueTouch[]>(head_.size());
    tape_ = std::make_unique<TradeTape[]>(head_.size());
    print_order_ = std::make_unique<std::uint32_t[]>(slots_n_);
    owed_ = std::make_unique<Owed[]>(head_.size());
    enabled_ = true;
  }
  [[nodiscard]] bool any(InstrumentId id) const noexcept { return head_[id.value] != kNone; }
  [[nodiscard]] bool tracked(Handle<Order> h) const noexcept {
    return enabled_ && h.valid() && slots_[h.idx].on;
  }
  [[nodiscard]] std::optional<Qty> ahead(Handle<Order> h) const noexcept {
    if (!tracked(h)) return std::nullopt;
    return slots_[h.idx].ahead;
  }

  // The order joins the back of its level; `shown` is the level less our own quantity.
  void place(Handle<Order> h, const Order& o, Qty shown) noexcept {
    Slot& s = slots_[h.idx];
    if (!s.on) link(h.idx, o.instrument);
    s.ahead = shown;
    s.level = shown;
    s.px = o.price;
    s.inst = o.instrument;
    s.side = o.side;
  }

  void remove(Handle<Order> h) noexcept {
    if (!tracked(h)) return;
    Slot& s = slots_[h.idx];
    if (s.prev != kNone) {
      slots_[s.prev].next = s.next;
    } else {
      head_[s.inst.value] = s.next;
    }
    if (s.next != kNone) slots_[s.next].prev = s.prev;
    s.on = false;
    s.next = s.prev = kNone;
  }

  // `depth_ahead`, or the latest BookTicker's side when it is newer than the depth book `b`
  // (queue_join). own(side, px, t): our quantity in the feed at venue time t.
  template <class Own>
  [[nodiscard]] Qty at_placement(Qty depth_ahead,
                                 const Order& o,
                                 const L2Book<256>& b,
                                 Own&& own) const noexcept {
    const QueueTouch& t = touch_[o.instrument.value];
    const TradeTape& tape = tape_[o.instrument.value];
    depth_ahead = tape.after(o.side, o.price, depth_ahead, b.last_update());
    if (!t.valid() || !t.newer_than(b.seq(), b.last_update())) return depth_ahead;
    const Price touch = t.px(o.side);
    const Qty shown = others_shown(t.qty(o.side), own(o.side, touch, t.ts));
    return queue_join(depth_ahead, o.side, o.price, touch, tape.after(o.side, touch, shown, t.ts));
  }

  // A BookTicker: kept for placements, and applied to the instrument's orders when it is newer
  // than the depth book `b`.
  template <class Own>
  void on_ticker(const BookTickerMsg& m, const L2Book<256>& b, Own&& own) noexcept {
    const InstrumentId id = m.hdr.instrument;
    QueueTouch& t = touch_[id.value];
    t = queue_touch(m, [](Side, Price) { return Qty{}; });
    if (head_[id.value] == kNone || !t.newer_than(b.seq(), b.last_update())) return;
    const TradeTape& tape = tape_[id.value];
    const Qty shown[2] = {
        tape.after(
            Side::Buy, t.bid_px, others_shown(t.bid_qty, own(Side::Buy, t.bid_px, t.ts)), t.ts),
        tape.after(
            Side::Sell, t.ask_px, others_shown(t.ask_qty, own(Side::Sell, t.ask_px, t.ts)), t.ts)};
    for (std::uint32_t i = head_[id.value]; i != kNone; i = slots_[i].next) {
      Slot& s = slots_[i];
      const bool buy = s.side == Side::Buy;
      s.ahead = queue_after_touch(s.ahead, s.side, s.px, t.px(s.side), shown[buy ? 0 : 1]);
    }
  }

  // After `b` applied `d`. own(side, px): our quantity in the feed at that price as of the book's
  // last update (zero where the feed does not show our orders); shown(side, px, qty): what the
  // feed shows at a price `d` lists with `qty` (qty itself, or more where the engine shows our
  // quantity in the book, Engine::show_own).
  template <class Own, class Shown>
  void on_book(const BookDeltaMsg& d, const L2Book<256>& b, Own&& own, Shown&& shown_at) noexcept {
    const InstrumentId id = d.hdr.instrument;
    tape_[id.value].forget_through(b.last_update());
    if (d.is_snapshot()) {
      for (std::uint32_t i = head_[id.value]; i != kNone; i = slots_[i].next) {
        Slot& s = slots_[i];
        const Qty shown = others_shown(level_qty(b, s.side, s.px), own(s.side, s.px));
        if (shown < s.ahead) s.ahead = shown;
        s.level = shown;
      }
      return;
    }
    const Level* lv = d.levels();
    for (std::uint32_t i = head_[id.value]; i != kNone;) {
      Slot& s = slots_[i];
      i = s.next;
      const bool buy = s.side == Side::Buy;
      const std::uint32_t end = buy ? d.bid_count : d.bid_count + d.ask_count;
      for (std::uint32_t k = buy ? 0 : d.bid_count; k < end; ++k) {
        if (lv[k].price != s.px) continue;
        const Qty shown = others_shown(shown_at(s.side, s.px, lv[k].qty), own(s.side, s.px));
        s.ahead = queue_after_level_change(s.ahead, s.level, shown, bps_);
        s.level = shown;
      }
    }
  }

  // A trade on an instrument whose depth book is `b`.
  void on_trade(const TradeMsg& t, const Oms& oms, const L2Book<256>& b) noexcept {
    const InstrumentId id = t.hdr.instrument;
    const Timestamp ts = t.hdr.exch_ts.valid() ? t.hdr.exch_ts : t.hdr.recv_ts;
    const bool newer = ts > b.last_update();
    if (newer) tape_[id.value].add(t, ts);
    const Side maker = opposite(t.aggressor);
    Qty& owed = owed_at(id, ts).qty[maker == Side::Buy ? 0 : 1];
    Qty left = t.qty;
    if (owed.is_positive()) {
      const Qty mine = min(owed, left);
      owed -= mine;
      left -= mine;
    }
    std::uint32_t* const order = print_order_.get();
    std::size_t n = 0;
    for (std::uint32_t i = head_[id.value]; i != kNone; i = slots_[i].next) {
      Slot& s = slots_[i];
      if (s.side == maker) order[n++] = i;
      if (newer) s.level = level_after_print(s.level, s.side, s.px, t.price, t.qty, t.aggressor);
    }
    if (n > 1) {
      std::sort(order, order + n, [&](std::uint32_t lhs, std::uint32_t rhs) {
        const Slot& x = slots_[lhs];
        const Slot& y = slots_[rhs];
        if (x.px != y.px) return better(maker, x.px, y.px);
        if (x.ahead != y.ahead) return x.ahead < y.ahead;
        return lhs < rhs;
      });
    }
    for (std::size_t k = 0; k < n; ++k) {
      Slot& s = slots_[order[k]];
      const Qty leaves = oms.get(Handle<Order>{order[k]}).leaves_qty();
      const Qty fill = queue_after_trade(s.ahead, s.side, s.px, leaves, t.price, left, t.aggressor);
      left -= fill;
      owed -= fill;  // its fill, when it comes, was in this print
    }
  }

  // One of our maker fills at venue time `ts`: the prints at that time carry its quantity.
  void on_own_fill(InstrumentId id, Side side, Qty qty, Timestamp ts) noexcept {
    owed_at(id, ts).qty[side == Side::Buy ? 0 : 1] += qty;
  }

 private:
  struct Slot {
    Qty ahead;
    Qty level;  // what the level showed (less our own) when last seen
    Price px;
    InstrumentId inst;
    Side side = Side::Buy;
    bool on = false;
    std::uint32_t next = kNone;
    std::uint32_t prev = kNone;
  };

  // Our maker fills at one venue time, per side, less the prints there already gave our orders:
  // positive when the fill came first, negative when the print did.
  struct Owed {
    Timestamp ts;
    std::array<Qty, 2> qty{};
  };
  Owed& owed_at(InstrumentId id, Timestamp ts) noexcept {
    Owed& o = owed_[id.value];
    if (o.ts != ts) o = Owed{ts, {}};
    return o;
  }

  void link(std::uint32_t idx, InstrumentId id) noexcept {
    Slot& s = slots_[idx];
    s.on = true;
    s.prev = kNone;
    s.next = head_[id.value];
    if (s.next != kNone) slots_[s.next].prev = idx;
    head_[id.value] = idx;
  }

  std::int64_t bps_;
  std::size_t slots_n_;
  bool enabled_ = false;
  FixedArray<std::uint32_t> head_{max_instruments()};
  std::unique_ptr<Slot[]> slots_;
  std::unique_ptr<QueueTouch[]> touch_;  // the latest BookTicker per instrument, as published
  std::unique_ptr<TradeTape[]> tape_;    // trades newer than the depth book, per instrument
  std::unique_ptr<std::uint32_t[]> print_order_;  // on_trade's slots in price priority
  std::unique_ptr<Owed[]> owed_;                  // per instrument
};

}  // namespace fastmm
