#pragma once
// Order management (5.8): a Pool<Order> + OpenHashMap<ClientOrderId, Handle> + a ring of
// recently terminal ids used to classify late venue messages.
//
// State machine (terminal states free the slot and go to the recently-terminal ring):
//   submit           -> PendingNew
//   ack              PendingNew -> Live; PendingReplace -> Live/PartiallyFilled (replace ok)
//   reject           PendingNew -> Rejected; PendingReplace -> back to previous working state
//   cancel request   Live/PartiallyFilled -> PendingCancel
//   cancel ack       any open -> Canceled (unsolicited if we did not ask); Filled when the
//                    venue's cum_qty covers the order
//   cancel reject    PendingCancel -> back; >3 rejects -> ReconcileNeeded;
//                    VenueUnknownOrder -> Canceled
//   fill             cum >= qty -> Filled, else PartiallyFilled (pending states keep pending)
//   expired          any open -> Expired; Filled when the venue's cum_qty covers the order
// A cum_qty a venue reports that no fill message covered (a cancel ack, an expiry or a
// reconciliation snapshot) becomes OmsUpdate::missed_qty for the engine to book. That booking is an
// estimate - the order's own price, no fee - so it is remembered here until an execution names it:
// one from the venue's trade history (OrderFillMsg::kReplayed), or a live one that arrives after
// the cum_qty covering it (its cum_qty - qty lies below the booked cum_qty; order and execution
// topics are not ordered on every venue). The execution then corrects the price and the fee
// (OmsUpdate::corrected_qty) instead of the quantity being counted twice. The estimate is kept with
// the order itself - its pool slot while it is open, its recently-terminal record after - so it
// lasts exactly as long as the OMS can still tell an execution of that order from a foreign one.
// It is lost only with the order's terminal record, kRecentlyTerminal orders later; that is
// reported (OmsUpdate::forgotten_qty, OmsStats::synthetic_forgotten), since an execution naming
// it after that would be booked as new.
// Races: fill after cancel ack -> LateFill (position still updated from the terminal record's
// instrument and side; the record takes the fill's quantity, and a Canceled or Expired order the
// fill completes becomes Filled, so the order's last update agrees with its fills); cancel-reject
// after fill -> ignored; ack for unknown id -> CancelUnknown
// (never leave an unknown live order); ack for an order reconciliation marked cancelled ->
// CancelUnknown; duplicate exec_id -> Duplicate; duplicate ack -> Ignored (also for the original
// id while a replace to a new id is pending: only the new id's ack completes the replace).
// Reconciliation (per venue): a cancel or replace still in flight stays pending; orders sent after
// the snapshot was requested (above the Begin's sent watermark) are not marked cancelled.
#include "fastmm/core/book/book_view.hpp"
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/containers/bucket_bits.hpp"
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/containers/open_hash_map.hpp"
#include "fastmm/core/containers/pool.hpp"
#include "fastmm/core/containers/recent_map.hpp"
#include "fastmm/core/containers/ring_buffer.hpp"
#include "fastmm/core/containers/static_vector.hpp"
#include "fastmm/core/enums.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/order.hpp"
#include "fastmm/core/result.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

namespace fastmm {

// Orders the OMS holds open at once ([engine] order_slots): its pool's slots.
inline constexpr std::size_t kDefaultOrderSlots = 4096;
inline constexpr std::size_t kMinOrderSlots = 64;
inline constexpr std::size_t kOrderSlotLimit = std::size_t{1} << 20;
inline constexpr std::size_t kRecentlyTerminal = 4096;
// Executions the OMS remembers by the venue's id, so that one it is given again (a replay of the
// venue's trade history reading back past rows it already had) is dropped as a duplicate. 4096 was
// not enough: live, Binance spot replays re-sent executions 4,000 and more executions after the
// private stream had reported them, naming no order, and each was booked a second time into the
// position and the PnL. 64Ki executions is days of a busy market maker's fills and costs 1.6 MiB,
// allocated with the OMS.
inline constexpr std::size_t kExecMemory = std::size_t{1} << 16;
// Client order ids per session: the wire form is 48 bits, epoch(16) << 32 | seq(32).
inline constexpr std::uint64_t kMaxSeq = 0xFFFF'FFFFULL;

// Lists of order handles for the loops that walk the open orders and act on them after the walk
// (an action may end an order, which the walk cannot survive). kDepth lists as long as the pool,
// allocated with their owner, are lent out in turn, so a loop nested in another's action takes the
// next; a loop nested deeper than that gets a list of its own from the heap.
class HandleLists {
 public:
  static constexpr std::size_t kDepth = 4;
  class List {
   public:
    List(const List&) = delete;
    List& operator=(const List&) = delete;
    ~List() {
      if (owner_ != nullptr) --owner_->used_;
    }
    bool push_back(Handle<Order> h) noexcept {
      if (FASTMM_UNLIKELY(n_ == v_->size())) return false;
      (*v_)[n_++] = h;
      return true;
    }
    [[nodiscard]] std::size_t size() const noexcept { return n_; }
    [[nodiscard]] const Handle<Order>* begin() const noexcept { return v_->data(); }
    [[nodiscard]] const Handle<Order>* end() const noexcept { return v_->data() + n_; }

   private:
    friend class HandleLists;
    List(HandleLists* owner, std::vector<Handle<Order>>* v) noexcept : owner_(owner), v_(v) {}
    List(std::size_t n) : own_(std::make_unique<std::vector<Handle<Order>>>(n)), v_(own_.get()) {}
    HandleLists* owner_ = nullptr;
    std::unique_ptr<std::vector<Handle<Order>>> own_;
    std::vector<Handle<Order>>* v_;
    std::size_t n_ = 0;
  };

  explicit HandleLists(std::size_t n) {
    for (auto& l : lists_) l.resize(n);
  }
  [[nodiscard]] List take() {
    if (FASTMM_UNLIKELY(used_ == kDepth)) return List(lists_[0].size());
    return List(this, &lists_[used_++]);
  }

 private:
  std::array<std::vector<Handle<Order>>, kDepth> lists_;
  std::size_t used_ = 0;
};

enum class OmsAction : std::uint8_t {
  None = 0,
  Ignored,          // message did not apply (duplicate ack, late cancel-reject, ...)
  Duplicate,        // duplicate exec_id
  CancelUnknown,    // ack/fill for an id we do not know: engine must cancel it
  LateFill,         // fill for a recently terminal order: position, and the terminal record's
                    // cum_qty and state (changed = true when they moved)
  UnknownFill,      // fill for a completely unknown id: update position, alert
  ReconcileNeeded,  // too many cancel rejects
};

struct OmsUpdate {
  Order order{};  // snapshot after the transition; for a recently terminal id only the terminal
                  // record's fields (id, instrument, venue, side, state, price, qty, cum_qty);
                  // empty if unknown
  Handle<Order> handle{};  // invalid once terminal (slot freed) or unknown
  OrderState prev = OrderState::PendingNew;
  OmsAction action = OmsAction::None;
  bool known = false;     // the id mapped to an order (open or recently terminal)
  bool changed = false;   // state or quantities changed
  bool terminal = false;  // the order reached a terminal state in this update
  // The venue (or the connector for it) refused the order's new or replace leg in this update: the
  // order is Rejected, back to working at its old price, or cancelled by a cancel-then-new replace.
  RejectReason refused = RejectReason::None;
  Qty fill_qty{};  // for fills
  Price fill_px{};
  // Quantity the venue reports as filled that we never saw a fill message for (a private-stream
  // outage covered by a cancel ack, an expiry or a reconciliation snapshot). The engine books it
  // as a synthetic fill at the order's own price; see Engine::book_missed_fill.
  Qty missed_qty{};
  // A cancel-replace to a new id completed: the order carries on under order.cl_ord_id and this
  // one is gone. It never produces an update of its own (the OMS renames the record in place), so
  // anything that tracks orders by id closes it here.
  ClientOrderId replaced_cl_ord_id{};
  // Quantity that was still working when a reconciliation snapshot failed to mention the order.
  // The venue does not say whether it was cancelled or filled, so nothing can be booked; it is
  // reported so the engine can say the position may be wrong instead of assuming it is not.
  Qty unresolved_qty{};
  // Part of a replayed execution (OrderFillMsg::kReplayed) whose quantity a synthetic fill already
  // put in the position: the execution names what it was, so its price and its fee replace the
  // estimate rather than the quantity being counted twice. `synthetic_px` is the price the estimate
  // used. See Engine::on_fill and PositionTracker::correct_fill.
  Qty corrected_qty{};
  Price synthetic_px{};
  // An estimate no execution named whose order this update pushed out of the OMS's memory of
  // recently terminal orders (another order than this update's): `forgotten_id` and the quantity
  // still estimated. An execution the venue replays for it from now on cannot be told from a
  // foreign one, and would be booked on top of the estimate.
  Qty forgotten_qty{};
  ClientOrderId forgotten_id{};
  // The order's times (Oms::times), and the pool slot it had: set on every update of an open
  // order, the terminal one included (`handle` is invalid then, the slot already free).
  OrderTimes times{};
  Handle<Order> slot{};
};

struct OmsStats {
  std::uint32_t open = 0;
  std::uint64_t submitted = 0;
  std::uint64_t acked = 0;
  std::uint64_t rejected = 0;
  std::uint64_t canceled = 0;
  std::uint64_t filled = 0;
  std::uint64_t fills = 0;
  std::uint64_t expired = 0;
  std::uint64_t unknown_ids = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t late_fills = 0;
  std::uint64_t unsolicited_cancels = 0;
  std::uint64_t missed_fills = 0;  // cum_qty jumps a fill message never reported
  // Missed fills a replayed execution later named, so their price and fee stopped being estimates.
  std::uint64_t corrected_fills = 0;
  // Orders holding an estimate no execution has named yet (a gauge): the position and the PnL
  // include that much quantity at the orders' own prices, with no fee.
  std::uint32_t synthetic_pending = 0;
  // Estimates whose order left the OMS's memory (kRecentlyTerminal later terminal orders) before an
  // execution named them: their price and fee stay estimates, and an execution for them would now
  // be counted twice.
  std::uint64_t synthetic_forgotten = 0;
  std::uint64_t ack_timeouts = 0;  // PendingNew orders swept by sweep_pending()
  // Orders a reconciliation snapshot did not report that still had working quantity: the venue
  // ended them and never said how, so the position may be short by up to that much.
  std::uint64_t reconcile_unresolved = 0;
  std::uint64_t lost_replaces = 0;  // replaces whose reply never came, settled by a snapshot
  // Orders an earlier session left resting that this one took over (Oms::adopt).
  std::uint64_t adopted = 0;
};

enum class OrderClass : std::uint8_t { Open, RecentlyTerminal, Unknown };

class Oms {
 public:
  // `max_seq` is the highest client order id sequence this session may issue; only tests lower it
  // from kMaxSeq (reaching it takes 4.3 billion orders).
  // `order_slots` ([engine] order_slots, kMinOrderSlots to kOrderSlotLimit) is how many orders it
  // holds open at once; its tables are sized for them and for the process's instruments
  // (core/capacity.hpp) here, once.
  explicit Oms(std::uint16_t session_epoch = 1,
               std::uint64_t max_seq = kMaxSeq,
               std::size_t order_slots = kDefaultOrderSlots)
      : epoch_(session_epoch),
        max_seq_(max_seq),
        slots_(std::clamp(order_slots, kMinOrderSlots, kOrderSlotLimit)),
        pool_(slots_),
        by_inst_(slots_, BucketBits::buckets_for(max_instruments())),
        ids_(std::bit_ceil(slots_ * 4)),
        trails_(std::make_unique<OrderTrail[]>(slots_)),
        estimates_(std::make_unique<Estimate[]>(slots_)),
        scratch_(slots_) {}
  Oms(const Oms&) = delete;
  Oms& operator=(const Oms&) = delete;

  [[nodiscard]] std::uint16_t session_epoch() const noexcept { return epoch_; }
  // Orders it holds open at once: pool slots are [0, order_slots()).
  [[nodiscard]] std::size_t order_slots() const noexcept { return slots_; }
  // An invalid id once the session's 32-bit sequence is used up: the wire form carries 48 bits
  // (epoch 16 + seq 32), so reusing a sequence would repeat a ClientOrderId within the session and
  // let a late venue message match the wrong order. The engine turns that into a kill switch.
  [[nodiscard]] ClientOrderId next_cl_ord_id() noexcept {
    if (FASTMM_UNLIKELY(seq_ >= max_seq_)) return ClientOrderId{};
    return make_cl_ord_id(epoch_, static_cast<std::uint32_t>(++seq_));
  }
  // Client order ids left in this session.
  [[nodiscard]] std::uint64_t ids_left() const noexcept { return max_seq_ - seq_; }
  [[nodiscard]] const OmsStats& stats() const noexcept { return stats_; }
  [[nodiscard]] std::uint32_t open_count() const noexcept { return stats_.open; }
  [[nodiscard]] std::uint32_t open_count(InstrumentId id) const noexcept {
    return open_per_inst_[id.value];
  }
  // Sum of leaves of open orders on (instrument, side): "in-flight same-side exposure".
  [[nodiscard]] Qty open_qty(InstrumentId id, Side s) const noexcept {
    return open_qty_[id.value][static_cast<std::size_t>(s)];
  }
  // The instruments whose open quantity changed since the last drain_open: fn(id, buy, sell) for
  // each, with its open buys and sells now (raw Qty), and the list starts again. The exposure
  // ledger (core/exposure.hpp) follows the open orders this way: the order paths only mark the
  // instrument, with no branch and no call.
  [[nodiscard]] bool open_dirty() const noexcept { return n_dirty_ != 0; }
  template <class Fn>
  void drain_open(Fn&& fn) const noexcept {
    for (std::uint32_t i = 0; i < n_dirty_; ++i) {
      const InstrumentId id = dirty_ids_[i];
      open_dirty_[id.value] = 0;
      fn(id, open_qty_[id.value][0].raw, open_qty_[id.value][1].raw);
    }
    n_dirty_ = 0;
  }
  // Best price among our own open orders on (instrument, side); Price{} if none. For STP.
  [[nodiscard]] Price best_own_px(InstrumentId id, Side s) const noexcept {
    return best_own_[id.value][static_cast<std::size_t>(s)];
  }

  // ---- outbound ---------------------------------------------------------------------------

  // `context`: the strategy's quote context of the order's side now (OrderTrail::context).
  Result<Handle<Order>, RejectReason> submit(const NewOrderRequest& req,
                                             ClientOrderId id,
                                             Timestamp now,
                                             const QuoteContext* context = nullptr) noexcept {
    if (FASTMM_UNLIKELY(req.instrument.value >= open_per_inst_.size()))
      return fail(RejectReason::InstrumentDisabled);
    if (FASTMM_UNLIKELY(open_handle(id).valid())) return fail(RejectReason::DuplicateId);
    const Handle<Order> h = pool_.allocate();
    if (FASTMM_UNLIKELY(!h.valid())) return fail(RejectReason::PoolExhausted);
    if (FASTMM_UNLIKELY(!add_open(id, h))) {
      pool_.free(h);
      return fail(RejectReason::PoolExhausted);
    }
    by_inst_.set(by_inst_.bucket(req.instrument.value), h.idx);
    Order& o = pool_.get(h);
    o = Order{};
    o.cl_ord_id = id;
    o.instrument = req.instrument;
    o.venue = req.venue;
    o.side = req.side;
    o.type = req.type;
    o.tif = req.tif;
    o.flags = static_cast<std::uint8_t>((req.post_only ? Order::kPostOnly : 0) |
                                        (req.reduce_only ? Order::kReduceOnly : 0));
    o.state = OrderState::PendingNew;
    o.price = req.price;
    o.qty = req.qty;
    o.created = now;
    o.user_tag = req.user_tag;
    OrderTrail& t = trails_[h.idx];
    t = OrderTrail{};
    t.times.sent = now;
    t.placed = now;
    t.placed_px = req.price;
    if (context != nullptr) t.context = *context;
    estimates_[h.idx] = Estimate{};  // terminate() moved the last order's to its record
    ++stats_.submitted;
    ++stats_.open;
    ++open_per_inst_[o.instrument.value];
    open_qty_[o.instrument.value][static_cast<std::size_t>(o.side)] += o.qty;
    open_changed(o.instrument);
    Price& best = best_own_[o.instrument.value][static_cast<std::size_t>(o.side)];
    if (best.is_zero() || better(o.side, o.price, best)) best = o.price;
    return h;
  }

  // `now`: the cancel's send time (OrderTrail::pending_sent).
  Result<void, RejectReason> request_cancel(Handle<Order> h, Timestamp now = {}) noexcept {
    if (!pool_.is_live(h)) return fail(RejectReason::UnknownOrder);
    Order& o = pool_.get(h);
    if (!o.is_working()) return fail(RejectReason::InvalidState);
    o.state = OrderState::PendingCancel;
    trails_[h.idx].pending_sent = now;
    return {};
  }

  // Cancel of an order that is still waiting for its ack (the ack-timeout sweep only). A venue
  // that never saw the order answers VenueUnknownOrder, and on_cancel_reject ends it.
  Result<void, RejectReason> request_cancel_unacked(Handle<Order> h, Timestamp now = {}) noexcept {
    if (!pool_.is_live(h)) return fail(RejectReason::UnknownOrder);
    Order& o = pool_.get(h);
    if (o.state != OrderState::PendingNew) return fail(RejectReason::InvalidState);
    o.state = OrderState::PendingCancel;
    trails_[h.idx].pending_sent = now;
    return {};
  }

  // new_id may equal the current id for venues that amend in place. `now`: the replace's send
  // time, which becomes OrderTimes::sent once it is acknowledged; `context`: the side's quote
  // context now, which becomes OrderTrail::context then.
  Result<void, RejectReason> request_replace(Handle<Order> h,
                                             ClientOrderId new_id,
                                             Price px,
                                             Qty qty,
                                             Timestamp now = {},
                                             const QuoteContext* context = nullptr) noexcept {
    if (!pool_.is_live(h)) return fail(RejectReason::UnknownOrder);
    Order& o = pool_.get(h);
    if (!o.is_working()) return fail(RejectReason::InvalidState);
    if (new_id != o.cl_ord_id) {
      if (open_handle(new_id).valid()) return fail(RejectReason::DuplicateId);
      if (!add_open(new_id, h)) return fail(RejectReason::PoolExhausted);
    }
    o.pending_cl_ord_id = new_id;
    o.pending_price = px;
    o.pending_qty = qty;
    o.state = OrderState::PendingReplace;
    OrderTrail& t = trails_[h.idx];
    t.pending_sent = now;
    t.pending_context = context != nullptr ? *context : QuoteContext{};
    return {};
  }

  // ---- inbound ----------------------------------------------------------------------------

  OmsUpdate on_ack(const OrderAckMsg& m) noexcept {
    OmsUpdate u;
    Handle<Order> h = lookup(m.cl_ord_id, u);
    if (!h.valid()) {
      if (!u.known) {
        u.action = OmsAction::CancelUnknown;  // a live order we do not know: cancel it
        ++stats_.unknown_ids;
      } else if (u.order.has(Order::kReconciled)) {
        // Reconciliation took it for gone, yet the venue has it (the snapshot missed an order
        // still in flight). Nothing tracks it any more: cancel it rather than leave it live.
        u.action = OmsAction::CancelUnknown;
      } else {
        u.action = OmsAction::Ignored;  // late ack for a terminal order
      }
      return u;
    }
    Order& o = pool_.get(h);
    u.prev = o.state;
    switch (o.state) {
      case OrderState::PendingNew:
        o.state = OrderState::Live;
        o.venue_order_id = m.venue_order_id;
        ++stats_.acked;
        u.changed = true;
        trails_[h.idx].times.venue_ack = m.hdr.exch_ts;
        trails_[h.idx].times.local_ack = m.hdr.recv_ts;
        break;
      case OrderState::PendingReplace:
        // Only the replacement's ack completes it (the same id for an in-place amend). An ack that
        // repeats the current id while a replace to a new id is in flight is a duplicate of the
        // original ack (Binance sends one from the WS API response and one from the user stream):
        // applying it would take the replace for confirmed, leave the new id mapped after the order
        // ends and let the new leg's ack read a freed slot while that order stays live untracked.
        if (m.cl_ord_id == o.pending_cl_ord_id) {
          const ClientOrderId old_id = o.cl_ord_id;
          const bool rekey = o.pending_cl_ord_id != o.cl_ord_id;
          // An in-place amend keeps the venue's order even when it is given a new client id
          // (Binance Spot keepPriority), so the fills booked against it stay.
          const bool new_venue_order = rekey && (m.flags & OrderAckMsg::kAmendedInPlace) == 0;
          apply_replace(u, h, o, rekey, new_venue_order);
          if (o.cl_ord_id != old_id) u.replaced_cl_ord_id = old_id;
          o.venue_order_id = m.venue_order_id;
          u.changed = true;
          OrderTrail& t = trails_[h.idx];
          t.times = OrderTimes{t.pending_sent, m.hdr.exch_ts, m.hdr.recv_ts};
          t.pending_sent = Timestamp{};
          t.context = t.pending_context;
          ++t.amends;
        } else {
          u.action = OmsAction::Ignored;
        }
        break;
      default:
        u.action = OmsAction::Ignored;  // duplicate ack
        // A venue that answers twice (API response and user stream) may put its time on either.
        if (m.cl_ord_id == o.cl_ord_id && !trails_[h.idx].times.venue_ack.valid())
          trails_[h.idx].times.venue_ack = m.hdr.exch_ts;
        break;
    }
    finish_update(u, h, o);
    return u;
  }

  OmsUpdate on_reject(const OrderRejectMsg& m) noexcept {
    OmsUpdate u;
    Handle<Order> h = lookup(m.cl_ord_id, u);
    if (!h.valid()) {
      u.action = OmsAction::Ignored;
      return u;
    }
    Order& o = pool_.get(h);
    u.prev = o.state;
    if (o.state == OrderState::PendingNew) {
      o.reject_reason = m.reason;
      u.refused = m.reason;
      ++stats_.rejected;
      terminate(u, h, o, OrderState::Rejected);
      return u;
    }
    if (o.state == OrderState::PendingReplace && m.cl_ord_id == o.pending_cl_ord_id) {
      // Replace failed. If the venue already cancelled the original (cancel-then-new
      // style replace) the order is gone; otherwise it keeps working unchanged.
      u.refused = m.reason;
      if (o.has(Order::kReplaceOldCanceled)) {
        clear_pending(o);
        terminate(u, h, o, OrderState::Canceled);
        return u;
      }
      clear_pending(o);
      trails_[h.idx].pending_sent = Timestamp{};
      o.state = o.cum_qty.is_zero() ? OrderState::Live : OrderState::PartiallyFilled;
      u.changed = true;
      finish_update(u, h, o);
      return u;
    }
    u.action = OmsAction::Ignored;
    finish_update(u, h, o);
    return u;
  }

  OmsUpdate on_cancel_ack(const OrderCancelAckMsg& m) noexcept {
    OmsUpdate u;
    Handle<Order> h = lookup(m.cl_ord_id, u);
    if (!h.valid()) {
      u.action = OmsAction::Ignored;
      return u;
    }
    Order& o = pool_.get(h);
    u.prev = o.state;
    absorb_cum(h, o, m.cum_qty, u);
    if (o.state == OrderState::PendingReplace && m.cl_ord_id == o.cl_ord_id) {
      // Old leg of a cancel-then-new replace: wait for the new leg's ack/reject.
      o.flags |= Order::kReplaceOldCanceled;
      finish_update(u, h, o);
      return u;
    }
    // The cancel raced a fill that finished the order: it is Filled, not Canceled.
    if (o.cum_qty >= o.qty) {
      ++stats_.filled;
      terminate(u, h, o, OrderState::Filled);
      return u;
    }
    if (o.state != OrderState::PendingCancel) {
      o.flags |= Order::kUnsolicitedCancel;
      ++stats_.unsolicited_cancels;
    }
    terminate(u, h, o, OrderState::Canceled);
    return u;
  }

  OmsUpdate on_cancel_reject(const OrderCancelRejectMsg& m) noexcept {
    OmsUpdate u;
    Handle<Order> h = lookup(m.cl_ord_id, u);
    if (!h.valid()) {
      u.action = OmsAction::Ignored;  // e.g. already filled: ignore
      return u;
    }
    Order& o = pool_.get(h);
    u.prev = o.state;
    if (o.state != OrderState::PendingCancel) {
      u.action = OmsAction::Ignored;
      finish_update(u, h, o);
      return u;
    }
    if (m.reason == RejectReason::VenueUnknownOrder) {
      // The venue has no such order: it is gone (filled/cancelled elsewhere).
      terminate(u, h, o, OrderState::Canceled);
      return u;
    }
    o.state = o.cum_qty.is_zero() ? OrderState::Live : OrderState::PartiallyFilled;
    trails_[h.idx].pending_sent = Timestamp{};
    o.cancel_attempts = static_cast<std::uint8_t>(o.cancel_attempts + 1);
    if (o.cancel_attempts > 3) u.action = OmsAction::ReconcileNeeded;
    u.changed = true;
    finish_update(u, h, o);
    return u;
  }

  OmsUpdate on_fill(const OrderFillMsg& m) noexcept {
    OmsUpdate u;
    u.fill_qty = m.qty;
    u.fill_px = m.price;
    if (!m.exec_id.empty() && !remember_exec(m)) {
      u.action = OmsAction::Duplicate;
      ++stats_.duplicates;
      return u;
    }
    Handle<Order> h = lookup(m.cl_ord_id, u);
    // A replayed execution may be one the venue already counted into a cum_qty the engine booked as
    // a synthetic fill. Taking that quantity out of the order's estimate here is what keeps it from
    // being booked twice, whether the order is still open or recently terminal.
    // A live execution can also arrive after the cum_qty that covers it: venues that publish order
    // states and executions on separate topics (Bybit's `order` and `execution`) may end an order
    // with its cumulative quantity first. The quantity was booked then as a synthetic fill; the
    // part of this execution at or below that cum_qty (this execution spans cum_qty - qty to
    // cum_qty on the venue's count) is the estimate being named, not new quantity.
    // Without a cum_qty (Deribit's trades) only an order that has ended can tell: the venue's
    // final cum_qty was all it will ever fill, so the execution is within the estimate.
    const bool replayed = (m.flags & OrderFillMsg::kReplayed) != 0;
    if (FASTMM_UNLIKELY(stats_.synthetic_pending != 0) && u.known) {
      if (!replayed && m.cum_qty.is_positive()) {
        const Qty booked = h.valid() ? pool_.get(h).cum_qty : u.order.cum_qty;
        Qty covered = booked - (m.cum_qty - m.qty);
        if (covered > m.qty) covered = m.qty;
        if (covered.is_positive()) take_synthetic(h, m.cl_ord_id, covered, u);
      } else if (replayed || !h.valid()) {
        take_synthetic(h, m.cl_ord_id, m.qty, u);
      }
    }
    ++stats_.fills;
    if (!h.valid()) {
      if (u.known) {
        u.action = OmsAction::LateFill;
        ++stats_.late_fills;
        late_fill(m, u);
      } else {
        u.action = OmsAction::UnknownFill;
        ++stats_.unknown_ids;
      }
      return u;
    }
    Order& o = pool_.get(h);
    u.prev = o.state;
    const Qty before = o.cum_qty;
    // Only the part the position does not already hold moves the order forward: a replayed
    // execution carries no cumulative quantity of its own.
    const Qty fresh = m.qty - u.corrected_qty;
    Qty cum = m.cum_qty.is_positive() ? m.cum_qty : o.cum_qty + fresh;
    if (cum < before) cum = before;  // out-of-order cum: never go backwards
    if (cum > o.qty) cum = o.qty;
    open_qty_[o.instrument.value][static_cast<std::size_t>(o.side)] -= (cum - before);
    open_changed(o.instrument);
    o.cum_qty = cum;
    if (o.venue_order_id.empty()) o.venue_order_id = m.venue_order_id;
    u.changed = true;
    if (o.cum_qty >= o.qty) {
      ++stats_.filled;
      terminate(u, h, o, OrderState::Filled);
      return u;
    }
    if (o.state == OrderState::Live || o.state == OrderState::PendingNew)
      o.state = OrderState::PartiallyFilled;
    finish_update(u, h, o);
    return u;
  }

  OmsUpdate on_expired(const OrderExpiredMsg& m) noexcept {
    OmsUpdate u;
    Handle<Order> h = lookup(m.cl_ord_id, u);
    if (!h.valid()) {
      u.action = OmsAction::Ignored;
      return u;
    }
    Order& o = pool_.get(h);
    u.prev = o.state;
    absorb_cum(h, o, m.cum_qty, u);
    if (o.cum_qty >= o.qty) {  // an IOC that filled completely is Filled, not Expired
      ++stats_.filled;
      terminate(u, h, o, OrderState::Filled);
      return u;
    }
    ++stats_.expired;
    terminate(u, h, o, OrderState::Expired);
    return u;
  }

  // ---- reconciliation ---------------------------------------------------------------------

  // Starts reconciling `venue`'s orders (an invalid venue: every venue). `sent_watermark` is the
  // highest id the venue had sent when it requested the snapshot: orders above it cannot be in the
  // snapshot, and reconcile_end() leaves them alone. Without it every unreported order ends.
  void reconcile_begin(VenueId venue = VenueId::invalid(),
                       std::optional<ClientOrderId> sent_watermark = std::nullopt) noexcept {
    ReconcileScope& sc = recon_scope_[venue.value];
    sc.bounded = sent_watermark.has_value();
    sc.watermark = sent_watermark.value_or(ClientOrderId{});
    pool_.for_each([&](Handle<Order>, Order& o) {
      if (in_scope(o, venue))
        o.flags &= static_cast<std::uint8_t>(~(Order::kSeenInReconcile | Order::kOpenAfterCancel));
    });
  }
  // Venue reports an open order. Unknown -> CancelUnknown (engine cancels by venue id).
  OmsUpdate reconcile_open_order(const ReconcileMsg& m) noexcept {
    OmsUpdate u;
    Handle<Order> h = lookup(m.cl_ord_id, u);
    if (!h.valid()) {
      u.action = OmsAction::CancelUnknown;
      ++stats_.unknown_ids;
      return u;
    }
    Order& o = pool_.get(h);
    u.prev = o.state;
    o.flags |= Order::kSeenInReconcile | Order::kReconciled;
    if (o.state == OrderState::PendingCancel) o.flags |= Order::kOpenAfterCancel;
    const bool settled = o.state == OrderState::PendingReplace && settle_lost_replace(m, u, h, o);
    if (!o.venue_order_id.empty() || !m.venue_order_id.empty()) o.venue_order_id = m.venue_order_id;
    absorb_cum(h, o, m.cum_qty, u);
    // The venue has it, so a new order was accepted. A cancel or replace whose reply is still on
    // the way is left pending: the reply settles the order (clearing it made that cancel ack look
    // unsolicited while the quote manager kept the order as a working quote).
    if (o.state == OrderState::PendingNew || settled) {
      o.state = o.cum_qty.is_zero() ? OrderState::Live : OrderState::PartiallyFilled;
      u.changed = true;
    }
    finish_update(u, h, o);
    return u;
  }
  // A reconciliation reports an order this OMS does not know that the engine takes over (an earlier
  // session of this engine left it resting, [engine] succession = "adopt"): it becomes an open
  // order as the snapshot describes it, working, its cumulative quantity the venue's. That quantity
  // is not a missed fill: the session that placed it booked its fills, and the venue's execution
  // replay books the rest. Ignored (u.changed false) for an id already known, a pool full and an
  // order the snapshot does not describe (no price or quantity, nothing left to fill).
  OmsUpdate adopt(const ReconcileMsg& m, std::uint32_t user_tag, Timestamp now) noexcept {
    OmsUpdate u;
    if (m.hdr.instrument.value >= open_per_inst_.size() || !m.cl_ord_id.valid() ||
        !m.price.is_positive() || !m.orig_qty.is_positive() || m.cum_qty >= m.orig_qty ||
        ids_.find(m.cl_ord_id) != nullptr)
      return u;
    const Handle<Order> h = pool_.allocate();
    if (!h.valid()) return u;
    if (!add_open(m.cl_ord_id, h)) {
      pool_.free(h);
      return u;
    }
    by_inst_.set(by_inst_.bucket(m.hdr.instrument.value), h.idx);
    Order& o = pool_.get(h);
    o = Order{};
    o.cl_ord_id = m.cl_ord_id;
    o.venue_order_id = m.venue_order_id;
    o.instrument = m.hdr.instrument;
    o.venue = m.hdr.venue;
    o.side = m.side;
    o.type = m.type;
    o.tif = m.tif;
    o.flags =
        static_cast<std::uint8_t>(Order::kReconciled | Order::kSeenInReconcile | Order::kSynthetic |
                                  (m.type == OrderType::PostOnly ? Order::kPostOnly : 0));
    o.state = m.cum_qty.is_positive() ? OrderState::PartiallyFilled : OrderState::Live;
    o.price = m.price;
    o.qty = m.orig_qty;
    o.cum_qty = m.cum_qty.is_positive() ? m.cum_qty : Qty{};
    o.created = now;
    o.user_tag = user_tag;
    OrderTrail& t = trails_[h.idx];
    t = OrderTrail{};
    t.times.sent = now;
    t.times.local_ack = now;
    t.placed = now;
    t.placed_px = m.price;
    estimates_[h.idx] = Estimate{};
    ++stats_.adopted;
    ++stats_.open;
    ++open_per_inst_[o.instrument.value];
    open_qty_[o.instrument.value][static_cast<std::size_t>(o.side)] += o.leaves_qty();
    open_changed(o.instrument);
    Price& best = best_own_[o.instrument.value][static_cast<std::size_t>(o.side)];
    if (best.is_zero() || better(o.side, o.price, best)) best = o.price;
    u.prev = OrderState::PendingNew;
    u.known = true;
    u.changed = true;
    finish_update(u, h, o);
    return u;
  }
  // Every open order of `venue` (invalid: every venue) the snapshot did not report is marked
  // Canceled, except orders sent after the snapshot was requested (see reconcile_begin).
  // F(const OmsUpdate&) runs after each order ends and outside the pool iteration, so it may place
  // or cancel orders.
  template <class F>
  void reconcile_end(F&& f, VenueId venue = VenueId::invalid()) noexcept {
    const ReconcileScope& sc = recon_scope_[venue.value];
    HandleLists::List unseen = scratch_.take();
    pool_.for_each([&](Handle<Order> h, const Order& o) {
      if (!in_scope(o, venue) || o.has(Order::kSeenInReconcile)) return;
      if (sc.bounded && o.cl_ord_id.value > sc.watermark.value) return;  // not sent yet
      static_cast<void>(unseen.push_back(h));
    });
    for (const Handle<Order> h : unseen) {
      if (!pool_.is_live(h)) continue;
      Order& o = pool_.get(h);
      OmsUpdate u;
      u.prev = o.state;
      u.known = true;
      o.flags |= Order::kReconciled;
      // Working quantity nobody accounted for: the snapshot proves the order is over, not how it
      // ended. Treating it as cancelled is a guess, so report it instead of hiding it.
      if (o.leaves_qty().is_positive()) {
        u.unresolved_qty = o.leaves_qty();
        ++stats_.reconcile_unresolved;
      }
      terminate(u, h, o, OrderState::Canceled, /*by_reconcile=*/true);
      f(u);
    }
  }

  // ---- ack timeout ------------------------------------------------------------------------

  // Orders still PendingNew `timeout` after they were submitted: the request or its ack was lost,
  // and nothing else ever frees them. They hold a pool slot, a max_open_orders slot and same-side
  // open quantity that feeds max_position, so the engine force-cancels them (the venue may know
  // the order even though we never saw its ack). F(Handle<Order>, const Order&) runs outside the
  // pool iteration, so it may send. Returns the number reported.
  template <class F>
  std::size_t sweep_pending(Timestamp now, Duration timeout, F&& f) noexcept {
    if (timeout.ns <= 0) return 0;
    HandleLists::List stale = scratch_.take();
    pool_.for_each([&](Handle<Order> h, const Order& o) {
      if (o.state != OrderState::PendingNew || !o.created.valid()) return;
      if (now - o.created < timeout) return;
      static_cast<void>(stale.push_back(h));
    });
    for (const Handle<Order> h : stale) {
      if (!pool_.is_live(h)) continue;
      ++stats_.ack_timeouts;
      f(h, pool_.get(h));
    }
    return stale.size();
  }

  // ---- queries ----------------------------------------------------------------------------

  [[nodiscard]] const Order& get(Handle<Order> h) const noexcept { return pool_.get(h); }
  [[nodiscard]] Order& get(Handle<Order> h) noexcept { return pool_.get(h); }
  [[nodiscard]] bool is_live(Handle<Order> h) const noexcept { return pool_.is_live(h); }
  // Send and ack times of an open order.
  [[nodiscard]] const OrderTimes& times(Handle<Order> h) const noexcept {
    return trails_[h.idx].times;
  }
  // How the order `id` names got where it is: an open order's (its own id or a pending replace's),
  // else a recently terminal one's as it ended; nullptr for an id the OMS does not remember.
  [[nodiscard]] const OrderTrail* trail(ClientOrderId id) const noexcept {
    const std::uint32_t* v = ids_.find(id);
    if (v == nullptr) return nullptr;
    if ((*v & kTerminalRef) == 0) return &trails_[*v];
    const std::uint64_t pos = terminal_pos(id);
    if (recently_terminal_.at_pos(pos) == nullptr) return nullptr;
    return &terminal_trails_[pos & (kRecentlyTerminal - 1)];
  }
  [[nodiscard]] Handle<Order> find(ClientOrderId id) const noexcept { return open_handle(id); }
  [[nodiscard]] OrderClass classify(ClientOrderId id) const noexcept {
    if (open_handle(id).valid()) return OrderClass::Open;
    if (find_terminal(id) != nullptr) return OrderClass::RecentlyTerminal;
    return OrderClass::Unknown;
  }
  // Ascending handle order (deterministic). F(Handle<Order>, const Order&).
  template <class F>
  void for_each_open_order(F&& f) const noexcept {
    pool_.for_each([&](Handle<Order> h, const Order& o) { f(h, o); });
  }
  template <class F>
  void for_each_open_order(InstrumentId id, F&& f) const noexcept {
    by_inst_.for_each(by_inst_.bucket(id.value), [&](std::uint32_t idx) {
      const Order& o = pool_.get(Handle<Order>{idx});
      if (o.instrument == id) f(Handle<Order>{idx}, o);
    });
  }
  void warm_up() noexcept { pool_.warm_up(); }

 private:
  // Quantity booked at `price` because a venue message reported it as cumulative and no execution
  // ever named it (Engine::book_missed_fill). It stays with the order until an execution does.
  struct Estimate {
    Qty qty;
    Price price;
  };
  struct TerminalRecord {
    ClientOrderId cl_ord_id;
    Price price;
    Qty qty;
    Qty cum_qty;
    InstrumentId instrument;
    VenueId venue;
    OrderState state;
    Side side;
    bool by_reconcile;  // marked Canceled by reconcile_end(), not reported by the venue
    Estimate estimate;  // the order's estimate no execution has named yet
  };
  struct ReconcileScope {
    ClientOrderId watermark{};
    bool bounded = false;
  };

  [[nodiscard]] static bool in_scope(const Order& o, VenueId venue) noexcept {
    return !venue.valid() || o.venue == venue;
  }

  // A venue message carries more cumulative quantity than the fills we booked: the difference
  // traded while we were not listening. Advance cum_qty (and the open-quantity accounting) and
  // report the difference so the caller can book it; without that the position, the PnL and the
  // max-loss budget silently lose those fills.
  void absorb_cum(Handle<Order> h, Order& o, Qty reported, OmsUpdate& u) noexcept {
    Qty cum = reported;
    if (cum > o.qty) cum = o.qty;
    if (cum <= o.cum_qty) return;
    const Qty diff = cum - o.cum_qty;
    open_qty_[o.instrument.value][static_cast<std::size_t>(o.side)] -= diff;
    open_changed(o.instrument);
    o.cum_qty = cum;
    u.missed_qty += diff;
    u.changed = true;
    ++stats_.missed_fills;
    note_synthetic(estimates_[h.idx], diff, o.price);
  }

  // ---- synthetic fills waiting to be named ------------------------------------------------

  // The engine is about to book `qty` at `px` without knowing what it really traded at. Remember
  // it with the order so a later execution corrects it instead of adding it again. No order holds
  // one in normal operation (synthetic_pending is 0), which is the only test on_fill pays for this.
  void note_synthetic(Estimate& e, Qty qty, Price px) noexcept {
    if (!e.qty.is_positive()) ++stats_.synthetic_pending;
    e.qty += qty;
    e.price = px;
  }

  // Takes up to `qty` of the order's outstanding estimate into `u`: the open order `h`, else the
  // recently terminal order `id`.
  void take_synthetic(Handle<Order> h, ClientOrderId id, Qty qty, OmsUpdate& u) noexcept {
    Estimate* e = nullptr;
    if (h.valid()) {
      e = &estimates_[h.idx];
    } else if (TerminalRecord* r = find_terminal(id); r != nullptr) {
      e = &r->estimate;
    }
    if (e == nullptr || !e->qty.is_positive()) return;
    u.corrected_qty = qty < e->qty ? qty : e->qty;
    u.synthetic_px = e->price;
    e->qty -= u.corrected_qty;
    ++stats_.corrected_fills;
    if (!e->qty.is_positive()) {
      *e = Estimate{};
      --stats_.synthetic_pending;
    }
  }

  // ---- ids_ -------------------------------------------------------------------------------

  // The pool slot of the open order `id` names (its own id or a pending replace's).
  [[nodiscard]] Handle<Order> open_handle(ClientOrderId id) const noexcept {
    const std::uint32_t* v = ids_.find(id);
    return v == nullptr || (*v & kTerminalRef) != 0 ? Handle<Order>{} : Handle<Order>{*v};
  }
  // Maps `id` to the open order `h`, over a terminal record the id may still name. False when the
  // map is full.
  [[nodiscard]] bool add_open(ClientOrderId id, Handle<Order> h) noexcept {
    return ids_.assign(id, h.idx) != nullptr;
  }
  // Unmaps `id` if it names an open order (not if it already names its terminal record).
  void drop_open(ClientOrderId id) noexcept {
    const std::uint32_t* v = ids_.find(id);
    if (v != nullptr && (*v & kTerminalRef) == 0) ids_.erase(id);
  }
  [[nodiscard]] static constexpr std::uint32_t terminal_ref(std::uint64_t pos) noexcept {
    return kTerminalRef | static_cast<std::uint32_t>(pos & (kRecentlyTerminal - 1));
  }
  // The ring position of the newest terminal record of `id`: next_pos(), where at_pos() finds
  // nothing, when `id` names none.
  [[nodiscard]] std::uint64_t terminal_pos(ClientOrderId id) const noexcept {
    const std::uint32_t* v = ids_.find(id);
    if (v == nullptr || (*v & kTerminalRef) == 0) return recently_terminal_.next_pos();
    const std::uint64_t head = recently_terminal_.head_pos();
    return head + ((*v - head) & (kRecentlyTerminal - 1));
  }
  // The newest terminal record of `id`: an id the OMS never had (another client's order on a
  // shared account) costs one hash probe, not a walk of the ring.
  [[nodiscard]] const TerminalRecord* find_terminal(ClientOrderId id) const noexcept {
    return recently_terminal_.at_pos(terminal_pos(id));
  }
  [[nodiscard]] TerminalRecord* find_terminal(ClientOrderId id) noexcept {
    return recently_terminal_.at_pos(terminal_pos(id));
  }

  // Adds the record of `o`, ended in `state` with the estimate `e`, to the recently terminal
  // orders. The oldest one leaves when they are full, and with it the last means of telling an
  // execution of that order from a foreign one: an estimate it still held is reported in `u` rather
  // than dropped without a trace. The record is built in the ring: one built on the stack and
  // copied there was read back over the narrower stores that had just written it, which the store
  // buffer cannot forward.
  void remember_terminal(const Order& o,
                         OrderState state,
                         bool by_reconcile,
                         const Estimate& e,
                         const OrderTrail& trail,
                         OmsUpdate& u) noexcept {
    if (recently_terminal_.full()) {
      const TerminalRecord& gone = recently_terminal_.front();
      if (FASTMM_UNLIKELY(gone.estimate.qty.is_positive())) {
        u.forgotten_qty = gone.estimate.qty;
        u.forgotten_id = gone.cl_ord_id;
        ++stats_.synthetic_forgotten;
        --stats_.synthetic_pending;
      }
      // An id names its newest record: unmap it only if that is the one leaving.
      const std::uint32_t* v = ids_.find(gone.cl_ord_id);
      if (v != nullptr && *v == terminal_ref(recently_terminal_.head_pos()))
        ids_.erase(gone.cl_ord_id);
    }
    // The id that named the open order names its terminal record from now on.
    static_cast<void>(ids_.assign(o.cl_ord_id, terminal_ref(recently_terminal_.next_pos())));
    terminal_trails_[recently_terminal_.next_pos() & (kRecentlyTerminal - 1)] = trail;
    static_cast<void>(recently_terminal_.emplace(o.cl_ord_id,
                                                 o.price,
                                                 o.qty,
                                                 o.cum_qty,
                                                 o.instrument,
                                                 o.venue,
                                                 state,
                                                 o.side,
                                                 by_reconcile,
                                                 e));
  }

  // A fill for an order that already ended: a cancel ack (or a cancel reject for an order the venue
  // no longer has) overtook the execution. The terminal record takes the quantity, so a later
  // duplicate or replay of the order reads the right cum_qty, and an order the fill completes is
  // Filled, not Canceled. u.changed tells the engine to write the corrected order.
  void late_fill(const OrderFillMsg& m, OmsUpdate& u) noexcept {
    TerminalRecord* r = find_terminal(m.cl_ord_id);
    if (r == nullptr) return;
    u.prev = r->state;
    const Qty fresh = m.qty - u.corrected_qty;
    Qty cum = m.cum_qty.is_positive() ? m.cum_qty : r->cum_qty + fresh;
    if (cum > r->qty) cum = r->qty;
    if (cum <= r->cum_qty) return;
    r->cum_qty = cum;
    if (cum >= r->qty && (r->state == OrderState::Canceled || r->state == OrderState::Expired)) {
      r->state = OrderState::Filled;
      ++stats_.filled;
    }
    u.order.cum_qty = r->cum_qty;
    u.order.state = r->state;
    u.changed = true;
  }

  // Finds an open order; sets u.known if the id is open or recently terminal.
  Handle<Order> lookup(ClientOrderId id, OmsUpdate& u) noexcept {
    const std::uint32_t* v = ids_.find(id);
    if (v == nullptr) return Handle<Order>{};
    if ((*v & kTerminalRef) == 0) {
      u.known = true;
      u.handle = Handle<Order>{*v};
      return u.handle;
    }
    const TerminalRecord* r = find_terminal(id);
    if (r != nullptr) {
      // The slot is gone; a late fill still needs to know what it was for.
      u.known = true;
      u.order.cl_ord_id = r->cl_ord_id;
      u.order.instrument = r->instrument;
      u.order.venue = r->venue;
      u.order.side = r->side;
      u.order.state = r->state;
      u.order.price = r->price;
      u.order.qty = r->qty;
      u.order.cum_qty = r->cum_qty;
      if (r->by_reconcile) u.order.flags |= Order::kReconciled;
    }
    return Handle<Order>{};
  }

  void finish_update(OmsUpdate& u, Handle<Order> h, const Order& o) noexcept {
    u.order = o;
    u.handle = h;
    u.times = trails_[h.idx].times;
    u.slot = h;
  }

  // `rekey`: the replacement carries a new client id. `new_venue_order`: it is a different order
  // on the venue (cancel-replace), so its cumulative quantity starts at zero; an in-place amend
  // rekeys without that.
  void apply_replace(
      OmsUpdate& u, Handle<Order> h, Order& o, bool rekey, bool new_venue_order) noexcept {
    const std::size_t s = static_cast<std::size_t>(o.side);
    Qty& open = open_qty_[o.instrument.value][s];
    open -= o.leaves_qty();
    Estimate& e = estimates_[h.idx];
    if (rekey && new_venue_order && FASTMM_UNLIKELY(e.qty.is_positive())) {
      // The old leg ended with quantity booked as an estimate (its cancel ack reported a cum_qty no
      // fill covered), and its executions still name its id. It keeps a terminal record, like any
      // ended order, so that they correct the estimate rather than add to it; the new leg starts
      // with none.
      const OrderState end = o.cum_qty >= o.qty ? OrderState::Filled : OrderState::Canceled;
      remember_terminal(o, end, false, e, trails_[h.idx], u);
      e = Estimate{};
    }
    if (rekey) {
      drop_open(o.cl_ord_id);
      o.cl_ord_id = o.pending_cl_ord_id;
    }
    if (new_venue_order) o.cum_qty = Qty{};
    const Price old_px = o.price;
    o.price = o.pending_price;
    o.qty = o.pending_qty;
    if (o.cum_qty > o.qty) o.cum_qty = o.qty;
    open += o.leaves_qty();
    open_changed(o.instrument);
    o.pending_cl_ord_id = ClientOrderId{};
    o.pending_price = Price{};
    o.pending_qty = Qty{};
    o.flags &= static_cast<std::uint8_t>(~Order::kReplaceOldCanceled);
    o.state = o.cum_qty.is_zero() ? OrderState::Live : OrderState::PartiallyFilled;
    Price& best = best_own_[o.instrument.value][s];
    if (best.is_zero() || better(o.side, o.price, best)) {
      best = o.price;
    } else if (old_px == best) {
      recompute_best_own(o.instrument, o.side);
    }
  }
  // The snapshot lists an order whose replace was sent below its watermark: the venue answered
  // everything up to there or never will (the request or its reply went with a connection), so no
  // ack or reject is coming and the order would stay pending, at a price it may not have. The
  // snapshot says which it is: under the replacement's id, or amended to its price and quantity,
  // the replace was made; otherwise it was not. False when it is left pending.
  bool settle_lost_replace(const ReconcileMsg& m,
                           OmsUpdate& u,
                           Handle<Order> h,
                           Order& o) noexcept {
    const ReconcileScope& sc = recon_scope_[m.hdr.venue.value];
    const ClientOrderId next = o.pending_cl_ord_id;
    if (!sc.bounded || next == o.cl_ord_id || next.value > sc.watermark.value) return false;
    const ClientOrderId old_id = o.cl_ord_id;
    if (m.cl_ord_id == next) {
      apply_replace(u, h, o, /*rekey=*/true, m.venue_order_id != o.venue_order_id);
      u.replaced_cl_ord_id = old_id;
    } else if (!m.price.is_positive()) {
      return false;  // the connector does not say what rests
    } else if (m.price == o.pending_price && m.orig_qty == o.pending_qty &&
               (m.price != o.price || m.orig_qty != o.qty)) {
      apply_replace(u, h, o, /*rekey=*/false, /*new_venue_order=*/false);
      drop_open(next);  // the venue names the amended order by its old id
    } else {
      clear_pending(o);
    }
    trails_[h.idx].pending_sent = Timestamp{};
    ++stats_.lost_replaces;
    return true;
  }
  // The instrument's open quantity changed: drain_open reports it once.
  FASTMM_FORCE_INLINE void open_changed(InstrumentId id) noexcept {
    std::uint8_t& d = open_dirty_[id.value];
    if (d != 0) return;
    d = 1;
    dirty_ids_[n_dirty_++] = id;
  }
  void clear_pending(Order& o) noexcept {
    if (o.pending_cl_ord_id.valid() && o.pending_cl_ord_id != o.cl_ord_id)
      drop_open(o.pending_cl_ord_id);
    o.pending_cl_ord_id = ClientOrderId{};
    o.pending_price = Price{};
    o.pending_qty = Qty{};
    o.flags &= static_cast<std::uint8_t>(~Order::kReplaceOldCanceled);
  }

  FASTMM_HOT void terminate(OmsUpdate& u,
                            Handle<Order> h,
                            Order& o,
                            OrderState final_state,
                            bool by_reconcile = false) noexcept {
    o.state = final_state;
    if (final_state == OrderState::Canceled) ++stats_.canceled;
    --stats_.open;
    --open_per_inst_[o.instrument.value];
    const std::size_t s = static_cast<std::size_t>(o.side);
    open_qty_[o.instrument.value][s] -= o.leaves_qty();
    open_changed(o.instrument);
    if (o.pending_cl_ord_id.valid() && o.pending_cl_ord_id != o.cl_ord_id)
      drop_open(o.pending_cl_ord_id);
    // The estimate goes with the order into its terminal record, which its id names from now on:
    // executions of it are told from foreign ones for as long as that record lasts.
    remember_terminal(o, final_state, by_reconcile, estimates_[h.idx], trails_[h.idx], u);
    estimates_[h.idx] = Estimate{};
    u.order = o;
    u.handle = Handle<Order>{};
    u.times = trails_[h.idx].times;
    u.slot = h;
    u.changed = true;
    u.terminal = true;
    const InstrumentId inst = o.instrument;
    const Side side = o.side;
    const Price px = o.price;
    by_inst_.clear(by_inst_.bucket(inst.value), h.idx);
    pool_.free(h);
    if (px == best_own_[inst.value][s]) recompute_best_own(inst, side);
  }

  // Scans the instrument's live orders (by_inst_), not every live order.
  void recompute_best_own(InstrumentId inst, Side side) noexcept {
    Price best{};
    by_inst_.for_each(by_inst_.bucket(inst.value), [&](std::uint32_t idx) {
      const Order& o = pool_.get(Handle<Order>{idx});
      if (o.side != side || o.instrument != inst) return;
      if (best.is_zero() || better(side, o.price, best)) best = o.price;
    });
    best_own_[inst.value][static_cast<std::size_t>(side)] = best;
  }

  // An execution is what the venue says it is: its id on that instrument and side (the two halves
  // of a self-trade share an id). Not the order it names: the private stream names it and a
  // replayed trade history may not (a venue order id the connector no longer maps), and keying on
  // the order booked such an execution twice.
  bool remember_exec(const OrderFillMsg& m) noexcept {
    const std::uint64_t key = m.exec_id.hash() ^
                              (static_cast<std::uint64_t>(m.hdr.instrument.value) << 1U) ^
                              (static_cast<std::uint64_t>(m.side) * 0x9E3779B97F4A7C15ULL);
    return exec_seen_.assign(key, 1);
  }

  std::uint16_t epoch_;
  std::uint64_t max_seq_;
  std::uint64_t seq_ = 0;  // 64-bit so the comparison with max_seq_ cannot itself wrap
  OmsStats stats_{};
  std::size_t slots_;
  Pool<Order, kDefaultOrderSlots> pool_;
  // The pool slots of each instrument's live orders, for for_each_open_order(id) in slot order and
  // recompute_best_own.
  BucketBits by_inst_;
  // Each open order's ids (its own and a pending replace's) to its pool slot, and each recently
  // terminal order's id to its newest record in recently_terminal_ (kTerminalRef | ring slot). An
  // order that ends keeps its entry, which names the record from then on, so terminate() moves no
  // id between maps; the record leaving the ring takes the entry out.
  static constexpr std::uint32_t kTerminalRef = 1U << 31;
  static_assert(kOrderSlotLimit < kTerminalRef && kRecentlyTerminal <= kTerminalRef);
  OpenHashMap<ClientOrderId, std::uint32_t, kDefaultOrderSlots * 4> ids_;
  RingBuffer<TerminalRecord, kRecentlyTerminal> recently_terminal_;
  RecentMap<std::uint64_t, std::uint8_t, kExecMemory> exec_seen_;
  FixedArray<std::array<Price, 2>> best_own_{max_instruments()};
  FixedArray<std::array<Qty, 2>> open_qty_{max_instruments()};
  FixedArray<std::uint32_t> open_per_inst_{max_instruments()};
  // open_changed / drain_open: each instrument at most once in dirty_ids_.
  mutable FixedArray<std::uint8_t> open_dirty_{max_instruments()};
  mutable FixedArray<InstrumentId> dirty_ids_{max_instruments()};
  mutable std::uint32_t n_dirty_ = 0;
  ReconcileScope recon_scope_[std::numeric_limits<VenueId::rep_type>::max() + 1U] = {};
  // OrderTrail by pool slot, apart from Order so the order record keeps its 128-byte layout, and by
  // recently_terminal_ ring slot for the orders that ended (on the heap: the OMS is large already).
  std::unique_ptr<OrderTrail[]> trails_;
  std::unique_ptr<OrderTrail[]> terminal_trails_ =
      std::make_unique<OrderTrail[]>(kRecentlyTerminal);
  // Each open order's estimate (absorb_cum), by pool slot; terminate() moves it to the order's
  // terminal record.
  std::unique_ptr<Estimate[]> estimates_;
  HandleLists scratch_;  // reconcile_end's and sweep_pending's lists
};

}  // namespace fastmm
