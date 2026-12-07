#pragma once
// EngineConfig: the per-session settings an Engine is constructed with. Separate from engine.hpp so
// the strategy registry and registration files do not parse the Engine template.
#include "fastmm/core/account_pool.hpp"
#include "fastmm/core/balance_book.hpp"
#include "fastmm/core/capacity_price.hpp"
#include "fastmm/core/exposure.hpp"
#include "fastmm/core/fees.hpp"
#include "fastmm/core/fill_cluster.hpp"
#include "fastmm/core/fx.hpp"
#include "fastmm/core/hazard.hpp"
#include "fastmm/core/input.hpp"
#include "fastmm/core/oms.hpp"
#include "fastmm/core/perp_book.hpp"
#include "fastmm/core/pool_homes.hpp"
#include "fastmm/core/quote_manager.hpp"
#include "fastmm/core/risk.hpp"
#include "fastmm/core/thread_utils.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/core/windows.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fastmm {

// [engine] base_flows: what the engine does with a change of a spot instrument's base asset that
// neither its fills nor its transfers made (Engine::flow_tick).
enum class BaseFlows : std::uint8_t {
  Off = 0,     // not looked for
  Report = 1,  // logged and journaled; the position stays
  Adjust = 2,  // ... and the position takes it, valued at the mid
};
// The value of [engine] base_flows ("off", "report", "adjust"; anything else is off).
[[nodiscard]] constexpr BaseFlows base_flows_of(std::string_view s) noexcept {
  return s == "adjust" ? BaseFlows::Adjust : s == "report" ? BaseFlows::Report : BaseFlows::Off;
}

struct EngineConfig {
  std::uint64_t session_id = 0;
  std::uint64_t rng_seed = 1;
  std::uint16_t session_epoch = 1;
  std::uint32_t max_events_per_step = 64;
  Duration crossed_grace = milliseconds(100);
  Duration latency_publish_interval = seconds(1);
  // The monitors' snapshots (live_stats(), the latency percentiles) are published every
  // latency_publish_interval and on every change an operator sees. A backtest, which nobody
  // watches, turns them off: what it records and computes is the same.
  bool publish_live = true;
  // Risk rejects are logged at WARN: the first of each reason, then at most one line per reason per
  // interval with the number suppressed in between (0 logs every reject).
  Duration reject_log_interval = seconds(10);
  // [strategy] max_param_age_ms: quoting is disabled before the first ParamUpdate and while none
  // was applied for this long (zero: off).
  Duration max_param_age{};
  // [strategy] state_file / state_interval_s (strategies/hooks.hpp KeepsState): the engine takes
  // the strategy's state() every state_interval and at the end for whoever runs it to write to
  // state_file (Engine::take_strategy_state; empty: never), and hands initial_state to restore()
  // once, after on_start (empty: nothing to restore). The loader reads the file, not the engine.
  std::string state_file;
  Duration state_interval = seconds(300);
  std::string initial_state;
  // The state_version initial_state was written with (the state file's head, a checkpoint's
  // record): a backtest and a live session refuse bytes of another version before they start.
  std::uint32_t initial_state_version = 0;
  // [engine] checkpoint_s: with a journal, a checkpoint is written to it this often
  // (StrategyStateMsg Kind::Snapshot: the strategy's state() when it keeps state, the positions and
  // the open orders; zero: never). The bytes handed to restore() are written once at the start
  // whenever there are some.
  Duration checkpoint_interval{};
  // [engine] markout_ms: after each fill the record stream gets the instrument's mid at the fill
  // and at each of these horizons (MarkoutRecord), at most kMaxMarkoutHorizons; empty: none.
  std::vector<std::int64_t> markout_ms;
  // [engine] ack_timeout_ms: an order still waiting for its ack this long is force-cancelled, so a
  // lost request cannot hold a pool slot, a max_open_orders slot and max_position exposure for
  // good (zero: off).
  Duration ack_timeout{};
  // Operator flatten (ControlCommand::Flatten, the control socket's `flatten`): how often the
  // engine looks at the remaining position and sends the next reduce-only slice, how long it
  // keeps trying (zero: until it is flat or the operator stops it) and the slippage allowance a
  // `flatten` without --max-slippage-bps uses.
  Duration flatten_interval = milliseconds(500);
  Duration flatten_timeout = seconds(60);
  std::int64_t flatten_slippage_bps = 25;
  // [engine] cancel_unknown = "own": an open order a reconciliation (or an ack) reports that the
  // OMS does not know is cancelled only when its client order id is FastMM's with an epoch from
  // 1 to session_epoch; any other is left alone. False ("all"): every one is cancelled.
  bool cancel_unknown_own = false;
  // [engine] base_flows, base_flows_settle_s, base_flows_from: for every base asset of the spot
  // instruments (one that is no instrument's quote), the accounts' total of it less the position
  // of its instruments is measured once a second; a change that holds for base_flows_settle is a
  // flow. Measured from the session's first settled value, or from zero (from_zero: the position
  // is to equal the accounts' balance, an offset at the start included).
  BaseFlows base_flows = BaseFlows::Off;
  Duration base_flows_settle = seconds(30);
  bool base_flows_from_zero = false;
  // [engine] md_on_demand, md_release_s: the engine tells each venue which instruments' market data
  // it needs (ControlCommand::MdDemand on the outbound ring). An instrument is needed while the
  // strategy wants it (StrategyContext::need_market_data, every one at the start), while it has a
  // position or working orders, and while the FX conversion prices with its book; one that has not
  // been needed for md_release is released. Off: every instrument's market data, all session.
  bool md_on_demand = false;
  // [engine] order_slots: the orders the OMS holds open at once (core/oms.hpp), and with them the
  // tables kept per open order.
  std::size_t order_slots = kDefaultOrderSlots;
  // [engine] max_instruments: how many instruments the table may hold, the configured ones and
  // those listed while the session runs (InstrumentListMsg). The engine keeps a book and the
  // per-instrument state for each from the start; 0, or no more than the configured ones, lists
  // none.
  std::size_t max_instruments = 0;
  // [engine] expiry_pull_s: how long before an instrument's expiry (Instrument::expiry_ns) the
  // engine retires it (InstrumentEvent::Expiring); once past its expiry and retired it is Gone.
  // 0: expiries are left to the strategy.
  Duration expiry_pull{};
  Duration md_release = seconds(60);
  // [engine] queue_conservatism (a backtest: [backtest] queue_conservatism), in bps of 1: how much
  // of a level's shrink ahead of our order the queue estimate (StrategyContext::queue_ahead)
  // credits to cancels ahead of it. 10000: none.
  std::int64_t queue_conservatism_bps = 10'000;
  // Net PnL carried over from earlier sessions ([risk] max_loss is a budget for the deployment,
  // not per process); fastmm-live reads it from the durable kill state (core/session_state.hpp).
  Notional pnl_carry{};
  bool quoting_enabled = true;
  // [risk] reduce_only: the session starts in reduce-only mode for every instrument
  // (ControlCommand::ReduceOnly turns it off).
  bool reduce_only = false;
  // [venues.<x>] reduce_only: ... for the instruments of these venues, bit per venue id.
  VenueMask reduce_only_venues = 0;
  // Bit v: venue v's positions are not current until its first reconciliation ends. A live
  // session sets it for the venues that replay executions at connect: until then the position is
  // the store's plus whatever the replay has booked so far, and an order sized, hedged or
  // risk-checked on it could double a hedge or pass a limit. No order is sent and quoting stays
  // off until every such venue has reconciled (journal header await_reconcile, so a replay does
  // the same).
  VenueMask await_reconcile = 0;
  // [engine] succession = "adopt", bit v: at venue v's first reconciliation (one of
  // await_reconcile) an open order with a client order id of an earlier epoch of this engine, one
  // a session before this one left resting, is adopted rather than cancelled: it joins the OMS and
  // its side's quote ladder (closest to the touch at level 0) and the strategy's next quotes keep,
  // move or cancel it like any other. Journal header adopt_venues, so a replay does the same.
  VenueMask adopt_venues = 0;
  // The venues' names ([venues.<name>]), indexed by venue id: log lines name an instrument
  // `venue:symbol` (Engine::venue_name; "venue <id>" for an id without one).
  std::vector<std::string> venue_names;
  int cpu = -1;
  SpinMode spin_mode = SpinMode::Busy;
  RiskLimits risk;
  // [risk] fill_cluster_names, fill_cluster_window_ms, fill_cluster_hold_ms: quote fills on one
  // side over that many instruments within the window hold the side everywhere for the hold
  // (core/fill_cluster.hpp; names 0: off).
  FillClusterConfig fill_cluster;
  // [[risk.hazard]]: groups of instruments with a hazard score per side; evidence that takes it to
  // the group's threshold pulls that side's quotes on the members for the hold (core/hazard.hpp;
  // none: off).
  HazardConfig hazard;
  // [[windows]]: recurring windows that pull a scope's quotes or hold it reduce-only while open,
  // on the engine's clock (core/windows.hpp; none: off).
  WindowsConfig windows;
  // [[inputs]] and [[outputs]]: records made outside the engine thread, and records the strategy
  // sends out (core/input.hpp; none: off). The live session fills in the outputs' sinks.
  InputsConfig inputs;
  QuoteParams quotes;
  // [accounting]: the settlement currencies and their FX sources (inactive: nothing converted).
  FxPlan fx;
  // Maker/taker rates per instrument (fee_table, config/config.hpp), what StrategyContext::fees
  // reports. The simulated venue charges fills with the same table; a live venue reports its own.
  FeeTable fees;
  // [factors] and [risk.underlying] (core/exposure.hpp): the risk factors, their limits and
  // windows, and the loadings the configuration gives (inactive: none).
  FactorPlan factors;
  // [risk] check_balance and the initial margin rates ([[instruments]] initial_margin) the balance
  // check and the estimate use (core/balance_book.hpp).
  BalanceConfig balance;
  // [accounting] mark, stale_mark_ms, stale_funding_ms: what a derivative's position is valued at
  // and when the venue's mark, index and funding are stale (core/perp_book.hpp).
  PerpConfig perp;
  // [venues.<x>] pool_of: the accounts behind each venue (core/account_pool.hpp). A new order on
  // an instrument whose venue has members goes to one of them (NewOrderRequest::account, else by
  // balance and remaining order window), and the order keeps it.
  PoolPlan pools;
  // [venues.<primary>.pool]: each pool's placement, its planner's settings and the pinned homes
  // (core/pool_homes.hpp). A pool without the table routes by balance and keeps no homes.
  PoolHomesPlan homes;
  // [capacity]: the price of an order slot (core/capacity_price.hpp); mode off: none.
  CapacityConfig capacity;
  // [accounts.<x>] collateral = "unified": the venues whose balances are one
  // (core/account_pool.hpp).
  CollateralPlan collateral;
};

}  // namespace fastmm
