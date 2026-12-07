#pragma once
// [engine] base_flows as an engine service (core/service.hpp).
//
// A spot instrument's position and its accounts' balance of the base asset move together: a fill
// moves both, a transfer of the engine's between the pool's accounts moves neither's total. What
// moves the balance alone is a flow the engine did not make: a token dividend credited as tokens,
// an airdrop, a venue's adjustment, a deposit or a withdrawal. Once a second, for every base asset
// of a pool's spot instruments, the accounts' total less the position of its instruments (the
// offset) is measured; a change of it that holds base_flows_settle is a flow. "report" logs and
// journals it; "adjust" books it to the position as well (at the mid), so the position follows the
// venue. A missed fill looks the same until the venue's executions book it; the position then
// follows the balance back, a flow the other way.
//
// No look while the balances are not live or a venue reconciles, while a pool account's order link
// is down or one of its balances is unreported, or while a transfer of the asset is in flight. An
// asset that is also an instrument's quote or settlement currency on the venue moves with those
// trades: it is not watched.
#include "fastmm/core/balance_book.hpp"
#include "fastmm/core/engine_config.hpp"
#include "fastmm/core/enums.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/fixed_string.hpp"
#include "fastmm/core/fx.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/core/timer_wheel.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

namespace fastmm {

class BaseFlowService {
 public:
  static constexpr std::uint8_t kTimerCode = 8;  // TimerMsg::engine (Engine::kFlowTimer)
  static constexpr Duration kPeriod = seconds(1);

  BaseFlowService(BaseFlows mode, Duration settle, bool from_zero) noexcept
      : mode_(mode), settle_(settle), from_zero_(from_zero) {}

  // The groups, and their repeating look.
  template <class K>
  void after_start(K& k) {
    if (mode_ == BaseFlows::Off) return;
    build(k);
    if (!groups_.empty()) timer_ = k.add_timer(kPeriod, /*repeat=*/true);
  }
  [[nodiscard]] bool owns(TimerId id) const noexcept { return timer_.valid() && id == timer_; }
  template <class K>
  FASTMM_NOINLINE void on_timer(K& k, TimerId) noexcept {
    const bool measurable = k.balances_live() && !k.reconciling();
    for (Group& g : groups_) {
      const std::int64_t off = measurable ? offset(k, g) : kNoOffset;
      if (off == kNoOffset || off != g.last) {
        g.last = off;
        g.since = k.now();
        continue;
      }
      if (k.now() - g.since < settle_) continue;
      if (!g.based) {
        g.baseline = off;
        g.based = true;
        continue;
      }
      const std::int64_t flow = off - g.baseline;
      if (flow == 0) {
        g.reported = 0;
        continue;
      }
      if (mode_ == BaseFlows::Report && flow == g.reported) continue;  // said once
      g.reported = flow;
      on_flow(k, g, flow);
    }
  }

 private:
  static constexpr std::int64_t kNoOffset = std::numeric_limits<std::int64_t>::min();
  // One base asset of a pool's spot instruments: its offset, and since when that has held.
  struct Group {
    VenueId primary{};
    FixedString<8> asset{};
    InstrumentId first{};             // the instrument a flow is booked to
    std::vector<InstrumentId> insts;  // every spot instrument of the pool with this base
    std::int64_t baseline = 0;        // the offset that is no flow
    bool based = false;               // baseline is set
    std::int64_t last = kNoOffset;    // the offset at the last look
    Timestamp since{};                // ... unchanged since
    std::int64_t reported = 0;        // the flow last reported (base_flows = "report")
    std::int64_t balance = 0;         // the accounts' total and the position at the last look
    std::int64_t position = 0;
  };

  template <class K>
  void build(K& k) {
    for (const Instrument& inst : k.instruments()) {
      if (inst.is_derivative() || inst.base.empty()) continue;
      Group* g = nullptr;
      for (Group& x : groups_) {
        if (x.primary == inst.venue && same_currency(x.asset.view(), inst.base.view())) g = &x;
      }
      if (g == nullptr) {
        g = &groups_.emplace_back();
        g->primary = inst.venue;
        g->asset = inst.base;
        g->first = inst.id;
        g->based = from_zero_;
      }
      g->insts.push_back(inst.id);
    }
    std::erase_if(groups_, [&](const Group& g) {
      for (const Instrument& inst : k.instruments()) {
        if (inst.venue != g.primary) continue;
        const std::string_view other =
            inst.is_derivative() ? inst.settlement_ccy() : inst.quote.view();
        if (same_currency(other, g.asset.view())) return true;
      }
      return false;
    });
  }
  // The offset of `g` now (its balance and position kept for the record); kNoOffset when it cannot
  // be measured.
  template <class K>
  [[nodiscard]] std::int64_t offset(K& k, Group& g) noexcept {
    const std::string_view asset = g.asset.view();
    if (k.transfer_busy(g.primary, asset)) return kNoOffset;
    std::int64_t balance = 0;
    for (const VenueId v : k.accounts_of(g.primary)) {
      if (!k.order_link_up(v)) return kNoOffset;
      const std::int64_t total = k.base_total(g.first, v);
      if (total == BalanceBook::kUnreported) return kNoOffset;
      balance += total;
    }
    std::int64_t position = 0;
    for (const InstrumentId id : g.insts) position += k.position(id).raw;
    g.balance = balance;
    g.position = position;
    return balance - position;
  }
  template <class K>
  void on_flow(K& k, Group& g, std::int64_t flow) noexcept {
    const bool book = mode_ == BaseFlows::Adjust;
    ++k.stats().base_flows;
    FASTMM_LOG_WARN(
        "{}: {} {} {} that no fill or transfer explains: the accounts hold {}, the position is {}; "
        "{}",
        k.venue_name(g.primary),
        Qty::from_raw(flow < 0 ? -flow : flow),
        g.asset.view(),
        flow < 0 ? "left" : "came in",
        Qty::from_raw(g.balance),
        Qty::from_raw(g.position),
        book ? "booked to the position" : "reported only ([engine] base_flows = \"report\")");
    ControlBaseFlowMsg m{};
    m.command = ControlCommand::BaseFlow;
    m.flags = book ? ControlBaseFlowMsg::kBooked : 0;
    m.arg = static_cast<std::uint64_t>(flow);
    m.balance = g.balance;
    m.position = g.position;
    m.asset = g.asset;
    k.journal_record(m, EventType::Control, g.first, g.primary);
    if (!book) return;
    ++k.stats().base_flows_booked;
    k.book_to_position(g.first, Qty::from_raw(flow));
    g.last = kNoOffset;
  }

  BaseFlows mode_;
  Duration settle_;
  bool from_zero_;
  std::vector<Group> groups_;
  TimerId timer_{};
};

}  // namespace fastmm
