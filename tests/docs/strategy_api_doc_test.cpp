// The strategy API as docs/reference/strategy-api.md documents it. The page's signature blocks are
// snippets of this file (tools/doc_snippets.py), so a change to a documented signature fails here
// first and then shows up in the page:
//   * AllHooks implements every hook with exactly the documented signature and runs in the
//     StrategyHarness; the test asserts that each hook fired (a wrong signature is a build error,
//     a hook the engine never calls would fail the count);
//   * the static_asserts pin the type of every documented context method, message field, Fill
//     field, parameter kind and helper.
#include "test_support.hpp"

#include "fastmm/strategies/factories.hpp"
#include "fastmm/strategies/module.hpp"
#include "fastmm/strategies/registry.hpp"
#include "fastmm/strategy.hpp"
#include "fastmm/testing/strategy_harness.hpp"

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

using namespace fastmm;

namespace docs {

// [start:params]
struct AllHooksParams {
  FASTMM_PARAMS(AllHooksParams)
  FASTMM_PARAM(int, levels, 1, 1, 8, "quote levels per side")
  FASTMM_PARAM(double, gamma, 0.1, 0.0, 10.0, "risk aversion")
  FASTMM_PARAM(bool, hedge, false, false, true, "hedge fills")
  FASTMM_PARAM(Qty, quote_qty, 0.001_qty, 0_qty, 1000_qty, "quantity per side")
  FASTMM_PARAM_BPS(half_spread_bps, 5_bps, 0_bps, 1000_bps, "half spread, bps")
  FASTMM_PARAM_MS(timer_ms, milliseconds(100), milliseconds(1), milliseconds(60000), "timer, ms")

  // Optional: runs after all keys of a configure() call are applied.
  [[nodiscard]] std::optional<std::string> validate() const {
    if (hedge && levels > 4) return "hedge supports at most 4 levels";
    return std::nullopt;
  }
};
// [end:params]

enum HookIndex : std::uint8_t {
  kStart,
  kStop,
  kBook,
  kBookTicker,
  kTrade,
  kOptionTicker,
  kFill,
  kOrderUpdate,
  kTimer,
  kConnection,
  kQuoting,
  kParams,
  kBalance,
  kPerpState,
  kRiskReject,
  kHookCount
};

class AllHooks : public StrategyBase<AllHooksParams> {
 public:
  static constexpr std::string_view name() noexcept { return "doc_all_hooks"; }

  // [start:hooks]
  void on_start(auto& ctx) noexcept {
    hit(kStart);
    static_cast<void>(ctx.every(params().timer_ms, /*tag=*/7));
  }
  void on_stop(auto& /*ctx*/) noexcept { hit(kStop); }
  void on_book(auto& ctx, InstrumentId id, const auto& book) noexcept {
    hit(kBook);
    if (!book.is_valid()) return ctx.pull_quotes(id);
    DesiredQuotes q;
    q.bid(book.best_bid().price, params().quote_qty);
    q.ask(book.best_ask().price, params().quote_qty);
    static_cast<void>(ctx.set_quotes(id, q));
  }
  void on_book_ticker(auto& /*ctx*/, InstrumentId /*id*/, const BookTickerMsg& /*m*/) noexcept {
    hit(kBookTicker);
  }
  void on_trade(auto& /*ctx*/, InstrumentId /*id*/, const TradeMsg& /*m*/) noexcept { hit(kTrade); }
  void on_option_ticker(auto& /*ctx*/, InstrumentId /*id*/, const OptionTickerMsg& /*m*/) noexcept {
    hit(kOptionTicker);
  }
  void on_fill(auto& /*ctx*/, const Fill& /*fill*/) noexcept { hit(kFill); }
  void on_order_update(auto& /*ctx*/, const OmsUpdate& /*u*/) noexcept { hit(kOrderUpdate); }
  void on_timer(auto& ctx, TimerId /*id*/, std::uint64_t tag) noexcept {
    if (tag != 7) return;
    hit(kTimer);
    // Once: a price off the tick is refused by the engine's own check (on_risk_reject).
    if (count(kTimer) == 1)
      static_cast<void>(ctx.send(NewOrderRequest::limit(
          InstrumentId{0}, Side::Buy, Price::from_decimal("99.995").value(), params().quote_qty)));
  }
  void on_connection(auto& /*ctx*/, const ConnectionStateMsg& /*m*/) noexcept { hit(kConnection); }
  void on_quoting(auto& /*ctx*/, bool /*enabled*/) noexcept { hit(kQuoting); }
  void on_params(auto& /*ctx*/) noexcept { hit(kParams); }
  void on_balance(auto& /*ctx*/, const BalanceMsg& /*m*/) noexcept { hit(kBalance); }
  void on_perp_state(auto& /*ctx*/, InstrumentId /*id*/, const PerpStateMsg& /*m*/) noexcept {
    hit(kPerpState);
  }
  void on_risk_reject(auto& /*ctx*/, const RiskReject& r) noexcept {
    if (r.reason == RejectReason::InvalidTick && !r.replace) hit(kRiskReject);
  }
  // [end:hooks]

  [[nodiscard]] int count(HookIndex h) const noexcept { return counts_[h]; }

 private:
  void hit(HookIndex h) noexcept { ++counts_[h]; }
  int counts_[kHookCount] = {};
};

// [start:verify]
static_assert(StrategyLike<AllHooks>);
static_assert(verify_strategy<AllHooks>());
// [end:verify]

using Harness = sim::StrategyHarness<AllHooks>;
using Ctx = StrategyContext<Harness::EngineType>;
using Book = Harness::EngineType::Book;

template <class T>
T& lvalue();

// ---- context: one static_assert per documented method -----------------------------------------

// [start:context]
// time and reference data
static_assert(std::same_as<decltype(lvalue<Ctx>().now()), Timestamp>);
static_assert(std::same_as<decltype(lvalue<Ctx>().instrument(InstrumentId{})), const Instrument&>);
static_assert(std::same_as<decltype(lvalue<Ctx>().instruments()), const InstrumentTable&>);
static_assert(std::same_as<decltype(lvalue<Ctx>().venue_name(VenueId{})), std::string_view>);
static_assert(std::same_as<decltype(lvalue<Ctx>().contains(InstrumentId{})), bool>);
// market data
static_assert(std::same_as<decltype(lvalue<Ctx>().book(InstrumentId{})), const Book&>);
static_assert(
    std::same_as<decltype(lvalue<Ctx>().own_qty(InstrumentId{}, Side::Buy, Price{})), Qty>);
static_assert(
    std::same_as<decltype(lvalue<Ctx>().own_qty(InstrumentId{}, Side::Buy, Price{}, Timestamp{})),
                 Qty>);
static_assert(std::same_as<decltype(lvalue<Ctx>().best_ex_self(InstrumentId{}, Side::Buy)), Level>);
// portfolio
static_assert(std::same_as<decltype(lvalue<Ctx>().position(InstrumentId{})), const Position&>);
static_assert(std::same_as<decltype(lvalue<Ctx>().portfolio()), Portfolio>);
// quoting
static_assert(
    std::same_as<decltype(lvalue<Ctx>().set_quotes(InstrumentId{}, DesiredQuotes{})), bool>);
static_assert(std::same_as<decltype(lvalue<Ctx>().pull_quotes(InstrumentId{})), void>);
static_assert(std::same_as<decltype(lvalue<Ctx>().pull_all_quotes()), void>);
static_assert(std::same_as<decltype(lvalue<Ctx>().working_quote(InstrumentId{}, Side::Buy, 0)),
                           const Order*>);
// quote context: kept with each order sent on the side and with its fills
static_assert(
    std::same_as<decltype(lvalue<Ctx>().quote_context(InstrumentId{}, Side::Buy, {1.0, 2.0})),
                 void>);
static_assert(std::same_as<decltype(lvalue<Ctx>().quote_context(InstrumentId{}, Side::Buy)),
                           const QuoteContext&>);
static_assert(std::same_as<decltype(lvalue<Ctx>().quote_context_names({"fair"})), void>);
// direct orders
static_assert(std::same_as<decltype(lvalue<Ctx>().send(NewOrderRequest{})),
                           Result<ClientOrderId, RejectReason>>);
static_assert(
    std::same_as<decltype(lvalue<Ctx>().cancel(ClientOrderId{})), Result<void, RejectReason>>);
static_assert(std::same_as<decltype(lvalue<Ctx>().replace(ClientOrderId{}, Price{}, Qty{})),
                           Result<void, RejectReason>>);
static_assert(std::same_as<decltype(lvalue<Ctx>().order(ClientOrderId{})), const Order*>);
static_assert(std::same_as<decltype(lvalue<Ctx>().open_qty(InstrumentId{}, Side::Buy)), Qty>);
static_assert(std::same_as<decltype(lvalue<Ctx>().oms()), const Oms&>);
static_assert(
    std::same_as<decltype(lvalue<Ctx>().queue_ahead(ClientOrderId{})), std::optional<Qty>>);
static_assert(
    std::same_as<decltype(lvalue<Ctx>().order_times(ClientOrderId{})), const OrderTimes*>);
// timers
static_assert(std::same_as<decltype(lvalue<Ctx>().every(Duration{}, std::uint64_t{})), TimerId>);
static_assert(std::same_as<decltype(lvalue<Ctx>().once(Duration{}, std::uint64_t{})), TimerId>);
static_assert(std::same_as<decltype(lvalue<Ctx>().cancel_timer(TimerId{})), bool>);
// control
static_assert(std::same_as<decltype(lvalue<Ctx>().quoting_enabled()), bool>);
static_assert(std::same_as<decltype(lvalue<Ctx>().killed()), bool>);
static_assert(std::same_as<decltype(lvalue<Ctx>().venue_killed(VenueId{})), bool>);
static_assert(std::same_as<decltype(lvalue<Ctx>().reduce_only(InstrumentId{})), bool>);
static_assert(std::same_as<decltype(lvalue<Ctx>().set_permit(InstrumentId{}, Permit::Pull)), bool>);
static_assert(std::same_as<decltype(lvalue<Ctx>().request_stop()), void>);
static_assert(std::same_as<decltype(lvalue<Ctx>().request_checkpoint()), void>);
static_assert(std::same_as<decltype(lvalue<Ctx>().trip_kill(KillReason::StrategyError)), void>);
// randomness (seeded from the configuration)
static_assert(std::same_as<decltype(lvalue<Ctx>().rng()), Xoshiro256ss&>);
// [end:context]

// ---- venue state: fees, risk headroom, venue health ---------------------------------------------

// [start:venue_state]
static_assert(std::same_as<decltype(lvalue<Ctx>().fees(InstrumentId{})), const FeeRates&>);
static_assert(std::same_as<decltype(lvalue<Ctx>().risk_headroom(InstrumentId{})), RiskHeadroom>);
static_assert(std::same_as<decltype(lvalue<Ctx>().venue_health(VenueId{})), VenueHealthView>);
static_assert(std::same_as<decltype(lvalue<Ctx>().order_budget(VenueId{})), OrderBudget>);
static_assert(std::same_as<decltype(lvalue<Ctx>().fill_cluster()), FillClusterView>);
static_assert(std::same_as<decltype(lvalue<Ctx>().hazard_groups()), std::uint32_t>);
static_assert(std::same_as<decltype(lvalue<Ctx>().hazard_group(InstrumentId{})), std::uint32_t>);
static_assert(std::same_as<decltype(lvalue<Ctx>().hazard(0U)), HazardView>);
static_assert(std::same_as<decltype(lvalue<Ctx>().hazard_add(0U, Side::Buy, 1.0)), void>);
// [end:venue_state]

// [start:factors]
static_assert(std::same_as<decltype(lvalue<Ctx>().factor(std::string_view{})), FactorId>);
static_assert(std::same_as<decltype(lvalue<Ctx>().factor_count()), std::size_t>);
static_assert(std::same_as<decltype(lvalue<Ctx>().exposure(FactorId{})), ExposureView>);
static_assert(std::same_as<decltype(lvalue<Ctx>().loading(InstrumentId{}, FactorId{})), Ratio>);
static_assert(
    std::same_as<decltype(lvalue<Ctx>().set_loading(InstrumentId{}, FactorId{}, Ratio{})), bool>);
static_assert(std::same_as<decltype(lvalue<Ctx>().add_factor(std::string_view{})), FactorId>);
// [end:factors]

// ---- the capacity price ------------------------------------------------------------------------

// [start:capacity]
static_assert(std::same_as<decltype(lvalue<Ctx>().capacity(VenueId{})), CapacityQuote>);
static_assert(std::same_as<decltype(CapacityQuote::price), double>);
// A level worth `value` placed, and its resting order worth `keep` where it rests:
static_assert(
    std::same_as<decltype(lvalue<DesiredQuotes>().bid(Price{}, Qty{}, 0.0F, 0.0F)), bool>);
static_assert(
    std::same_as<decltype(lvalue<DesiredQuotes>().set_value(Side::Buy, 0, 0.0F, 0.0F)), void>);
// A direct order worth `value`:
static_assert(
    std::same_as<
        decltype(NewOrderRequest::limit(InstrumentId{}, Side::Buy, Price{}, Qty{}).value(0.0F)),
        LimitOrder>);
// [end:capacity]

// [start:capacity_quote]
// One bid worth `value` where it is asked for, its resting order worth `keep` where it rests (both
// in the quote currency, from the strategy's own model). Priced out, the level stays empty and the
// engine applies it again when the price falls.
[[maybe_unused]] void quote_with_values(
    Ctx& ctx, InstrumentId id, Price bid, Qty qty, float value, float keep) {
  DesiredQuotes q;
  q.bid(bid, qty, value, keep);
  ctx.set_quotes(id, q);
}
// A direct order worth `value`: refused with PricedOut below the price, which the strategy reads.
[[maybe_unused]] bool send_if_worth(Ctx& ctx, InstrumentId id, Price px, Qty qty, float value) {
  auto sent = ctx.send(NewOrderRequest::limit(id, Side::Sell, px, qty).value(value));
  if (!sent && sent.error() == RejectReason::PricedOut)
    return ctx.capacity(ctx.instrument(id).venue).price > static_cast<double>(value);
  return sent.has_value();
}
// [end:capacity_quote]

// ---- balances ----------------------------------------------------------------------------------

// [start:balances]
static_assert(std::same_as<decltype(lvalue<Ctx>().balance(VenueId{}, "USDT")), Balance>);
static_assert(std::same_as<decltype(lvalue<Ctx>().margin(VenueId{})), Margin>);
static_assert(
    std::same_as<decltype(lvalue<Ctx>().balance_room(InstrumentId{}, Side::Buy, Price{})), Qty>);
static_assert(std::same_as<decltype(Balance::free), Notional>);
static_assert(std::same_as<decltype(Balance::known), bool>);
static_assert(std::same_as<decltype(Margin::available), Notional>);
static_assert(std::same_as<decltype(lvalue<Ctx>().balances_live()), bool>);
// [end:balances]

// ---- account pools -----------------------------------------------------------------------------

// [start:pool]
static_assert(std::same_as<decltype(lvalue<Ctx>().pool(VenueId{})), PoolMembers>);
static_assert(std::same_as<decltype(lvalue<Ctx>().pool_primary(VenueId{})), VenueId>);
static_assert(std::same_as<decltype(lvalue<Ctx>().account_usable(VenueId{})), bool>);
static_assert(std::same_as<
              decltype(lvalue<Ctx>().balance_room(InstrumentId{}, Side::Buy, Price{}, VenueId{})),
              Qty>);
static_assert(std::same_as<decltype(lvalue<const PoolMembers>().size()), std::size_t>);
static_assert(std::same_as<decltype(lvalue<const PoolMembers>()[0]), VenueId>);
static_assert(std::same_as<decltype(NewOrderRequest::account), VenueId>);
// [end:pool]

// [start:homes]
static_assert(std::same_as<decltype(lvalue<Ctx>().home(InstrumentId{})), VenueId>);
static_assert(std::same_as<decltype(lvalue<Ctx>().placement(VenueId{})), Placement>);
static_assert(std::same_as<decltype(lvalue<Ctx>().holding(InstrumentId{}, VenueId{})), Qty>);
static_assert(std::same_as<decltype(lvalue<Ctx>().pieces(InstrumentId{})), std::uint32_t>);
static_assert(std::same_as<decltype(lvalue<Ctx>().set_home(InstrumentId{}, VenueId{})), bool>);
// [end:homes]

// [start:funding]
static_assert(
    std::same_as<decltype(lvalue<Ctx>().set_funding_need(InstrumentId{}, Notional{})), void>);
static_assert(std::same_as<decltype(lvalue<Ctx>().funding_need(InstrumentId{})), Notional>);
// [end:funding]

// ---- perpetuals: the venue's mark, index and funding
// ----------------------------------------------

// [start:perps]
static_assert(std::same_as<decltype(lvalue<Ctx>().mark(InstrumentId{})), RefPrice>);
static_assert(std::same_as<decltype(lvalue<Ctx>().index(InstrumentId{})), RefPrice>);
static_assert(std::same_as<decltype(lvalue<Ctx>().funding(InstrumentId{})), FundingView>);
static_assert(std::same_as<decltype(lvalue<Ctx>().perp_state(InstrumentId{})), const PerpRow&>);
static_assert(std::same_as<decltype(RefPrice::price), Price>);
static_assert(std::same_as<decltype(RefPrice::stale), bool>);
static_assert(std::same_as<decltype(FundingView::rate), double>);
static_assert(std::same_as<decltype(FundingView::interval), Duration>);
static_assert(std::same_as<decltype(lvalue<const FundingView>().over(Duration{})), double>);
// [end:perps]

// ---- the hedge executor a strategy owns ---------------------------------------------------------

// [start:hedge]
static_assert(std::same_as<decltype(lvalue<HedgeExecutor>().add_source(InstrumentId{})), bool>);
static_assert(
    std::same_as<decltype(lvalue<HedgeExecutor>().add_hedge(InstrumentId{}, Ratio{})), bool>);
static_assert(
    std::same_as<decltype(lvalue<HedgeExecutor>().start(lvalue<Ctx>(), HedgeExecutor::Config{})),
                 bool>);
static_assert(std::same_as<decltype(lvalue<HedgeExecutor>().on_fill(lvalue<Ctx>(), Fill{})), bool>);
static_assert(
    std::same_as<decltype(lvalue<HedgeExecutor>().on_order_update(lvalue<Ctx>(), OmsUpdate{})),
                 bool>);
static_assert(
    std::same_as<decltype(lvalue<const HedgeExecutor>().residual(lvalue<const Ctx>())), Qty>);
static_assert(
    std::same_as<decltype(lvalue<const HedgeExecutor>().can_hedge(lvalue<const Ctx>())), bool>);
static_assert(std::same_as<decltype(lvalue<const HedgeExecutor>().status(lvalue<const Ctx>())),
                           HedgeExecutor::Status>);
// [end:hedge]

// ---- the book a hook receives -------------------------------------------------------------------

// [start:book]
static_assert(BookView<Book>);  // best_bid(), best_ask(), mid(), spread(), level(side, i), ...
static_assert(std::same_as<decltype(lvalue<const Book>().best_bid()), Level>);
static_assert(std::same_as<decltype(lvalue<const Book>().mid()), Price>);
static_assert(std::same_as<decltype(lvalue<const Book>().is_valid()), bool>);
// [end:book]

// ---- Fill and the messages hooks receive --------------------------------------------------------

// [start:fill]
static_assert(std::same_as<decltype(Fill::instrument), InstrumentId>);
static_assert(std::same_as<decltype(Fill::side), Side>);
static_assert(std::same_as<decltype(Fill::price), Price>);
static_assert(std::same_as<decltype(Fill::qty), Qty>);
static_assert(std::same_as<decltype(Fill::position_delta), Qty>);
static_assert(std::same_as<decltype(Fill::fee), Notional>);
static_assert(std::same_as<decltype(Fill::fee_converted), bool>);
static_assert(std::same_as<decltype(Fill::liquidity), Liquidity>);
static_assert(std::same_as<decltype(Fill::known), bool>);
static_assert(std::same_as<decltype(Fill::late), bool>);
static_assert(std::same_as<decltype(Fill::order_done), bool>);
static_assert(std::same_as<decltype(Fill::update), const OmsUpdate*>);
static_assert(std::same_as<decltype(Fill::msg), const OrderFillMsg*>);
// [end:fill]

// [start:messages]
static_assert(std::same_as<decltype(TradeMsg::price), Price>);
static_assert(std::same_as<decltype(TradeMsg::qty), Qty>);
static_assert(std::same_as<decltype(TradeMsg::aggressor), Side>);
static_assert(std::same_as<decltype(TradeMsg::trade_id), std::uint64_t>);
static_assert(
    std::same_as<decltype(std::declval<const TradeMsg&>().parties()), const TradeParties*>);
static_assert(std::same_as<decltype(TradeParties::buyer), PartyId>);
static_assert(std::same_as<decltype(TradeParties::seller), PartyId>);
static_assert(std::same_as<decltype(PartyId::kind), PartyIdKind>);
static_assert(std::same_as<decltype(BookTickerMsg::bid_px), Price>);
static_assert(std::same_as<decltype(BookTickerMsg::bid_qty), Qty>);
static_assert(std::same_as<decltype(BookTickerMsg::ask_px), Price>);
static_assert(std::same_as<decltype(BookTickerMsg::ask_qty), Qty>);
static_assert(std::same_as<decltype(OptionTickerMsg::mark_price), Price>);
static_assert(std::same_as<decltype(OptionTickerMsg::underlying_price), Price>);
static_assert(std::same_as<decltype(OptionTickerMsg::mark_iv), double>);
static_assert(std::same_as<decltype(OptionTickerMsg::delta), double>);
static_assert(std::same_as<decltype(ConnectionStateMsg::state), ConnState>);
static_assert(std::same_as<decltype(ConnectionStateMsg::channel), std::uint8_t>);
static_assert(std::same_as<decltype(EventHeader::instrument), InstrumentId>);
static_assert(std::same_as<decltype(EventHeader::venue), VenueId>);
static_assert(std::same_as<decltype(EventHeader::recv_ts), Timestamp>);
static_assert(std::same_as<decltype(EventHeader::exch_ts), Timestamp>);
static_assert(std::same_as<decltype(OmsUpdate::order), Order>);
static_assert(std::same_as<decltype(OmsUpdate::prev), OrderState>);
static_assert(std::same_as<decltype(OmsUpdate::terminal), bool>);
static_assert(std::same_as<decltype(BalanceMsg::free), Notional>);
static_assert(std::same_as<decltype(BalanceMsg::asset), FixedString<8>>);
static_assert(std::same_as<decltype(PerpStateMsg::mark_price), Price>);
static_assert(std::same_as<decltype(PerpStateMsg::funding_rate), double>);
static_assert(std::same_as<decltype(PerpStateMsg::next_funding), Timestamp>);
static_assert(std::same_as<decltype(PerpStateMsg::fields), std::uint8_t>);
// [end:messages]

// ---- fixed-point helpers ------------------------------------------------------------------------

// [start:helpers]
static_assert(100.25_px == Price::from_raw(10'025'000'000));
static_assert(0.01_qty == Qty::from_raw(1'000'000));
static_assert(5_bps == Ratio::from_raw(50'000));  // 1 bp = 10'000 raw, 1.0 = 1e8 raw
static_assert(100_px * 5_bps == 0.05_px);         // Price * Ratio, one truncation toward zero
static_assert(ratio(1_px, 4_px) == Ratio::from_raw(25'000'000));
static_assert(mid(100.00_px, 100.02_px) == 100.01_px);
static_assert(microprice(Level{100.00_px, 3_qty}, Level{100.04_px, 1_qty}) == 100.03_px);
static_assert(spread_ratio(99_px, 101_px) == 200_bps);
static_assert(away_from(100_px, Side::Buy, 0.5_px) == 99.5_px);
static_assert(inventory_allows(Side::Buy, 0.003_qty, 0.001_qty, 0.004_qty));
static_assert(!inventory_allows(Side::Buy, 0.004_qty, 0.001_qty, 0.004_qty));
static_assert(inventory_allows(Side::Sell, 5_qty, 1_qty, Qty{}));  // a zero limit is no limit
static_assert(std::same_as<decltype(lvalue<const Instrument>().ticks(3)), Price>);
static_assert(std::same_as<decltype(lvalue<DesiredQuotes>().bid(Price{}, Qty{})), bool>);
static_assert(std::same_as<decltype(lvalue<DesiredQuotes>().uncross(Price{})), void>);
static_assert(
    std::same_as<decltype(keep_passive(lvalue<DesiredQuotes>(), Price{}, Price{}, Price{})), void>);
static_assert(
    std::same_as<decltype(NewOrderRequest::limit(InstrumentId{}, Side::Buy, Price{}, Qty{})
                              .post_only()
                              .reduce_only()
                              .ioc()
                              .tag(7)
                              .account(VenueId{})),
                 LimitOrder>);
static_assert(std::convertible_to<LimitOrder, NewOrderRequest>);
// [end:helpers]

// ---- registration -------------------------------------------------------------------------------

// [start:registration]
void register_strategies(StrategyRegistry& r) {
  register_strategy<AllHooks>(r);  // Sim + Replay + Live
}
static_assert(std::same_as<decltype(&register_strategies), StrategyModule>);
// [end:registration]

// ---- state --------------------------------------------------------------------------------------

// [start:state]
class LearntSpread : public StrategyBase<AllHooksParams> {
 public:
  static constexpr std::string_view name() noexcept { return "doc_learnt_spread"; }
  static constexpr std::uint32_t state_version = 2;  // bump when the layout below changes

  template <class Ctx>
  void on_start(Ctx& ctx) noexcept {
    static_cast<void>(ctx.every(seconds(3600), 0));
  }
  template <class Ctx>
  void on_fill(Ctx&, const Fill& f) noexcept {
    edge_[f.side == Side::Buy ? 0 : 1] += 1.0;
    ++fills_;
  }
  template <class Ctx>
  void on_timer(Ctx& ctx, TimerId, std::uint64_t) noexcept {
    ctx.request_checkpoint();  // once an hour, besides [engine] checkpoint_s
  }

  std::string_view state() noexcept {
    StateWriter w(buf_);
    w.put(edge_);
    w.put(fills_);
    return w.view();
  }
  bool restore(std::string_view bytes) noexcept {
    StateReader r(bytes);
    std::array<double, 2> edge{};
    std::uint64_t fills = 0;
    if (!r.get(edge) || !r.get(fills) || !r.done()) return false;  // keeps what it has
    edge_ = edge;
    fills_ = fills;
    return true;
  }

 private:
  std::array<double, 2> edge_{};
  std::uint64_t fills_ = 0;
  std::array<std::byte, 64> buf_{};  // sized once: state() never allocates
};
// [end:state]
static_assert(KeepsState<LearntSpread>);
static_assert(LearntSpread::state_version == 2);

}  // namespace docs

TEST_CASE("docs.strategy_api: a strategy's state round trips through state() and restore()") {
  docs::LearntSpread a;
  int ctx = 0;  // on_fill does not use its context
  Fill f{};
  f.side = Side::Sell;
  a.on_fill(ctx, f);
  const std::string saved(a.state());
  CHECK(saved.size() == 24);
  CHECK(state_version_of(a) == 2);
  docs::LearntSpread b;
  CHECK(b.restore(saved));
  CHECK(std::string(b.state()) == saved);
  CHECK_FALSE(b.restore(saved.substr(1)));
}

TEST_CASE("docs.strategy_api: every documented hook fires in the harness") {
  using docs::AllHooks;
  // [start:harness]
  sim::StrategyHarness<AllHooks> h({{"quote_qty", "0.001"}, {"timer_ms", "5"}});  // on_start
  h.book("100.00", "100.02");   // on_book; quotes go out
  h.advance(milliseconds(10));  // acks (on_order_update), the timer (on_timer)
  REQUIRE(h.working_orders().size() == 2);
  REQUIRE(h.fill(Side::Buy));              // on_fill, then on_order_update
  h.trade(100.02_px, 0.5_qty, Side::Buy);  // on_trade
  BookTickerMsg ticker{};
  init_header(ticker, EventType::BookTicker, h.instrument(), VenueId{0});
  ticker.bid_px = 100.00_px;
  ticker.ask_px = 100.02_px;
  h.push(ticker.hdr);  // on_book_ticker
  OptionTickerMsg option{};
  init_header(option, EventType::OptionTicker, h.instrument(), VenueId{0});
  h.push(option.hdr);                       // on_option_ticker
  h.disconnect();                           // on_connection (market data lost)
  h.reconnect();                            // on_connection (live again)
  h.pull_quotes();                          // on_quoting(false)
  h.resume_quotes();                        // on_quoting(true)
  h.publish({{"half_spread_bps", "7.5"}});  // on_params
  BalanceMsg usdt{};
  init_header(usdt, EventType::Balance, InstrumentId::invalid(), VenueId{0});
  usdt.asset.assign("USDT");
  usdt.free = Notional::from_int(1000);
  h.push(usdt.hdr);  // on_balance
  PerpStateMsg perp{};
  init_header(perp, EventType::PerpState, h.instrument(), VenueId{0});
  perp.mark_price = 100.01_px;
  perp.fields = PerpStateMsg::kMark;
  h.push(perp.hdr);     // on_perp_state
  h.engine().finish();  // on_stop
  // [end:harness]

  const AllHooks& s = h.strategy();
  CHECK(s.count(docs::kStart) == 1);
  CHECK(s.count(docs::kStop) == 1);
  CHECK(s.count(docs::kBook) >= 1);
  CHECK(s.count(docs::kBookTicker) == 1);
  CHECK(s.count(docs::kTrade) == 1);
  CHECK(s.count(docs::kOptionTicker) == 1);
  CHECK(s.count(docs::kFill) == 1);
  CHECK(s.count(docs::kOrderUpdate) >= 3);  // two acks and the fill
  CHECK(s.count(docs::kTimer) >= 1);
  CHECK(s.count(docs::kConnection) == 2);
  CHECK(s.count(docs::kQuoting) == 2);
  CHECK(s.count(docs::kParams) == 1);
  CHECK(s.count(docs::kBalance) == 1);
  CHECK(s.count(docs::kPerpState) == 1);
  CHECK(s.count(docs::kRiskReject) == 1);  // the timer's off-tick order
  CHECK(s.params().half_spread_bps == 7.5_bps);
  for (int i = 0; i < docs::kHookCount; ++i) {
    INFO("hook index " << i);
    CHECK(s.count(static_cast<docs::HookIndex>(i)) > 0);
  }
}

TEST_CASE("docs.strategy_api: parameters parse, validate and register") {
  docs::AllHooks s;
  CHECK_FALSE(s.configure({{"levels", "3"},
                           {"gamma", "0.5"},
                           {"hedge", "yes"},
                           {"quote_qty", "2e-05"},
                           {"half_spread_bps", "0.25"},
                           {"timer_ms", "250"}})
                  .has_value());
  CHECK(s.params().quote_qty == 0.00002_qty);
  CHECK(s.params().half_spread_bps == 0.25_bps);
  CHECK(s.params().timer_ms == milliseconds(250));
  CHECK(s.configure({{"levels", "8"}}).value_or("") == "hedge supports at most 4 levels");
  CHECK(s.params().levels == 3);  // an error leaves the previous values

  StrategyRegistry r;
  docs::register_strategies(r);
  const StrategyEntry* e = r.find("doc_all_hooks");
  REQUIRE(e != nullptr);
  CHECK(e->supports(TransportKind::Sim));
  CHECK(e->supports(TransportKind::Replay));
  CHECK(e->supports(TransportKind::Live));
}
