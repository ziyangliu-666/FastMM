#pragma once
// AccountBook: the positions of an account on one venue, as fastmm-gateway sees them. Every
// execution that passes through is booked once (keyed like the OMS dedupe: venue execution id,
// instrument, side) into a PositionTracker, valued as the engine values its own: at the venue's
// mark while it is fresh with [accounting] mark = "venue" (a PerpBook, core/perp_book.hpp), else at
// the mid of the venue's books; so is every funding payment (keyed like the engine's: venue id,
// instrument).
// check_exposure() is the account's version of RiskEngine's portfolio check. Single-threaded: it
// belongs to the venue's network thread.
#include "fastmm/core/book/l2_book.hpp"
#include "fastmm/core/containers/recent_map.hpp"
#include "fastmm/core/enums.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/fx.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/perp_book.hpp"
#include "fastmm/core/position.hpp"
#include "fastmm/core/time.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace fastmm {

class AccountBook {
 public:
  // As deep as a snapshot message (and so any connector's snapshot) can be: the gateway gives an
  // attaching strategy a snapshot of this book, and an engine book (256 levels) built from it
  // then holds what one built from the venue's own snapshot would. The mids are the engine's.
  using Book = L2Book<kMaxBookLevelsPerMsg>;
  // Executions remembered for the dedupe, per venue.
  static constexpr std::size_t kExecWindow = std::size_t{1} << 16;

  // With an active FxPlan the positions also keep their totals per currency
  // (PositionTracker::native), which the gateway converts at its rates.
  AccountBook(const InstrumentTable& insts,
              VenueId venue,
              const FxPlan& fx = {},
              const PerpConfig& perp = {})
      : insts_(&insts), seen_(std::make_unique<Seen>()), books_(max_instruments()) {
    for (const Instrument& i : insts) {
      if (i.venue == venue) books_[i.id.value] = std::make_unique<Book>();
    }
    pos_.set_accounting(fx);
    perp_.configure(perp);
  }

  [[nodiscard]] const PositionTracker& positions() const noexcept { return pos_; }
  // An instrument listed while the gateway runs (on `venue`, in currency `ccy` of the FxPlan): it
  // gets its book. Allocates; the venue's network thread.
  void list(const Instrument& inst, VenueId venue, std::uint8_t ccy) {
    if (inst.venue != venue || inst.id.value >= books_.size() || books_[inst.id.value]) return;
    books_[inst.id.value] = std::make_unique<Book>();
    pos_.set_currency(inst.id, ccy);
  }

  // Has this execution been booked? Remembers it if not, with `tag` (the gateway's attribution of
  // it). An execution without an id cannot be recognised again and counts as new, as in the OMS.
  [[nodiscard]] bool first_time(const OrderFillMsg& m, std::uint8_t tag = 1) noexcept {
    if (m.exec_id.empty()) return true;
    const std::uint64_t key = exec_key(m);
    if (seen_->contains(key)) return false;
    return seen_->assign(key, tag);
  }
  // The tag a booked execution was remembered with; nullptr when it was not booked (or has left
  // the window, or has no id).
  [[nodiscard]] const std::uint8_t* booked_as(const OrderFillMsg& m) const noexcept {
    return m.exec_id.empty() ? nullptr : seen_->find(exec_key(m));
  }
  // A booked execution's tag changes.
  void retag(const OrderFillMsg& m, std::uint8_t tag) noexcept {
    if (!m.exec_id.empty()) static_cast<void>(seen_->assign(exec_key(m), tag));
  }

  // Has this funding payment been booked? Remembers it if not, as first_time() does executions.
  [[nodiscard]] bool first_time(const FundingMsg& m) noexcept {
    if (m.funding_id.empty()) return true;
    const std::uint64_t key =
        m.funding_id.hash() ^
        (static_cast<std::uint64_t>(m.hdr.instrument.value) * 0x9E3779B97F4A7C15ULL) ^ kFundingKey;
    return seen_->assign(key, 1);
  }
  // Books a funding payment first_time() accepted into its instrument's realized PnL, as
  // Engine::on_funding does. An asset other than the instrument's settlement currency is not
  // booked (returns false).
  bool book(const FundingMsg& m) noexcept {
    const InstrumentId id = m.hdr.instrument;
    if (!insts_->contains(id)) return false;
    const Instrument& inst = insts_->get(id);
    const std::string_view ccy = inst.settlement_ccy();
    if (!m.asset.empty() && !ccy.empty() && !same_currency(m.asset.view(), ccy)) return false;
    pos_.on_funding(id, m.amount);
    return true;
  }

  // Books an execution first_time() accepted, as Engine::on_fill books one: commission in the base
  // asset changes the quantity held and costs fee * price; in another asset it is not valued; an
  // out-of-range fee_asset counts as quote.
  void book(const OrderFillMsg& m) noexcept {
    const InstrumentId id = m.hdr.instrument;
    if (!insts_->contains(id)) return;
    const Instrument& inst = insts_->get(id);
    const Qty booked = held_qty(m);
    Notional fee = m.fee;
    if (m.fee_asset == FeeAsset::Base) {
      fee = inst.notional(m.price, Qty::from_raw(m.fee.raw));
    } else if (m.fee_asset == FeeAsset::Other) {
      fee = Notional{};
    }
    if (booked.is_positive()) pos_.on_fill(id, m.side, m.price, booked, fee, inst);
  }
  // The quantity book() adds to the position (a base-asset commission taken off a buy, added to a
  // sell), unsigned.
  [[nodiscard]] static Qty held_qty(const OrderFillMsg& m) noexcept {
    if (m.fee_asset != FeeAsset::Base) return m.qty;
    const Qty fee_base = Qty::from_raw(m.fee.raw);
    const Qty held = m.side == Side::Buy ? m.qty - fee_base : m.qty + fee_base;
    return held.raw > 0 ? held : m.qty;
  }
  // The signed change book() makes to the position.
  [[nodiscard]] static std::int64_t position_change(const OrderFillMsg& m) noexcept {
    const std::int64_t q = held_qty(m).raw;
    return m.side == Side::Buy ? q : -q;
  }

  // A position the account holds (a strategy's store, a venue's position record).
  void set_position(InstrumentId id, Qty qty, Price avg_px) noexcept {
    if (insts_->contains(id)) pos_.set(id, qty, avg_px, insts_->get(id));
  }
  // Another holder's position joins the account's (a second strategy's store on a shared
  // instrument): the quantities add; the average price is the weighted one when both lie on the
  // same side, else the larger one's.
  void add_position(InstrumentId id, Qty qty, Price avg_px) noexcept {
    if (!insts_->contains(id) || qty.is_zero()) return;
    const Position& p = pos_.get(id);
    const std::int64_t q0 = p.qty.raw;
    const std::int64_t q1 = qty.raw;
    const std::int64_t q = q0 + q1;
    Price avg = avg_px;
    if (q == 0) {
      avg = Price{};
    } else if (q0 != 0 && (q0 > 0) == (q1 > 0)) {
      const Int128 w =
          static_cast<Int128>(q0) * p.avg_px.raw + static_cast<Int128>(q1) * avg_px.raw;
      avg = Price::from_raw(static_cast<std::int64_t>(w / q));
    } else if (q0 != 0 && (q0 < 0 ? -q0 : q0) > (q1 < 0 ? -q1 : q1)) {
      avg = p.avg_px;
    }
    pos_.set(id, Qty::from_raw(q), avg, insts_->get(id));
  }

  // Market data: the book, and the mid values the position when it is valid and no fresh venue
  // mark does (`now`: the clock the venue marks are aged on). Returns true when the book is valid.
  bool on_book(const BookDeltaMsg& d, Timestamp now = {}) noexcept {
    const InstrumentId id = d.hdr.instrument;
    if (id.value >= books_.size() || books_[id.value] == nullptr) return false;
    Book& b = *books_[id.value];
    b.apply_delta(d);
    if (!b.is_valid()) return false;
    if (!perp_.marking() || perp_.mid_marks(id, now)) pos_.mark(id, b.mid(), insts_->get(id));
    return true;
  }
  // A venue's mark, index and funding of one of its derivatives, arrived at `now`. Returns true
  // when its mark values the position from now on.
  bool on_perp_state(const PerpStateMsg& m, Timestamp now) noexcept {
    const InstrumentId id = m.hdr.instrument;
    if (id.value >= books_.size() || books_[id.value] == nullptr) return false;
    if (!perp_.on_report(m, now)) return false;
    pos_.mark(id, m.mark_price, insts_->get(id));
    return true;
  }
  [[nodiscard]] const PerpBook& perps() const noexcept { return perp_; }
  // The fields of `id` that are fresh at `now`, as one message stamped with the venue time of the
  // last report (an attaching strategy's engine starts its table from it). False when none is.
  bool perp_snapshot(InstrumentId id,
                     VenueId venue,
                     Timestamp now,
                     PerpStateMsg& out) const noexcept {
    const PerpRow& r = perp_.row(id);
    if (r.reports == 0) return false;
    init_header(out, EventType::PerpState, id, venue);
    out.hdr.exch_ts = r.venue_ts;
    out.fields = 0;
    if (perp_.mark(id, now).usable()) {
      out.mark_price = r.mark;
      out.fields |= PerpStateMsg::kMark;
    }
    if (perp_.index(id, now).usable()) {
      out.index_price = r.index;
      out.fields |= PerpStateMsg::kIndex;
    }
    if (r.funding_at.valid() && !perp_.funding(id, now).stale) {
      out.funding_rate = r.funding_rate;
      out.funding_interval = r.funding_interval;
      out.next_funding = r.next_funding;
      out.fields |= PerpStateMsg::kFunding;
    }
    if (r.open_interest_at.valid() && now - r.open_interest_at <= perp_.config().stale_funding) {
      out.open_interest = r.open_interest;
      out.fields |= PerpStateMsg::kOpenInterest;
    }
    return out.fields != 0;
  }
  // The book of an instrument of this venue; nullptr for another venue's.
  [[nodiscard]] const Book* book(InstrumentId id) const noexcept {
    return id.value < books_.size() ? books_[id.value].get() : nullptr;
  }
  // A market-data channel that is not live: its books start over, as the engine's do. One naming
  // an instrument (a per-symbol resync) clears that book only; the venue re-sends that one alone.
  void on_connection_state(const ConnectionStateMsg& m) noexcept {
    if (m.channel != 0 || m.state == ConnState::Live) return;
    const InstrumentId only = m.hdr.instrument;
    if (only.valid()) {
      if (only.value < books_.size() && books_[only.value] != nullptr) books_[only.value]->clear();
      return;
    }
    for (auto& b : books_) {
      if (b != nullptr) b->clear();
    }
  }

 private:
  // Funding keys share the execution window; this keeps them apart from execution keys.
  static constexpr std::uint64_t kFundingKey = 0xF0D1'46E5'0000'0001ULL;
  [[nodiscard]] static std::uint64_t exec_key(const OrderFillMsg& m) noexcept {
    return m.exec_id.hash() ^ (static_cast<std::uint64_t>(m.hdr.instrument.value) << 1U) ^
           (static_cast<std::uint64_t>(m.side) * 0x9E3779B97F4A7C15ULL);
  }
  using Seen = RecentMap<std::uint64_t, std::uint8_t, kExecWindow>;
  PositionTracker pos_;
  PerpBook perp_;
  const InstrumentTable* insts_;
  std::unique_ptr<Seen> seen_;
  std::vector<std::unique_ptr<Book>> books_;
};

// The account's exposure limits on one order of `qty`, as RiskEngine checks [risk]'s: the order's
// notional on top of the positions marked now. The part of it that takes its instrument's
// position towards zero always passes; past zero, the gross cap takes the part opened and the net
// cap the whole order, which passes when it brings a net already over the cap towards zero.
// 0 = no limit.
[[nodiscard]] inline RejectReason check_exposure(const Position& pos,
                                                 Side side,
                                                 Qty qty,
                                                 Notional notional,
                                                 Notional gross,
                                                 Notional net,
                                                 Notional max_gross,
                                                 Notional max_net) noexcept {
  const std::int64_t opens = opening_qty(pos.qty.raw, side, 0, qty.raw);
  if (opens == 0) return RejectReason::None;
  if (max_gross.is_positive() && gross + notional_share(notional, opens, qty.raw) > max_gross)
    return RejectReason::GatewayGrossNotional;
  if (max_net.is_positive()) {
    const Notional after = net + (side == Side::Buy ? notional : Notional{} - notional);
    if (after.abs() > max_net && after.abs() > net.abs()) return RejectReason::GatewayNetNotional;
  }
  return RejectReason::None;
}

}  // namespace fastmm
