#pragma once
// BalanceBook: the account's balances per venue and asset (BalanceMsg), and what the engine's own
// orders and fills did to them since the venue last reported. The engine keeps one for its own
// orders; fastmm-gateway keeps one per venue for the orders of every attached strategy.
//
// Rows: one per (venue, asset) a spot instrument names as base or quote or a derivative settles
// in, resolved when the table is built, and one account row per venue with derivatives
// (BalanceMsg::kAccount). A report for
// another asset is not kept (counted). Nothing here allocates after build().
//
// Account pools (core/account_pool.hpp): an instrument whose venue has members gets the same rows
// and the same per-instrument state once more per member, and every order call names the account
// the order went to (`account`, invalid: the instrument's own venue). A member's rows are reported
// by the member's own BalanceMsg.
//
// The estimate. A venue report is the account as of its venue time (hdr.exch_ts). It counts the
// orders the venue had acknowledged; an order still waiting for its ack keeps its hold on top of
// the report, until its ack says whether the report had it (stamped at or before the report's
// time). From there each of our own events moves the estimate, unless the venue stamped the event
// at or before the report's time (the report has it already); the events of an order the venue has
// not acknowledged always count:
//   * an order holds part of a row: a spot buy its notional plus the taker fee in the quote asset,
//     a spot sell its quantity in the base asset, a derivative its initial margin (notional times
//     [[instruments]] initial_margin; reduce-only orders hold nothing) in its margin row. A
//     derivative's buys and sells on one instrument net: the larger side holds. Holding moves an
//     amount from free to locked; an order's end, fill or amend moves it back or changes it.
//   * a fill moves the assets: a spot buy adds the base (less a base-asset fee) and takes the
//     notional (and a quote-asset fee) from the quote; a sell the reverse. A derivative fill moves
//     the position's initial margin at the fill price into locked, and takes the fee.
// The next report replaces the estimate, and what the estimate moved for events the venue stamped
// after the report's time moves it again: a report can reach the engine after such an event
// (Binance answers an order on its WS API 1-5 ms before the user stream pushes the account as it
// was before the order), and the report does not have the order's hold yet, or still has a
// cancelled order's. Those moves are kept per row until a report stamped at or after them
// (kMaxMoves, the oldest dropped first). What it can miss: an event that reaches the engine after a
// report that already counted it and carries no venue time, and an ack without a venue time (its
// hold stays counted twice until the next report).
//
// Unified collateral (CollateralPlan, core/account_pool.hpp): the venues of one exchange account
// that share their collateral keep one set of rows, under the account's first venue (its domain).
// A spot buy on one and a derivative's margin on another hold from the same row, and either
// venue's report sets it. A snapshot (kSnapshot ... kSnapshotEnd) of one of them clears only the
// rows that venue reports or, never reported, its instruments use: the other venue's account row
// and assets stay.
//
// A pool treasury's hold (reserve): an amount of a row the treasury is about to transfer out,
// taken from the free estimate on top of every report until it is given back, so no order is sized
// against it. The transfer itself (transfer()) moves the estimate like a fill, stamped, until a
// report stamped at or after it has it.
//
// The pre-trade check (covers): what the order adds to its row's holds (its hold less what the
// order it replaces held; for a derivative, what it adds to the larger side) must not exceed the
// row's free estimate, and a derivative needs a free estimate of zero or more. A derivative order
// that is reduce-only or reduces its position passes; one on an instrument without an initial
// margin rate passes while the available margin is positive. A row the venue has not reported
// does not refuse anything.
#include "fastmm/core/account_pool.hpp"
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/containers/ring_buffer.hpp"
#include "fastmm/core/enums.hpp"
#include "fastmm/core/fees.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/fixed_string.hpp"
#include "fastmm/core/fx.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/strong_id.hpp"
#include "fastmm/core/time.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

namespace fastmm {

// [risk] check_balance and the initial margin rate of each instrument ([[instruments]]
// initial_margin, a fraction of the notional; zero: none configured).
struct BalanceConfig {
  bool check = true;
  FixedArray<Ratio> initial_margin{max_instruments()};
};

// One asset on one venue now (BalanceBook::balance, StrategyContext::balance). free, locked and
// total are the estimate; equity and maintenance are the venue's last report.
struct Balance {
  Notional free;
  Notional locked;
  Notional total;
  Notional equity;
  Notional maintenance;
  Timestamp as_of;     // venue time of the last report
  bool known = false;  // the venue has reported it
};

// A venue's margin (StrategyContext::margin): its account row when the venue reports one, else the
// row of the settlement asset of its first derivative.
struct Margin {
  Notional available;  // Balance::free
  Notional initial;    // Balance::locked
  Notional maintenance;
  Notional equity;
  Notional wallet;  // Balance::total
  FixedString<8> asset;
  Timestamp as_of;
  bool account = false;  // the account's cross-collateral margin (BalanceMsg::kAccount)
  bool known = false;
};

struct BalanceStats {
  std::uint64_t reports = 0;        // BalanceMsg applied
  std::uint64_t untracked = 0;      // ... naming an asset no instrument of the venue uses
  std::uint64_t snapshots = 0;      // snapshots ended (kSnapshotEnd)
  std::uint64_t moves_dropped = 0;  // stamped moves dropped before a report covered them (full)
};

class BalanceBook {
 public:
  static constexpr std::uint16_t kNone = 0xFFFF;
  static constexpr std::size_t kMaxVenueSlots = 256;
  static constexpr std::size_t kMaxMoves = 1024;  // stamped moves no report has covered yet

  // One row as the status file and the monitors read it.
  struct Row {
    VenueId venue{};  // the venue, or the domain of the venues that share it (CollateralPlan)
    FixedString<8> asset{};
    bool account = false;
    bool reported = false;
    std::int64_t free = 0;  // raw amounts in the asset
    std::int64_t locked = 0;
    std::int64_t total = 0;
    std::int64_t equity = 0;
    std::int64_t maintenance = 0;
    // What the venue last said can leave the account (BalanceMsg::kWithdrawable); -1: it never
    // said, `free` can. A report without it keeps the last one.
    std::int64_t withdrawable = -1;
    Timestamp as_of{};
    VenueMask named = 0;        // venues whose open or last snapshot named it
    VenueMask seen = 0;         // venues that have reported it
    VenueMask users = 0;        // venues whose instruments hold from it
    std::int64_t reserved = 0;  // a pool treasury's hold, out of `free` (reserve)

    // What an internal transfer can take now: the free estimate, capped by what the venue lets
    // leave.
    [[nodiscard]] std::int64_t transferable() const noexcept {
      return withdrawable < 0 ? free : std::min(free, withdrawable);
    }
  };

  // Builds the rows from the instruments. `fees`: the taker rate a spot buy holds on top of its
  // notional. `pools`: the account pools, whose members get the instrument's rows and state too.
  // `collateral`: the venues that share their rows (also for add()). Allocates; call before the
  // session runs.
  void build(const InstrumentTable& insts,
             const FeeTable& fees = {},
             const BalanceConfig& cfg = {},
             const PoolPlan* pools = nullptr,
             const CollateralPlan* collateral = nullptr) {
    rows_.clear();
    rows_.reserve(2 * insts.size() + 16);
    moves_.clear();
    inst_.fill(Inst{});
    members_.clear();
    for (VenueState& v : venues_) v = VenueState{};
    check_ = cfg.check;
    collateral_ = collateral != nullptr ? *collateral : CollateralPlan{};
    for (const Instrument& i : insts) {
      if (i.id.value >= inst_.size()) continue;
      Inst& in = inst_[i.id.value];
      place(in, i, i.venue, fees, cfg);
      if (pools == nullptr || !pools->pooled(i.venue)) continue;
      const PoolMembers& m = pools->members(i.venue);
      in.first_member = static_cast<std::uint16_t>(members_.size());
      for (std::size_t k = 1; k < m.size(); ++k) {
        place(members_.emplace_back(), i, m[k], fees, cfg);
        ++in.n_members;
      }
    }
  }

  // Room for `instruments` instruments, each traded through up to `accounts` accounts (a pool's
  // primary and members; 1 without pools), so that add() does not allocate: an instrument brings
  // at most two rows (base and quote, or its margin asset) on each of its accounts, and a copy of
  // its state per member.
  void reserve(std::size_t instruments, std::size_t accounts) {
    accounts = std::max<std::size_t>(accounts, 1);
    rows_.reserve(rows_.size() + (2 * instruments * accounts) + 16);
    if (accounts > 1) members_.reserve(members_.size() + (instruments * (accounts - 1)));
  }
  // An instrument listed while the session runs: its rows and rates, as build() makes them. An
  // asset no row kept yet is unreported until the venue's next report names it. Allocates only past
  // reserve().
  void add(const Instrument& i,
           const FeeTable& fees = {},
           const BalanceConfig& cfg = {},
           const PoolPlan* pools = nullptr) {
    if (i.id.value >= inst_.size()) return;
    Inst& in = inst_[i.id.value];
    place(in, i, i.venue, fees, cfg);
    if (pools == nullptr || !pools->pooled(i.venue)) return;
    const PoolMembers& m = pools->members(i.venue);
    in.first_member = static_cast<std::uint16_t>(members_.size());
    for (std::size_t k = 1; k < m.size(); ++k) {
      place(members_.emplace_back(), i, m[k], fees, cfg);
      ++in.n_members;
    }
  }

  [[nodiscard]] bool live() const noexcept { return live_; }
  [[nodiscard]] bool check_enabled() const noexcept { return check_; }
  // [risk] check_balance at run time (fastmm-ctl limits check_balance=...).
  void set_check(bool on) noexcept { check_ = on; }
  [[nodiscard]] const BalanceStats& stats() const noexcept { return stats_; }
  [[nodiscard]] std::size_t size() const noexcept { return rows_.size(); }
  [[nodiscard]] const Row& row(std::size_t i) const noexcept { return rows_[i]; }

  // A venue report. False when it names an asset the table does not keep (still ends a snapshot).
  bool on_report(const BalanceMsg& m) noexcept {
    live_ = true;
    ++stats_.reports;
    const VenueId v = m.hdr.venue;
    const VenueId d = collateral_.of(v);
    VenueState& vs = venues_[v.value];
    if ((m.flags & (BalanceMsg::kSnapshot | BalanceMsg::kSnapshotEnd)) != 0 && !vs.in_snapshot) {
      vs.in_snapshot = true;
      for (Row& row : rows_) {
        if (row.venue == d) row.named &= ~venue_mask(v);
      }
    }
    const bool account = (m.flags & BalanceMsg::kAccount) != 0;
    std::uint16_t r = kNone;
    if (account) {
      r = venues_[d.value].account_row;
    } else if (!m.asset.empty()) {
      r = find(m.hdr.venue, m.asset.view());
    }
    if (r != kNone) {
      Row& row = rows_[r];
      row.free = m.free.raw;
      row.locked = m.locked.raw;
      row.total = m.total.raw;
      row.equity = m.equity.raw;
      row.maintenance = m.maintenance.raw;
      if ((m.flags & BalanceMsg::kWithdrawable) != 0) row.withdrawable = m.withdrawable.raw;
      row.as_of = m.hdr.exch_ts;
      row.reported = true;
      row.named |= venue_mask(v);
      row.seen |= venue_mask(v);
      if (account) {
        row.asset = m.asset;
        if (!venues_[d.value].account_reported) use_account(d, r);
      }
      rebase(r);
    } else if (!m.asset.empty()) {
      ++stats_.untracked;
    }
    if ((m.flags & BalanceMsg::kSnapshotEnd) != 0) end_snapshot(m.hdr.venue, m.hdr.exch_ts);
    return r != kNone;
  }

  // A pool treasury holds `delta` more of `asset` on `venue` out of the free estimate (negative:
  // gives it back). False when the table does not keep the row.
  bool reserve(VenueId venue, std::string_view asset, std::int64_t delta) noexcept {
    const std::uint16_t r = find(venue, asset);
    if (r == kNone) return false;
    rows_[r].reserved += delta;
    rows_[r].free -= delta;
    return true;
  }
  // What `venue` has free of `asset` now (raw); kUnreported when the row is not kept or reported.
  [[nodiscard]] std::int64_t free_of(VenueId venue, std::string_view asset) const noexcept {
    const std::uint16_t r = find(venue, asset);
    return r == kNone || !rows_[r].reported ? kUnreported : rows_[r].free;
  }
  // An internal transfer moved `delta` of `asset` on `venue` at venue time `venue_ts`: the
  // estimate moves, and a report older than `venue_ts` gets the move again.
  void transfer(VenueId venue,
                std::string_view asset,
                std::int64_t delta,
                Timestamp venue_ts) noexcept {
    move_asset(find(venue, asset), delta, venue_ts);
  }

  // What an order of `leaves` at `px` holds, in its row's asset (raw); see the header.
  [[nodiscard]] std::int64_t hold(InstrumentId id,
                                  const Instrument& inst,
                                  Side side,
                                  Price px,
                                  Qty leaves,
                                  bool reduce_only,
                                  VenueId account = {}) const noexcept {
    if (id.value >= inst_.size() || !leaves.is_positive()) return 0;
    const Inst& in = slot(id, account);
    if (!in.derivative) {
      if (side == Side::Sell) return leaves.raw;
      return with_fee(inst.notional(px, leaves).raw, in.taker_cbps);
    }
    if (reduce_only || in.im_raw == 0) return 0;
    return margin_of(inst.notional(px, leaves).raw, in.im_raw);
  }

  // An order's hold went from `before` to `after` (hold()) at venue time `venue_ts` (invalid: not
  // stamped). `unacked`: the venue has not acknowledged the order, so no report has its hold. An
  // event of an acknowledged order that the row's last report already counted changes nothing.
  void move_hold(InstrumentId id,
                 Side side,
                 std::int64_t before,
                 std::int64_t after,
                 Timestamp venue_ts,
                 bool unacked,
                 VenueId account = {}) noexcept {
    if (id.value >= inst_.size() || before == after) return;
    Inst& in = slot(id, account);
    std::uint16_t r = kNone;
    std::int64_t delta = after - before;
    if (unacked) in.unacked[static_cast<std::size_t>(side)] += delta;
    if (!in.derivative) {
      r = side == Side::Buy ? in.quote : in.base;
    } else {
      const std::int64_t was = std::max(in.side_hold[0], in.side_hold[1]);
      in.side_hold[static_cast<std::size_t>(side)] += delta;
      delta = std::max(in.side_hold[0], in.side_hold[1]) - was;
      r = in.margin;
    }
    if (r == kNone || delta == 0) return;
    Row& row = rows_[r];
    if (!unacked && counted(row, venue_ts)) return;
    row.free -= delta;
    row.locked += delta;
    if (!unacked) note(r, venue_ts, -delta, delta, 0);
  }

  // The venue acknowledged an order holding `amount`, at venue time `venue_ts`. Its hold was kept
  // on top of the reports since it was sent; one stamped at or before the row's last report had it,
  // and the estimate gives the extra back. One stamped after it is in the estimate already, and
  // stays on top of the reports older than the ack.
  void acknowledge(InstrumentId id,
                   Side side,
                   std::int64_t amount,
                   Timestamp venue_ts,
                   VenueId account = {}) noexcept {
    if (id.value >= inst_.size() || amount == 0) return;
    Inst& in = slot(id, account);
    const std::uint16_t r = row_of(in, side);
    const std::int64_t before = r == kNone ? 0 : in_flight(in, side, r);
    in.unacked[static_cast<std::size_t>(side)] -= amount;
    if (r == kNone) return;
    const std::int64_t back = before - in_flight(in, side, r);
    if (!counted(rows_[r], venue_ts)) {
      note(r, venue_ts, -back, back, 0);
      return;
    }
    rows_[r].free += back;
    rows_[r].locked -= back;
  }

  // A fill of `qty` at `px` and what it moved. `pos_before` / `pos_after`: the instrument's
  // position (raw contracts) around it, for a derivative's margin. `fee` in `fee_asset`.
  void on_fill(InstrumentId id,
               const Instrument& inst,
               Side side,
               Price px,
               Qty qty,
               Notional fee,
               FeeAsset fee_asset,
               std::int64_t pos_before,
               std::int64_t pos_after,
               Timestamp venue_ts,
               VenueId account = {}) noexcept {
    if (id.value >= inst_.size()) return;
    const Inst& in = slot(id, account);
    if (!in.derivative) {
      std::int64_t base = side == Side::Buy ? qty.raw : -qty.raw;
      const std::int64_t n = inst.notional(px, qty).raw;
      std::int64_t quote = side == Side::Buy ? -n : n;
      if (fee_asset == FeeAsset::Base) base -= fee.raw;
      if (fee_asset == FeeAsset::Quote) quote -= fee.raw;
      move_asset(in.base, base, venue_ts);
      move_asset(in.quote, quote, venue_ts);
      return;
    }
    if (in.margin == kNone) return;
    Row& row = rows_[in.margin];
    if (counted(row, venue_ts)) return;
    std::int64_t im = 0;
    if (in.im_raw != 0) {
      const auto abs = [](std::int64_t v) { return v < 0 ? -v : v; };
      im = margin_of(inst.notional(px, Qty::from_raw(abs(pos_after))).raw, in.im_raw) -
           margin_of(inst.notional(px, Qty::from_raw(abs(pos_before))).raw, in.im_raw);
    }
    // The settlement asset: the quote of a linear contract, the base of an inverse one.
    const bool settles =
        inst.inverse() ? fee_asset == FeeAsset::Base : fee_asset == FeeAsset::Quote;
    const std::int64_t f = settles ? fee.raw : 0;
    row.free -= im + f;
    row.locked += im;
    row.total -= f;
    row.equity -= f;
    note(in.margin, venue_ts, -(im + f), im, -f);
  }

  // An execution names `qty` that a synthetic fill (Engine::book_missed_fill) moved at `estimate`:
  // the base moved already, so only the quote's difference between the two prices moves. A
  // derivative's margin is left as the estimate put it.
  void correct_fill(InstrumentId id,
                    const Instrument& inst,
                    Side side,
                    Price estimate,
                    Price px,
                    Qty qty,
                    Timestamp venue_ts,
                    VenueId account = {}) noexcept {
    if (id.value >= inst_.size() || !qty.is_positive() || estimate == px) return;
    const Inst& in = slot(id, account);
    if (in.derivative) return;
    const std::int64_t d = inst.notional(px, qty).raw - inst.notional(estimate, qty).raw;
    move_asset(in.quote, side == Side::Buy ? -d : d, venue_ts);
  }

  // Does the balance cover an order of `qty` at `px` on `side`? `replaced_hold`: what the order it
  // replaces holds (0 for a new order). `reduces`: it only takes the position towards zero.
  [[nodiscard]] bool covers(InstrumentId id,
                            const Instrument& inst,
                            Side side,
                            Price px,
                            Qty qty,
                            std::int64_t replaced_hold,
                            bool reduce_only,
                            bool reduces,
                            VenueId account = {}) const noexcept {
    if (id.value >= inst_.size()) return true;
    const Inst& in = slot(id, account);
    const std::uint16_t r = in.derivative ? in.margin : side == Side::Buy ? in.quote : in.base;
    if (r == kNone || !rows_[r].reported) return true;
    if (in.derivative && (reduce_only || reduces)) return true;
    const std::int64_t free = rows_[r].free;
    if (!in.derivative) {
      const std::int64_t need = hold(id, inst, side, px, qty, false, account) - replaced_hold;
      return need <= 0 || need <= free;
    }
    if (in.im_raw == 0) return free > 0;
    // What the instrument's larger side would add.
    std::array<std::int64_t, 2> sides = in.side_hold;
    sides[static_cast<std::size_t>(side)] +=
        hold(id, inst, side, px, qty, false, account) - replaced_hold;
    const std::int64_t need =
        std::max(sides[0], sides[1]) - std::max(in.side_hold[0], in.side_hold[1]);
    return need < 0 || (free >= 0 && need <= free);
  }

  // The largest quantity of `id` on `side` at `px` the balance covers, rounded down to the lot;
  // Qty::max() while its row is unreported (or a derivative without a margin rate has margin left).
  [[nodiscard]] Qty room(InstrumentId id,
                         const Instrument& inst,
                         Side side,
                         Price px,
                         VenueId account = {}) const noexcept {
    if (id.value >= inst_.size()) return Qty::max();
    const Inst& in = slot(id, account);
    const std::uint16_t r = in.derivative ? in.margin : side == Side::Buy ? in.quote : in.base;
    if (r == kNone || !rows_[r].reported) return Qty::max();
    const std::int64_t free = rows_[r].free;
    if (free <= 0) return Qty{};
    std::int64_t q = 0;
    if (!in.derivative && side == Side::Sell) {
      q = free;
    } else {
      if (in.derivative && in.im_raw == 0) return Qty::max();
      if (!px.is_positive() || !inst.contract_multiplier.is_positive()) return Qty{};
      // What one unit of quantity holds: its notional (price * multiplier, or multiplier / price
      // for an inverse contract) times (1 + taker fee) or the margin rate. An estimate for sizing,
      // in double; covers() is the exact check.
      const double p = static_cast<double>(px.raw) / kFixedScale;
      const double mult = static_cast<double>(inst.contract_multiplier.raw) / kFixedScale;
      const double unit = inst.inverse() ? mult / p : p * mult;
      const double rate = in.derivative ? static_cast<double>(in.im_raw) / kFixedScale
                                        : 1.0 + static_cast<double>(in.taker_cbps) / 1e6;
      const double per = unit * rate;
      if (!(per > 0.0)) return Qty{};
      const double v = static_cast<double>(free) / per;  // raw quantity
      q = v >= 9.2e18 ? std::numeric_limits<std::int64_t>::max() : static_cast<std::int64_t>(v);
      // The double may round up across a boundary covers() then refuses: one lot less is safe.
      if (q > 0 && !covers(id,
                           inst,
                           side,
                           px,
                           Qty::from_raw(q - (q % std::max<std::int64_t>(inst.lot.raw, 1))),
                           0,
                           false,
                           false,
                           account))
        q -= std::max<std::int64_t>(inst.lot.raw, 1);
    }
    if (inst.lot.is_positive()) q -= q % inst.lot.raw;
    return Qty::from_raw(q);
  }

  static constexpr std::int64_t kUnreported = std::numeric_limits<std::int64_t>::min();
  // The base asset's total (free plus locked, raw) of spot instrument `id` on `account` (invalid:
  // its own venue); kUnreported for a derivative and while the row is not reported.
  [[nodiscard]] std::int64_t base_total(InstrumentId id, VenueId account = {}) const noexcept {
    if (id.value >= inst_.size()) return kUnreported;
    const Inst& in = slot(id, account);
    if (in.derivative || in.base == kNone || !rows_[in.base].reported) return kUnreported;
    return rows_[in.base].total;
  }

  // One asset of a venue; unknown for an asset the table does not keep or the venue has not
  // reported.
  [[nodiscard]] Balance balance(VenueId venue, std::string_view asset) const noexcept {
    const std::uint16_t r = find(venue, asset);
    return r == kNone ? Balance{} : to_balance(rows_[r]);
  }
  [[nodiscard]] Margin margin(VenueId venue) const noexcept {
    const VenueState& vs = venues_[collateral_.of(venue).value];
    const std::uint16_t r = vs.account_reported ? vs.account_row : vs.margin_default;
    Margin m;
    if (r == kNone) return m;
    const Row& row = rows_[r];
    m.asset = row.asset;
    m.account = row.account;
    if (!row.reported) return m;
    m.known = true;
    m.available = Notional::from_raw(row.free);
    m.initial = Notional::from_raw(row.locked);
    m.maintenance = Notional::from_raw(row.maintenance);
    m.equity = Notional::from_raw(row.equity);
    m.wallet = Notional::from_raw(row.total);
    m.as_of = row.as_of;
    return m;
  }
  [[nodiscard]] static Balance to_balance(const Row& row) noexcept {
    Balance b;
    if (!row.reported) return b;
    b.known = true;
    b.free = Notional::from_raw(row.free);
    b.locked = Notional::from_raw(row.locked);
    b.total = Notional::from_raw(row.total);
    b.equity = Notional::from_raw(row.equity);
    b.maintenance = Notional::from_raw(row.maintenance);
    b.as_of = row.as_of;
    return b;
  }

 private:
  struct Inst {
    VenueId venue{};
    bool derivative = false;
    std::int32_t taker_cbps = 0;
    std::int64_t im_raw = 0;
    std::uint16_t base = kNone;
    std::uint16_t quote = kNone;
    std::uint16_t settle = kNone;
    std::uint16_t margin = kNone;  // the settlement asset's row, or the account row once reported
    std::array<std::int64_t, 2> side_hold{};  // derivative: sum of its orders' holds per side
    std::array<std::int64_t, 2> unacked{};    // ... of the orders the venue has not acknowledged
    // The instrument's state on the members of its venue's pool: members_[first_member ..
    // first_member + n_members), in PoolPlan::members order after the primary.
    std::uint16_t first_member = kNone;
    std::uint8_t n_members = 0;
  };
  // A move of a reported row for an event stamped after the row's report (note, rebase).
  struct Move {
    Timestamp venue_ts;
    std::int64_t free = 0;
    std::int64_t locked = 0;
    std::int64_t total = 0;  // and equity
    std::uint16_t row = kNone;
  };
  // Per venue: in_snapshot. Per domain (the venue the rows are kept under): the rest.
  struct VenueState {
    std::uint16_t account_row = kNone;
    std::uint16_t margin_default = kNone;  // the first derivative's settlement row
    bool in_snapshot = false;
    bool account_reported = false;
  };

  // The rows and rates of `i` on `venue` (the instrument's own, or a pool member's).
  void place(Inst& in,
             const Instrument& i,
             VenueId venue,
             const FeeTable& fees,
             const BalanceConfig& cfg) {
    in.venue = venue;
    in.derivative = i.is_derivative();
    in.taker_cbps = std::max<std::int32_t>(fees.schedule(i.id).taker_cbps, 0);
    const std::size_t k = i.id.value;
    in.im_raw = k < cfg.initial_margin.size() && cfg.initial_margin[k].raw > 0
                    ? cfg.initial_margin[k].raw
                    : 0;
    if (!in.derivative) {
      in.base = row_for(venue, i.base.view(), false);
      in.quote = row_for(venue, i.quote.view(), false);
    } else {
      in.settle = row_for(venue, i.settlement_ccy(), false);
      in.margin = in.settle;
      VenueState& vs = venues_[collateral_.of(venue).value];
      if (vs.account_row == kNone) vs.account_row = add_row(venue, "", true);
      rows_[vs.account_row].users |= venue_mask(venue);
      if (vs.margin_default == kNone) vs.margin_default = in.settle;
      // A venue whose domain reported its account row already draws on it.
      if (vs.account_reported) in.margin = vs.account_row;
    }
  }
  // The state of instrument `id` on `account`: its own venue's (also for an invalid or unknown
  // account), else the member's.
  [[nodiscard]] const Inst& slot(InstrumentId id, VenueId account) const noexcept {
    const Inst& in = inst_[id.value];
    if (FASTMM_LIKELY(in.n_members == 0) || !account.valid() || account == in.venue) return in;
    for (std::size_t k = 0; k < in.n_members; ++k) {
      const Inst& m = members_[in.first_member + k];
      if (m.venue == account) return m;
    }
    return in;
  }
  [[nodiscard]] Inst& slot(InstrumentId id, VenueId account) noexcept {
    return const_cast<Inst&>(std::as_const(*this).slot(id, account));
  }
  // Every instrument state whose rows are kept under `domain`: the instruments' own and the pool
  // members', on the domain's venues.
  template <class F>
  void for_each_on(VenueId domain, F&& f) {
    for (Inst& in : inst_) {
      if (in.venue.valid() && collateral_.of(in.venue) == domain) f(in);
    }
    for (Inst& in : members_) {
      if (collateral_.of(in.venue) == domain) f(in);
    }
  }
  // The row an order of `in` on `side` holds from.
  [[nodiscard]] static std::uint16_t row_of(const Inst& in, Side side) noexcept {
    if (in.derivative) return in.margin;
    return side == Side::Buy ? in.quote : in.base;
  }
  // What the unacknowledged orders of `in` hold of row `r` on top of a report: a spot side's own
  // holds; for a derivative, what they add to the larger side.
  [[nodiscard]] static std::int64_t in_flight(const Inst& in, Side side, std::uint16_t r) noexcept {
    if (row_of(in, side) != r) return 0;
    if (!in.derivative) return in.unacked[static_cast<std::size_t>(side)];
    return std::max(in.side_hold[0], in.side_hold[1]) -
           std::max(in.side_hold[0] - in.unacked[0], in.side_hold[1] - in.unacked[1]);
  }
  // A report set row `r`: the orders the venue has not acknowledged hold on top of it.
  void add_in_flight(std::uint16_t r) noexcept {
    std::int64_t extra = 0;
    for_each_on(rows_[r].venue, [&](const Inst& in) {
      if (in.derivative) {
        extra += in_flight(in, Side::Buy, r);
      } else {
        extra += in_flight(in, Side::Buy, r) + in_flight(in, Side::Sell, r);
      }
    });
    rows_[r].free -= extra;
    rows_[r].locked += extra;
  }
  // A report set row `r`: the orders in flight hold on top of it, and the moves stamped after it
  // move it again. The moves it covers are done.
  void rebase(std::uint16_t r) noexcept {
    add_in_flight(r);
    Row& row = rows_[r];
    row.free -= row.reserved;
    // Compacts in order: each move leaves the front and the ones still pending go to the back.
    const std::size_t n = moves_.size();
    for (std::size_t k = 0; k < n; ++k) {
      Move m;
      moves_.pop(m);
      if (m.row == r) {
        if (!row.as_of.valid() || m.venue_ts <= row.as_of) continue;
        row.free += m.free;
        row.locked += m.locked;
        row.total += m.total;
        row.equity += m.total;
      }
      moves_.push(m);
    }
  }
  // The estimate moved reported row `r` for an event stamped `venue_ts` after its report: a report
  // older than the event (rebase) does not have it. `total` moves the equity too.
  void note(std::uint16_t r,
            Timestamp venue_ts,
            std::int64_t free,
            std::int64_t locked,
            std::int64_t total) noexcept {
    if (!venue_ts.valid() || !rows_[r].reported) return;
    if (moves_.full()) ++stats_.moves_dropped;  // push() drops the oldest, in O(1)
    moves_.push(Move{venue_ts, free, locked, total, r});
  }
  // An event the report already counted: the venue stamped it at or before the report's time.
  [[nodiscard]] static bool counted(const Row& row, Timestamp venue_ts) noexcept {
    return row.reported && venue_ts.valid() && row.as_of.valid() && venue_ts <= row.as_of;
  }
  void move_asset(std::uint16_t r, std::int64_t d, Timestamp venue_ts) noexcept {
    if (r == kNone || d == 0) return;
    Row& row = rows_[r];
    if (counted(row, venue_ts)) return;
    row.free += d;
    row.total += d;
    row.equity += d;
    note(r, venue_ts, d, 0, d);
  }
  // notional * (1 + cbps / 1e6), the fee rounded up.
  [[nodiscard]] static std::int64_t with_fee(std::int64_t n, std::int32_t cbps) noexcept {
    if (cbps <= 0 || n <= 0) return n;
    return n + static_cast<std::int64_t>((static_cast<Int128>(n) * cbps + 999'999) / 1'000'000);
  }
  // notional * rate, rounded up.
  [[nodiscard]] static std::int64_t margin_of(std::int64_t n, std::int64_t rate_raw) noexcept {
    if (n <= 0) return 0;
    return static_cast<std::int64_t>((static_cast<Int128>(n) * rate_raw + kFixedScale - 1) /
                                     kFixedScale);
  }
  [[nodiscard]] std::uint16_t find(VenueId venue, std::string_view asset) const noexcept {
    const VenueId d = collateral_.of(venue);
    for (std::size_t i = 0; i < rows_.size(); ++i) {
      const Row& r = rows_[i];
      if (!r.account && r.venue == d && same_currency(r.asset.view(), asset))
        return static_cast<std::uint16_t>(i);
    }
    return kNone;
  }
  std::uint16_t row_for(VenueId venue, std::string_view asset, bool account) {
    if (asset.empty()) return kNone;
    std::uint16_t r = find(venue, asset);
    if (r == kNone) r = add_row(venue, asset, account);
    rows_[r].users |= venue_mask(venue);
    return r;
  }
  std::uint16_t add_row(VenueId venue, std::string_view asset, bool account) {
    Row r;
    r.venue = collateral_.of(venue);
    r.asset = FixedString<8>(asset);
    r.account = account;
    rows_.push_back(r);
    return static_cast<std::uint16_t>(rows_.size() - 1);
  }
  // The derivatives of the domain's venues draw on its account row from now on.
  void use_account(VenueId domain, std::uint16_t r) noexcept {
    VenueState& vs = venues_[domain.value];
    vs.account_reported = true;
    for_each_on(domain, [&](Inst& in) {
      if (in.derivative) in.margin = r;
    });
  }
  // Rows of the venue the snapshot did not name hold nothing: those it reports, or never reported
  // by any venue, its instruments use. An account row that was never reported stays unknown: the
  // venue does not report one.
  void end_snapshot(VenueId venue, Timestamp ts) noexcept {
    VenueState& vs = venues_[venue.value];
    vs.in_snapshot = false;
    ++stats_.snapshots;
    const VenueId d = collateral_.of(venue);
    const VenueMask bit = venue_mask(venue);
    for (Row& r : rows_) {
      if (r.venue != d || (r.named & bit) != 0) continue;
      if (r.account && !r.reported) continue;
      if ((r.seen & bit) == 0 && (r.seen != 0 || (r.users & bit) == 0)) continue;
      r.free = r.locked = r.total = r.equity = r.maintenance = 0;
      if (r.withdrawable > 0) r.withdrawable = 0;
      r.as_of = ts;
      r.reported = true;
      r.named |= bit;
      rebase(static_cast<std::uint16_t>(&r - rows_.data()));
    }
  }

  std::vector<Row> rows_;
  FixedArray<Inst> inst_{max_instruments()};
  RingBuffer<Move, kMaxMoves> moves_;  // oldest first
  std::vector<Inst> members_;  // pool members' copies of the instrument state (Inst::first_member)
  std::array<VenueState, kMaxVenueSlots> venues_{};
  BalanceStats stats_{};
  bool live_ = false;
  bool check_ = true;
  CollateralPlan collateral_;
};

}  // namespace fastmm
