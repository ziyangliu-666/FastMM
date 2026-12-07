#pragma once
// StrategyContext: the API a strategy sees (ADR-0012, section 2). A thin, non-owning facade over
// the Engine, so strategies never include engine.hpp and cannot reach into internals. Every
// order-API call marks the strategy's decision time for the serialize latency interval.
#include "fastmm/core/account_pool.hpp"
#include "fastmm/core/balance_book.hpp"
#include "fastmm/core/book/l2_book.hpp"
#include "fastmm/core/capacity_price.hpp"
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/enums.hpp"
#include "fastmm/core/exposure.hpp"
#include "fastmm/core/fees.hpp"
#include "fastmm/core/fill_cluster.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/hazard.hpp"
#include "fastmm/core/input.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/oms.hpp"
#include "fastmm/core/order.hpp"
#include "fastmm/core/order_budget.hpp"
#include "fastmm/core/permit.hpp"
#include "fastmm/core/perp_book.hpp"
#include "fastmm/core/pool_homes.hpp"
#include "fastmm/core/position.hpp"
#include "fastmm/core/quote_manager.hpp"
#include "fastmm/core/result.hpp"
#include "fastmm/core/risk_limits.hpp"
#include "fastmm/core/rng.hpp"
#include "fastmm/core/strong_id.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/core/venue_health.hpp"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

namespace fastmm {

template <class Engine>
class StrategyContext {
 public:
  using Book = typename Engine::Book;

  explicit StrategyContext(Engine* e) noexcept : e_(e) {}

  // ---- time and reference data --------------------------------------------------------------

  [[nodiscard]] Timestamp now() const noexcept { return e_->now(); }
  [[nodiscard]] const Instrument& instrument(InstrumentId id) const noexcept {
    return e_->instrument(id);
  }
  [[nodiscard]] const InstrumentTable& instruments() const noexcept { return e_->instruments(); }
  [[nodiscard]] bool contains(InstrumentId id) const noexcept {
    return e_->instruments().contains(id);
  }

  // ---- the instrument table while the session runs ([engine] max_instruments) ----------------
  // How many instruments the table may hold, those listed while the session runs included: size
  // per-instrument arrays for it in on_start.
  [[nodiscard]] std::size_t max_instruments() const noexcept { return e_->max_listed(); }
  // The instrument's tier (Tier): Quoted takes its whole book and orders, Watched its top of book
  // and trades, Known neither.
  [[nodiscard]] Tier tier(InstrumentId id) const noexcept { return e_->tier(id); }
  // Moves the instrument to `tier` (no on_instrument call: the strategy knows). Below Quoted its
  // quotes are pulled and new orders refused; its market data follows. A retire in progress ends.
  // False for an id not in the table, or one expiring or gone ([engine] expiry_pull_s).
  bool admit(InstrumentId id, Tier tier) noexcept { return e_->admit(id, tier); }
  // Retires the instrument: reduce-only holds it and its orders that add to the position are
  // cancelled; orders that reduce it still go, whatever the tier. Once nothing is left to trade and
  // no order is open, its tier is Known and on_instrument(Retired) runs (a hook of its own, after
  // the event that asked). False for an id not in the table, or gone.
  bool retire(InstrumentId id) noexcept { return e_->retire(id); }
  [[nodiscard]] bool retiring(InstrumentId id) const noexcept { return e_->retiring(id); }
  // Past its expiry and retired: the id stays, ctx.admit refuses it.
  [[nodiscard]] bool gone(InstrumentId id) const noexcept { return e_->gone(id); }
  // The factor of the instrument's base asset ([factors.<BASE>] or [risk.underlying.<BASE>]) when
  // it loads it, as a factor index; -1 for none.
  [[nodiscard]] int underlying(InstrumentId id) const noexcept { return e_->underlying_of(id); }

  // ---- market data --------------------------------------------------------------------------

  [[nodiscard]] const Book& book(InstrumentId id) const noexcept { return e_->book(id); }

  // Our resting quantity that the venue's feed shows at (id, side, px): the book and the tickers of
  // a live venue include our own orders. As of the book's last update, or of venue time `at` (a
  // BookTicker's exch_ts). An order counts from its ack's venue time to its end's, less its fills,
  // so a depth update stamped before our cancel still includes it. Zero in the simulator, whose
  // feed does not contain our orders.
  [[nodiscard]] Qty own_qty(InstrumentId id, Side side, Price px) const noexcept {
    return e_->own_qty(id, side, px);
  }
  [[nodiscard]] Qty own_qty(InstrumentId id, Side side, Price px, Timestamp at) const noexcept {
    return e_->own_qty(id, side, px, at);
  }
  // The book's best level on one side with own_qty taken out; a level that was only ours is
  // skipped. Level{} when none is left.
  [[nodiscard]] Level best_ex_self(InstrumentId id, Side side) const noexcept {
    return e_->best_ex_self(id, side);
  }

  // ---- portfolio ----------------------------------------------------------------------------

  [[nodiscard]] const Position& position(InstrumentId id) const noexcept {
    return e_->position(id);
  }
  // PnL totals over every instrument (a loop over all positions; not for every event).
  [[nodiscard]] Portfolio portfolio() const noexcept { return e_->positions().portfolio(); }

  // ---- quoting: the QuoteManager diffs the desired ladder against working orders --------------

  // Returns false when the quotes were ignored: quoting is disabled (control pull, kill switch,
  // reconciliation; on_quoting reports the changes) or the instrument is not in the table.
  bool set_quotes(InstrumentId id, const DesiredQuotes& q) noexcept {
    e_->mark_decision();
    return e_->set_quotes(id, q);
  }
  void pull_quotes(InstrumentId id) noexcept {
    e_->mark_decision();
    e_->pull_quotes(id);
  }

  // ---- what the strategy watches
  // ----------------------------------------------------------------- The engine calls the
  // market-data hooks only for what the strategy watches, and needs no more: a multiverse hands an
  // engine only the messages it needs (backtest/multiverse.hpp). Alone or there, a backtest gives
  // the same result; declaring less only makes a sweep faster.
  //
  // watch(id, false): on_book, on_book_ticker, on_trade and on_option_ticker are not called for
  // `id` until watch(id, true); ctx.book(id) stays current. Every instrument is watched at start.
  void watch(InstrumentId id, bool on) noexcept { e_->watch(id, on); }
  // on_book of `id` is called only once its mid is at or beyond `lo` or `hi`, or the book is not
  // valid: a strategy that would return at once inside (lo, hi) says so. quiet_book(id): every
  // update again.
  void quiet_book(InstrumentId id, Price lo, Price hi) noexcept { e_->quiet_book(id, lo, hi); }
  void quiet_book(InstrumentId id) noexcept { e_->quiet_book(id); }
  // Whether the strategy needs `id`'s market data at all ([engine] md_on_demand; every instrument
  // is needed at the start). need_market_data(id, false) on an instrument it neither quotes nor
  // prices anything from lets the engine release it once it has had no position and no working
  // order for [engine] md_release_s: the venue unsubscribes its streams and ctx.book(id) is empty
  // until need_market_data(id, true), which asks for it again at once (the book is back with the
  // venue's snapshot, a second or so later). Without md_on_demand it changes nothing.
  void need_market_data(InstrumentId id, bool on) noexcept { e_->need_market_data(id, on); }
  [[nodiscard]] bool market_data_held(InstrumentId id) const noexcept {
    return e_->market_data_held(id);
  }
  // Why the strategy asks what it asks on a side, for the operator: a short reason
  // ("inventory_cap", "model_off"; empty clears it, at most 23 bytes kept) and the budget it gave
  // the side in the settlement currency. The status file shows it next to what the engine finds
  // in the way (core/quote_diag.hpp); the store records each change. No allocation.
  void note_quote(InstrumentId id,
                  Side side,
                  std::string_view reason,
                  Notional budget = {}) noexcept {
    e_->note_quote(id, side, reason, budget);
  }
  // A number the strategy publishes by name, for the status file (a budget split, a model's
  // state): the first 32 names are kept, a name at most 23 bytes. No allocation.
  void metric(std::string_view name, double value) noexcept { e_->metric(name, value); }
  // What the strategy knows about its quotes on a side, for the record of their fills: up to
  // kQuoteContextSize numbers (its fair value, the quote's distance from it, a signal), NaN for a
  // slot not given. The side keeps them until the next call. Each order sent or moved on the side
  // takes a copy, and the store keeps, with every fill, the copy its order took when it last went
  // out and the side's values when the fill arrived (fastmm-pnl fill-context). Call it before
  // set_quotes or send for the orders it explains. No allocation.
  //
  //   ctx.quote_context(id, Side::Buy, {fair.to_double(), bid_distance_bps});
  void quote_context(InstrumentId id, Side side, std::initializer_list<double> values) noexcept {
    e_->quote_context(id, side, std::span<const double>(values.begin(), values.size()));
  }
  void quote_context(InstrumentId id, Side side, std::span<const double> values) noexcept {
    e_->quote_context(id, side, values);
  }
  // Both sides at once.
  void quote_context(InstrumentId id, std::initializer_list<double> values) noexcept {
    const std::span<const double> v(values.begin(), values.size());
    e_->quote_context(id, Side::Buy, v);
    e_->quote_context(id, Side::Sell, v);
  }
  // The side's values as they stand.
  [[nodiscard]] const QuoteContext& quote_context(InstrumentId id, Side side) const noexcept {
    return e_->quote_context(id, side);
  }
  // Names for the values, in slot order (at most 23 bytes each), for the store and the tools that
  // show them; call once, from on_start. No allocation.
  void quote_context_names(std::initializer_list<std::string_view> names) noexcept {
    e_->quote_context_names(std::span<const std::string_view>(names.begin(), names.size()));
  }
  void quote_context_names(std::span<const std::string_view> names) noexcept {
    e_->quote_context_names(names);
  }
  void pull_all_quotes() noexcept {
    e_->mark_decision();
    e_->pull_all_quotes();
  }
  // The open order in a quote slot (level 0 is closest to the mid), or nullptr.
  [[nodiscard]] const Order* working_quote(InstrumentId id,
                                           Side side,
                                           std::uint32_t level = 0) const noexcept {
    if (!contains(id) || level >= kMaxQuoteLevels) return nullptr;
    const Handle<Order> h = e_->quote_manager().slot_handle(id, side, level);
    const Oms& oms = e_->oms();
    return h.valid() && oms.is_live(h) ? &oms.get(h) : nullptr;
  }

  // ---- direct orders (risk-checked, journaled) ------------------------------------------------

  // RejectReason::InvalidTag: user_tag lies in the QuoteManager's tag range.
  [[nodiscard]] Result<ClientOrderId, RejectReason> send(const NewOrderRequest& req) noexcept {
    e_->mark_decision();
    if (FASTMM_UNLIKELY(QuoteManager::is_quote_tag(req.user_tag))) {
      return fail(RejectReason::InvalidTag);
    }
    return e_->send_order(req);
  }
  [[nodiscard]] Result<void, RejectReason> cancel(ClientOrderId id) noexcept {
    e_->mark_decision();
    return e_->cancel_order(id);
  }
  [[nodiscard]] Result<void, RejectReason> replace(ClientOrderId id, Price px, Qty qty) noexcept {
    e_->mark_decision();
    return e_->replace_order(id, px, qty);
  }
  // An open order by id, or nullptr once it is terminal. Valid until the next context call.
  [[nodiscard]] const Order* order(ClientOrderId id) const noexcept {
    const Oms& oms = e_->oms();
    const Handle<Order> h = oms.find(id);
    return h.valid() ? &oms.get(h) : nullptr;
  }
  // Estimated quantity resting ahead of an open order at its price: the l2_queue fill model's
  // queue model on the market data the strategy sees, with [engine] queue_conservatism, from the
  // order's ack. nullopt while it is not acknowledged or once it is terminal. The engine tracks
  // queues from the first call on (call it in on_start to cover every order from its ack); an
  // order already resting at the first call starts at the back of its level as the book shows it.
  [[nodiscard]] std::optional<Qty> queue_ahead(ClientOrderId id) const noexcept {
    return e_->queue_ahead(id);
  }
  // Send and ack times of an open order, or nullptr (OmsUpdate::times has them in on_order_update
  // and, through Fill::update, in on_fill).
  [[nodiscard]] const OrderTimes* order_times(ClientOrderId id) const noexcept {
    const Oms& oms = e_->oms();
    const Handle<Order> h = oms.find(id);
    return h.valid() ? &oms.times(h) : nullptr;
  }
  // Unfilled quantity of our open orders (quotes included) on one side.
  [[nodiscard]] Qty open_qty(InstrumentId id, Side side) const noexcept {
    return e_->oms().open_qty(id, side);
  }
  [[nodiscard]] const Oms& oms() const noexcept { return e_->oms(); }

  // ---- timers: journaled when they fire, so replay reproduces them ---------------------------

  [[nodiscard]] TimerId every(Duration period, std::uint64_t tag = 0) noexcept {
    return e_->add_timer(period, true, tag);
  }
  [[nodiscard]] TimerId once(Duration delay, std::uint64_t tag = 0) noexcept {
    return e_->add_timer(delay, false, tag);
  }
  bool cancel_timer(TimerId id) noexcept { return e_->cancel_timer(id); }

  // ---- control --------------------------------------------------------------------------------

  [[nodiscard]] bool quoting_enabled() const noexcept { return e_->quoting_enabled(); }
  // A venue's orders and position are being reconciled, or have not been yet since the session
  // started (a live session waits for every venue that replays executions; new orders are refused
  // with NotReconciled until then). Positions may be missing fills while this holds.
  [[nodiscard]] bool reconciling() const noexcept { return e_->reconciling(); }
  [[nodiscard]] bool killed() const noexcept { return e_->risk().killed(); }
  // A reduce-only permit holds the instrument (fastmm-ctl reduce-only, [risk] reduce_only, a
  // window, a retire, set_permit; core/permit.hpp): an order or replace that would leave its
  // position no nearer zero is refused with RejectReason::ReduceOnly. A strategy that reads it
  // quotes only the side that reduces.
  [[nodiscard]] bool reduce_only(InstrumentId id) const noexcept { return e_->reduce_only(id); }
  // The strategy's own permit over the instrument (core/permit.hpp): Hold stops its quotes moving,
  // ReduceOnly refuses its orders that add to the position (and cancels those working), Pull pulls
  // its quotes; Quote lifts it. Other holders' permits stay. False for an unknown instrument or no
  // change.
  bool set_permit(InstrumentId id, Permit level) noexcept {
    return e_->set_permit(PermitHolder::Strategy, level, id);
  }
  // One venue's kill switch: new orders to it are refused and set_quotes ignores its instruments.
  [[nodiscard]] bool venue_killed(VenueId v) const noexcept { return e_->risk().venue_killed(v); }
  // The venue's [venues.<name>], for log lines ("venue <id>" when the session names none).
  [[nodiscard]] std::string_view venue_name(VenueId v) const noexcept { return e_->venue_name(v); }
  void request_stop() noexcept { e_->stop(); }
  // Asks for one on_batch_end call once the engine has handled every event that is waiting now
  // (the feed is empty or the step's max_events_per_step is used up). Work a burst of events would
  // each trigger (a requote after every balance report) is done once, after the burst. Repeated
  // requests before the call make one call.
  void request_batch_end() noexcept { e_->request_batch_end(); }
  // Asks for a checkpoint in the journal once the events waiting now are handled: state(), the
  // positions and the open orders, as [engine] checkpoint_s writes. A backtest or a replay can
  // start from it. No allocation; nothing without a journal.
  void request_checkpoint() noexcept { e_->request_checkpoint(); }
  // Trips the global kill switch: quoting stops, quotes are pulled and every working order is
  // cancelled. The adapter for Python hot hooks uses KillReason::StrategyError.
  void trip_kill(KillReason reason) noexcept { e_->trip_kill(reason); }

  // ---- [[inputs]] and [[outputs]] (core/input.hpp) ----------------------------------------------
  // The stream named in [[inputs]] / [[outputs]]; invalid when the session has none of that name.
  // Look it up once (on_start), not per event.
  [[nodiscard]] InputId input_id(std::string_view name) const noexcept {
    return e_->input_id(name);
  }
  [[nodiscard]] OutputId output_id(std::string_view name) const noexcept {
    return e_->output_id(name);
  }
  // The latest record of the key (ignored for a stream without keys) as T, a struct of the
  // stream's schema; nullptr when the key has had none, or T is longer than a record. Valid until
  // the key's next record: copy what is kept past the hook.
  template <class T>
  [[nodiscard]] const T* input(InputId stream, InstrumentId key = {}) const noexcept {
    static_assert(std::is_trivially_copyable_v<T> && alignof(T) <= 8);
    const auto& in = e_->inputs();
    if (sizeof(T) > in.record_size(stream)) return nullptr;
    return reinterpret_cast<const T*>(in.data(stream, key));
  }
  // The key's latest record with its times and sequence number; invalid() when it has had none.
  [[nodiscard]] InputRecord input_record(InputId stream, InstrumentId key = {}) const noexcept {
    return e_->inputs().record(stream, key);
  }
  // The engine's clock when the key's latest record arrived; Timestamp{} when none has.
  [[nodiscard]] Timestamp input_time(InputId stream, InstrumentId key = {}) const noexcept {
    return e_->inputs().arrived(stream, key);
  }
  // The key had no record for the stream's max_age_ms (until its next record).
  [[nodiscard]] bool input_stale(InputId stream, InstrumentId key = {}) const noexcept {
    return e_->inputs().stale(stream, key);
  }
  // Sends a record on the output for `key` (ignored by an output without keys): the journal keeps
  // it, and the output's ring takes it live. False when the output or the key is unknown, the
  // record is longer than kMaxInputBytes, or the ring is full.
  bool emit(OutputId out, InstrumentId key, std::span<const std::byte> record) noexcept {
    return e_->emit(out, key, record);
  }
  template <class T>
  bool emit(OutputId out, InstrumentId key, const T& record) noexcept {
    static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= kMaxInputBytes);
    return e_->emit(out, key, std::as_bytes(std::span<const T, 1>(&record, 1)));
  }

  // ---- venue state: fees, risk headroom, venue health -------------------------------------------

  // Maker and taker rates of the instrument, in cbps of the notional (positive: a fee). The
  // configuration's ([[instruments]] maker_bps / taker_bps, else [venues.<x>.fees]), or the
  // account's own where the connector fetched them (fetch_fees). A backtest charges these.
  [[nodiscard]] const FeeRates& fees(InstrumentId id) const noexcept { return e_->fees(id); }
  // What each [risk] limit still admits on the instrument now: the next check uses the same
  // inputs, so an order of exactly a room passes that limit. RiskHeadroom::kUnlimited (or the
  // type's max()) where the limit is off.
  [[nodiscard]] RiskHeadroom risk_headroom(InstrumentId id) const noexcept {
    return e_->risk_headroom(id);
  }
  // The exposure ledger ([factors], core/exposure.hpp). factor: the factor of that name
  // (case-insensitive), invalid for none. exposure: its net, the open orders' worst case each way,
  // its limit and its window, in factor units. loading: what one contract of `id` carries there.
  // set_loading: `k` per contract of `id` from now on, 0 to remove it; false when the factor does
  // not exist or the instrument has ExposureLedger::kSlots loadings already. A loading set here
  // replaces one that followed the mark or the option ticker. add_factor: a factor with no limit
  // (the one of that name if it exists), for on_start.
  [[nodiscard]] FactorId factor(std::string_view name) const noexcept { return e_->factor(name); }
  [[nodiscard]] std::size_t factor_count() const noexcept { return e_->factor_count(); }
  [[nodiscard]] std::string_view factor_name(FactorId f) const noexcept {
    return e_->factor_name(f);
  }
  [[nodiscard]] ExposureView exposure(FactorId f) const noexcept { return e_->exposure(f); }
  [[nodiscard]] Ratio loading(InstrumentId id, FactorId f) const noexcept {
    return e_->loading(id, f);
  }
  bool set_loading(InstrumentId id, FactorId f, Ratio k) noexcept {
    return e_->set_loading(id, f, k);
  }
  FactorId add_factor(std::string_view name) noexcept { return e_->add_factor(name); }
  // Feed lag and order round trip of a venue (core/venue_health.hpp), and whether the feed-lag
  // gate ([risk] max_feed_lag_ms) holds it now.
  [[nodiscard]] VenueHealthView venue_health(VenueId v) const noexcept {
    return e_->venue_health(v);
  }
  // The fill-cluster guard ([risk] fill_cluster_names, core/fill_cluster.hpp): which sides it holds
  // now, until when, and how often it has engaged. While a side is held, set_quotes places nothing
  // on it; the engine puts the last quotes back when the hold ends.
  [[nodiscard]] FillClusterView fill_cluster() const noexcept { return e_->fill_cluster(); }
  // The hazard groups ([[risk.hazard]], core/hazard.hpp), numbered in the order of the
  // configuration. hazard_group: the group an instrument is a member of, Hazard::kNoGroup for
  // none. hazard: a group's score, held sides and counts. hazard_add: evidence for one side of a
  // group, in the units of its threshold; a negative amount takes evidence back. Evidence that
  // takes the score to the threshold pulls the side before the call returns, and set_quotes places
  // nothing on it until the hold ends.
  [[nodiscard]] std::uint32_t hazard_groups() const noexcept { return e_->hazard_groups(); }
  [[nodiscard]] std::uint32_t hazard_group(InstrumentId id) const noexcept {
    return e_->hazard_group(id);
  }
  [[nodiscard]] HazardView hazard(std::uint32_t group) const noexcept { return e_->hazard(group); }
  void hazard_add(std::uint32_t group, Side side, double amount) noexcept {
    e_->hazard_add(group, side, amount);
  }
  // What the [risk] rate limit and the venue's own limits still admit (core/order_budget.hpp):
  // the local token bucket, and the venue's order counts and request weight by window as its
  // connector last published them (live only; venue_known is false elsewhere).
  [[nodiscard]] OrderBudget order_budget(VenueId v) const noexcept { return e_->order_budget(v); }
  // What an order slot on account `v` costs now ([capacity], core/capacity_price.hpp): a new order
  // or a move is sent when its value covers `price`. `on` is false without [capacity].
  [[nodiscard]] CapacityQuote capacity(VenueId v) const noexcept { return e_->capacity(v); }

  // ---- balances (core/balance_book.hpp) ---------------------------------------------------------

  // One asset of a venue's account: the venue's last report (on_balance) less what this engine's
  // orders hold and its fills moved since. Balance::known is false until the venue reports it, and
  // for an asset no instrument of the venue names.
  [[nodiscard]] Balance balance(VenueId v, std::string_view asset) const noexcept {
    return e_->balance(v, asset);
  }
  // The venue's margin: its account-wide margin where it reports one, else the settlement asset of
  // its first derivative.
  [[nodiscard]] Margin margin(VenueId v) const noexcept { return e_->margin(v); }
  // A venue has reported balances (before that, balance() is unknown everywhere).
  [[nodiscard]] bool balances_live() const noexcept { return e_->balances_live(); }
  // Largest quantity of `id` on `side` at `px` the balance covers (a spot buy's quote with the
  // taker fee, a spot sell's base, a derivative's initial margin), rounded down to the lot.
  // Qty::max() while the venue has not reported the balance that side draws on.
  [[nodiscard]] Qty balance_room(InstrumentId id, Side side, Price px) const noexcept {
    return e_->balance_room(id, side, px);
  }
  // ... on one account of the instrument's pool (its own venue when `account` is not one).
  [[nodiscard]] Qty balance_room(InstrumentId id,
                                 Side side,
                                 Price px,
                                 VenueId account) const noexcept {
    return e_->balance_room(id, side, px, account);
  }

  // ---- account pools (core/account_pool.hpp) ---------------------------------------------------

  // The accounts that take orders for a venue's instruments ([venues.<x>] pool_of), the primary
  // first; just the venue itself without a pool. Each has its own balance(), margin() and
  // order_budget(); an order goes to the one NewOrderRequest::account names, else to the usable
  // member whose balance covers it with the most order window left, and Order::venue keeps it.
  [[nodiscard]] PoolMembers pool(VenueId primary) const noexcept { return e_->pool(primary); }
  // The venue whose instruments `v` takes orders for: its primary, or `v` itself.
  [[nodiscard]] VenueId pool_primary(VenueId v) const noexcept { return e_->pool_primary(v); }
  // The automatic routing would send to `v` now: its order link is live and its kill switch is
  // not engaged (its balance and window are the order's to decide).
  [[nodiscard]] bool account_usable(VenueId v) const noexcept { return e_->account_usable(v); }

  // ---- homes (core/pool_homes.hpp, [venues.<primary>.pool]) ----------------------------------

  // The account the instrument's position lives on; invalid when its pool has no
  // [venues.<primary>.pool] table, or before it has a home.
  [[nodiscard]] VenueId home(InstrumentId id) const noexcept { return e_->home(id); }
  // The pool's placement: Placement::Home sends adding orders to the home and reducing orders to
  // the accounts holding the instrument; Placement::Balance (the default) routes by balance and
  // window, and the homes are only kept.
  [[nodiscard]] Placement placement(VenueId primary) const noexcept {
    return e_->placement(primary);
  }
  // What one account of the pool holds of the instrument: a spot instrument's base balance there,
  // a derivative's position on that account. Without a pool, the position.
  [[nodiscard]] Qty holding(InstrumentId id, VenueId account) const noexcept {
    return e_->holding(id, account);
  }
  // Accounts other than the home that hold a tradable amount of the instrument.
  [[nodiscard]] std::uint32_t pieces(InstrumentId id) const noexcept { return e_->pieces(id); }
  // The pool sweeps now ([venues.<primary>.pool] sweep, core/transfer_lane.hpp): its pieces go
  // home by internal transfer and its spot sells go to the home, so selling each account's part
  // separately gains nothing. False in a dry run, while its breaker is open and once the day's
  // transfers are used.
  [[nodiscard]] bool sweeping(VenueId primary) const noexcept { return e_->sweeping(primary); }
  // Moves the instrument's home to `account` (journaled). With placement = "home" its adding
  // orders on other accounts are cancelled; the quotes go to the new home at the next requote.
  // False when its pool keeps no homes or `account` is not of the pool.
  bool set_home(InstrumentId id, VenueId account) noexcept {
    e_->mark_decision();
    return e_->set_home(id, account);
  }

  // The quote the instrument's bids want resting (a spot instrument's quote asset, a
  // derivative's settlement asset; 0: none). A pool treasury with targets = "demand" funds each
  // account for the needs of the instruments whose home it is. Declare it when the sizes change.
  void set_funding_need(InstrumentId id, Notional quote) noexcept {
    e_->set_funding_need(id, quote);
  }
  [[nodiscard]] Notional funding_need(InstrumentId id) const noexcept {
    return e_->funding_need(id);
  }

  // ---- perpetuals (core/perp_book.hpp)
  // -----------------------------------------------------------

  // The venue's mark and index price of a derivative (on_perp_state), with the time each arrived.
  // `stale`: older than [accounting] stale_mark_ms, or never reported; usable() is neither.
  [[nodiscard]] RefPrice mark(InstrumentId id) const noexcept { return e_->mark(id); }
  [[nodiscard]] RefPrice index(InstrumentId id) const noexcept { return e_->index(id); }
  // The venue's funding of a perpetual: the rate it will apply at `next`, per `interval`, and
  // over(d), the rate over a holding time d. `stale` against [accounting] stale_funding_ms.
  [[nodiscard]] FundingView funding(InstrumentId id) const noexcept { return e_->funding(id); }
  // Every field as last reported, open interest included, without the staleness applied.
  [[nodiscard]] const PerpRow& perp_state(InstrumentId id) const noexcept {
    return e_->perps().row(id);
  }

  // ---- randomness: seeded from EngineConfig::rng_seed, replay-deterministic --------------------

  [[nodiscard]] Xoshiro256ss& rng() noexcept { return e_->rng(); }

 private:
  Engine* e_;
};

}  // namespace fastmm
