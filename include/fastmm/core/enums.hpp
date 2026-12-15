#pragma once
// All engine enumerations. Every enum is `enum class` with a fixed underlying type so it
// can be embedded in trivially copyable messages; to_string() is for logs/diagnostics.
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace fastmm {

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };
[[nodiscard]] constexpr Side opposite(Side s) noexcept {
  return s == Side::Buy ? Side::Sell : Side::Buy;
}
[[nodiscard]] constexpr int sign(Side s) noexcept {
  return s == Side::Buy ? 1 : -1;
}
[[nodiscard]] constexpr std::string_view to_string(Side s) noexcept {
  return s == Side::Buy ? "Buy" : "Sell";
}

enum class OrderType : std::uint8_t { Limit = 0, Market = 1, PostOnly = 2 };
[[nodiscard]] constexpr std::string_view to_string(OrderType t) noexcept {
  switch (t) {
    case OrderType::Limit:
      return "Limit";
    case OrderType::Market:
      return "Market";
    case OrderType::PostOnly:
      return "PostOnly";
  }
  return "?";
}

enum class TimeInForce : std::uint8_t { Gtc = 0, Ioc = 1, Fok = 2, Day = 3 };
[[nodiscard]] constexpr std::string_view to_string(TimeInForce t) noexcept {
  switch (t) {
    case TimeInForce::Gtc:
      return "GTC";
    case TimeInForce::Ioc:
      return "IOC";
    case TimeInForce::Fok:
      return "FOK";
    case TimeInForce::Day:
      return "DAY";
  }
  return "?";
}

enum class AssetClass : std::uint8_t {
  Spot = 0,
  Perpetual = 1,
  Future = 2,
  Option = 3,
  Fx = 4,
  Equity = 5
};
[[nodiscard]] constexpr std::string_view to_string(AssetClass a) noexcept {
  switch (a) {
    case AssetClass::Spot:
      return "Spot";
    case AssetClass::Perpetual:
      return "Perpetual";
    case AssetClass::Future:
      return "Future";
    case AssetClass::Option:
      return "Option";
    case AssetClass::Fx:
      return "Fx";
    case AssetClass::Equity:
      return "Equity";
  }
  return "?";
}

enum class OptionType : std::uint8_t { None = 0, Call = 1, Put = 2 };

enum class OrderState : std::uint8_t {
  PendingNew = 0,
  Live = 1,
  PartiallyFilled = 2,
  PendingCancel = 3,
  PendingReplace = 4,
  Filled = 5,
  Canceled = 6,
  Rejected = 7,
  Expired = 8,
};
[[nodiscard]] constexpr bool is_terminal(OrderState s) noexcept {
  return s >= OrderState::Filled;
}
[[nodiscard]] constexpr bool is_pending(OrderState s) noexcept {
  return s == OrderState::PendingNew || s == OrderState::PendingCancel ||
         s == OrderState::PendingReplace;
}
[[nodiscard]] constexpr std::string_view to_string(OrderState s) noexcept {
  switch (s) {
    case OrderState::PendingNew:
      return "PendingNew";
    case OrderState::Live:
      return "Live";
    case OrderState::PartiallyFilled:
      return "PartiallyFilled";
    case OrderState::PendingCancel:
      return "PendingCancel";
    case OrderState::PendingReplace:
      return "PendingReplace";
    case OrderState::Filled:
      return "Filled";
    case OrderState::Canceled:
      return "Canceled";
    case OrderState::Rejected:
      return "Rejected";
    case OrderState::Expired:
      return "Expired";
  }
  return "?";
}

// Ordered exactly like RiskEngine::check_new evaluates them (5.7), followed by OMS /
// transport / venue reasons.
enum class RejectReason : std::uint8_t {
  None = 0,
  KillSwitch = 1,
  VenueKilled = 2,
  InstrumentDisabled = 3,
  InvalidTick = 4,
  InvalidLot = 5,
  BelowMinNotional = 6,
  StaleMarketData = 7,
  PriceCollar = 8,
  FatFinger = 9,
  MaxOrderQty = 10,
  MaxOrderNotional = 11,
  MaxPosition = 12,
  MaxOpenOrders = 13,
  SelfTradePrevention = 14,
  RateLimit = 15,
  MaxLoss = 16,
  MaxGrossNotional = 17,  // portfolio |position| at the last marks, over every instrument
  MaxNetNotional = 18,
  // [accounting]: the rate of the order's settlement currency is unknown or stale, and the order
  // would add to its exposure while max_loss or an exposure cap is set.
  FxRateUnknown = 19,
  // [risk] max_feed_lag_ms: the venue's market data is late (core/venue_health.hpp) and the order
  // could rest there without reducing the position.
  FeedLag = 20,
  // [risk.underlying.<BASE>] max_net: the net position in the order's underlying, in base units
  // over every instrument, with the open orders on the order's side and the order itself, would
  // move further past the limit.
  MaxUnderlyingNet = 21,
  // The underlying cannot be measured: an inverse contract in it has a position or open orders (or
  // is the order's instrument) and no current mark.
  UnderlyingMarkUnknown = 22,
  // The account's balance on the venue, as the venue last reported it less what the engine's own
  // orders and fills took since (core/balance_book.hpp), does not cover the order: a spot sell
  // above the free base asset, a spot buy whose notional plus taker fee is above the free quote
  // asset, a derivative whose initial margin is above the available margin ([risk] check_balance).
  BalanceShort = 23,
  // Reduce-only mode (fastmm-ctl reduce-only, [risk] reduce_only) holds the order's instrument, and
  // the order, with the open orders on its side, would leave the position no nearer zero.
  ReduceOnly = 24,
  // [capacity]: the order is worth less than the price of the order slot it takes now (its
  // account's window, the day's budget; core/capacity_price.hpp).
  PricedOut = 25,
  // OMS / transport
  PoolExhausted = 32,
  UnknownOrder = 33,
  InvalidState = 34,
  DuplicateId = 35,
  TransportFull = 36,
  NotReconciled = 37,
  InvalidTag = 38,  // a direct order used a user_tag in the QuoteManager's range
  // The connector's table of the orders it has sent is full: it could not record this one (whose
  // fills, amends and replies it would then not map back), so it did not send it.
  OrderTableFull = 39,
  // NewOrderRequest::account names a venue that is neither the instrument's nor a member of its
  // pool (core/account_pool.hpp); refused locally.
  InvalidAccount = 40,
  // [venues.<primary>.pool] placement = "home": the order goes to the instrument's home, whose
  // order link is down or whose kill switch is engaged (core/pool_homes.hpp; spill = "flat"
  // re-homes a flat instrument instead).
  HomeUnavailable = 41,
  // fastmm-gateway's account guards ([gateway]), refused before the order reached the connector
  GatewayRateLimit = 48,      // the venue's order rate, shared by every attached strategy
  GatewayOpenNotional = 49,   // the notional working at the venue, over every attached strategy
  GatewayNotOwner = 50,       // the instrument belongs to another attachment (or none)
  GatewayAccountKilled = 51,  // [gateway] max_loss tripped the account's kill switch
  GatewayGrossNotional = 52,  // the account's |position| at the marks, over every instrument
  GatewayNetNotional = 53,    // the account's signed position at the marks
  GatewayFxRateUnknown = 54,  // [accounting]: the order's currency has no current rate
  GatewayUnderlyingNet = 55,  // [gateway.underlying.<BASE>] max_net, over every strategy and venue
  GatewayUnderlyingMarkUnknown = 56,  // an inverse contract of the underlying has no current mark
  GatewaySelfTrade = 57,              // it would cross another attached strategy's resting order
  GatewayBalanceShort = 58,  // the account's balance, less every attached strategy's orders
  // Venue-originated
  VenueReject = 64,
  PostOnlyWouldCross = 65,
  InsufficientBalance = 66,
  VenueRateLimit = 67,
  VenueUnknownOrder = 68,
};
[[nodiscard]] constexpr std::string_view to_string(RejectReason r) noexcept {
  switch (r) {
    case RejectReason::None:
      return "None";
    case RejectReason::KillSwitch:
      return "KillSwitch";
    case RejectReason::VenueKilled:
      return "VenueKilled";
    case RejectReason::InstrumentDisabled:
      return "InstrumentDisabled";
    case RejectReason::InvalidTick:
      return "InvalidTick";
    case RejectReason::InvalidLot:
      return "InvalidLot";
    case RejectReason::BelowMinNotional:
      return "BelowMinNotional";
    case RejectReason::StaleMarketData:
      return "StaleMarketData";
    case RejectReason::PriceCollar:
      return "PriceCollar";
    case RejectReason::FatFinger:
      return "FatFinger";
    case RejectReason::MaxOrderQty:
      return "MaxOrderQty";
    case RejectReason::MaxOrderNotional:
      return "MaxOrderNotional";
    case RejectReason::MaxPosition:
      return "MaxPosition";
    case RejectReason::MaxOpenOrders:
      return "MaxOpenOrders";
    case RejectReason::SelfTradePrevention:
      return "SelfTradePrevention";
    case RejectReason::RateLimit:
      return "RateLimit";
    case RejectReason::MaxLoss:
      return "MaxLoss";
    case RejectReason::MaxGrossNotional:
      return "MaxGrossNotional";
    case RejectReason::MaxNetNotional:
      return "MaxNetNotional";
    case RejectReason::FxRateUnknown:
      return "FxRateUnknown";
    case RejectReason::FeedLag:
      return "FeedLag";
    case RejectReason::MaxUnderlyingNet:
      return "MaxUnderlyingNet";
    case RejectReason::UnderlyingMarkUnknown:
      return "UnderlyingMarkUnknown";
    case RejectReason::BalanceShort:
      return "BalanceShort";
    case RejectReason::ReduceOnly:
      return "ReduceOnly";
    case RejectReason::PricedOut:
      return "PricedOut";
    case RejectReason::PoolExhausted:
      return "PoolExhausted";
    case RejectReason::UnknownOrder:
      return "UnknownOrder";
    case RejectReason::InvalidState:
      return "InvalidState";
    case RejectReason::DuplicateId:
      return "DuplicateId";
    case RejectReason::TransportFull:
      return "TransportFull";
    case RejectReason::NotReconciled:
      return "NotReconciled";
    case RejectReason::InvalidTag:
      return "InvalidTag";
    case RejectReason::OrderTableFull:
      return "OrderTableFull";
    case RejectReason::InvalidAccount:
      return "InvalidAccount";
    case RejectReason::HomeUnavailable:
      return "HomeUnavailable";
    case RejectReason::GatewayRateLimit:
      return "GatewayRateLimit";
    case RejectReason::GatewayOpenNotional:
      return "GatewayOpenNotional";
    case RejectReason::GatewayNotOwner:
      return "GatewayNotOwner";
    case RejectReason::GatewayAccountKilled:
      return "GatewayAccountKilled";
    case RejectReason::GatewayGrossNotional:
      return "GatewayGrossNotional";
    case RejectReason::GatewayNetNotional:
      return "GatewayNetNotional";
    case RejectReason::GatewayFxRateUnknown:
      return "GatewayFxRateUnknown";
    case RejectReason::GatewayUnderlyingNet:
      return "GatewayUnderlyingNet";
    case RejectReason::GatewayUnderlyingMarkUnknown:
      return "GatewayUnderlyingMarkUnknown";
    case RejectReason::GatewaySelfTrade:
      return "GatewaySelfTrade";
    case RejectReason::GatewayBalanceShort:
      return "GatewayBalanceShort";
    case RejectReason::VenueReject:
      return "VenueReject";
    case RejectReason::PostOnlyWouldCross:
      return "PostOnlyWouldCross";
    case RejectReason::InsufficientBalance:
      return "InsufficientBalance";
    case RejectReason::VenueRateLimit:
      return "VenueRateLimit";
    case RejectReason::VenueUnknownOrder:
      return "VenueUnknownOrder";
  }
  return "?";
}

// Message discriminator carried in EventHeader::type. BookDelta is 1 so the dispatch
// switch's most likely case is the first compare.
enum class EventType : std::uint8_t {
  Padding = 0,  // ring wrap filler, never dispatched
  BookDelta = 1,
  BookSnapshot = 2,
  BookTicker = 3,
  Trade = 4,
  OrderAck = 5,
  OrderReject = 6,
  OrderCancelAck = 7,
  OrderCancelReject = 8,
  OrderFill = 9,
  OrderExpired = 10,
  PositionUpdate = 11,
  Timer = 12,
  Control = 13,
  ConnectionState = 14,
  Reconcile = 15,
  LatencySample = 16,
  OutNewOrder = 17,
  OutCancel = 18,
  OutReplace = 19,
  OrderAddL3 = 20,
  OrderExecL3 = 21,
  OrderCancelL3 = 22,
  OrderReplaceL3 = 23,
  OptionTicker = 24,   // mark / implied vols / greeks of one option (OptionTickerMsg)
  EngineTime = 25,     // journal only: the engine clock at start / finish / a delta overflow
  ParamUpdate = 26,    // new strategy parameter values (ParamUpdateMsg)
  Funding = 27,        // a perpetual funding payment booked by the venue (FundingMsg)
  Balance = 28,        // the account's holding of one asset on one venue (BalanceMsg)
  PerpState = 29,      // mark, index and funding of one derivative (PerpStateMsg)
  StrategyState = 30,  // journal only: a checkpoint or a restored state (StrategyStateMsg)
  AccountFlow = 31,    // money in or out of an account other than by trades (AccountFlowMsg)
  // Our resting quantity at the prices of one instrument's book as a simulated venue's feed shows
  // it ([backtest] own_orders_in_feed; OwnLevelsMsg): the engine's book is the recorded one with it
  // added.
  OwnLevels = 32,
  // A venue's trading rules or trading status of one instrument changed while the session ran
  // (InstrumentRulesMsg): tick, lot, the order limits, trading or not.
  InstrumentRules = 33,
  // An instrument joins the table while the session runs (InstrumentListMsg): the venue read its
  // rules after an operator asked for it (fastmm-ctl universe add), and the engine gives it the
  // next id. The engine journals its own copy with the id (kSynthetic).
  InstrumentList = 34,
  // A record of an [[inputs]] stream (InputMsg, core/input.hpp): a value made outside the engine
  // thread, keyed by instrument or not.
  Input = 35,
  // Journal only: a record the strategy sent out on an [[outputs]] stream (ctx.emit; InputMsg).
  Output = 36,
  Count = 37,
};
[[nodiscard]] constexpr std::string_view to_string(EventType t) noexcept {
  switch (t) {
    case EventType::Padding:
      return "Padding";
    case EventType::BookDelta:
      return "BookDelta";
    case EventType::BookSnapshot:
      return "BookSnapshot";
    case EventType::BookTicker:
      return "BookTicker";
    case EventType::Trade:
      return "Trade";
    case EventType::OrderAck:
      return "OrderAck";
    case EventType::OrderReject:
      return "OrderReject";
    case EventType::OrderCancelAck:
      return "OrderCancelAck";
    case EventType::OrderCancelReject:
      return "OrderCancelReject";
    case EventType::OrderFill:
      return "OrderFill";
    case EventType::OrderExpired:
      return "OrderExpired";
    case EventType::PositionUpdate:
      return "PositionUpdate";
    case EventType::Timer:
      return "Timer";
    case EventType::Control:
      return "Control";
    case EventType::ConnectionState:
      return "ConnectionState";
    case EventType::Reconcile:
      return "Reconcile";
    case EventType::LatencySample:
      return "LatencySample";
    case EventType::OutNewOrder:
      return "OutNewOrder";
    case EventType::OutCancel:
      return "OutCancel";
    case EventType::OutReplace:
      return "OutReplace";
    case EventType::OrderAddL3:
      return "OrderAddL3";
    case EventType::OrderExecL3:
      return "OrderExecL3";
    case EventType::OrderCancelL3:
      return "OrderCancelL3";
    case EventType::OrderReplaceL3:
      return "OrderReplaceL3";
    case EventType::OptionTicker:
      return "OptionTicker";
    case EventType::EngineTime:
      return "EngineTime";
    case EventType::ParamUpdate:
      return "ParamUpdate";
    case EventType::Funding:
      return "Funding";
    case EventType::Balance:
      return "Balance";
    case EventType::PerpState:
      return "PerpState";
    case EventType::StrategyState:
      return "StrategyState";
    case EventType::AccountFlow:
      return "AccountFlow";
    case EventType::OwnLevels:
      return "OwnLevels";
    case EventType::InstrumentRules:
      return "InstrumentRules";
    case EventType::InstrumentList:
      return "InstrumentList";
    case EventType::Input:
      return "Input";
    case EventType::Output:
      return "Output";
    case EventType::Count:
      return "Count";
  }
  return "?";
}

// Whether a venue takes orders on an instrument (Instrument::status, InstrumentRulesMsg). Halted
// and Closed: the engine sends the instrument nothing, not even a cancel, until it trades again.
enum class TradingStatus : std::uint8_t {
  Trading = 0,
  Halted = 1,      // a break, a halt, an auction, before or after the session
  Closed = 2,      // the venue lists it no longer, or has closed it for the day
  ReduceOnly = 3,  // it takes cancels and orders that reduce the position, no others
};
[[nodiscard]] constexpr std::string_view to_string(TradingStatus s) noexcept {
  switch (s) {
    case TradingStatus::Trading:
      return "trading";
    case TradingStatus::Halted:
      return "halted";
    case TradingStatus::Closed:
      return "closed";
    case TradingStatus::ReduceOnly:
      return "reduce_only";
  }
  return "?";
}

// What the engine does with an instrument of its table (InstrumentListMsg,
// ControlCommand::SetTier):
//   Known    in the table: its rules and status, no market data, no orders
//   Watched  its top of book and trades (BookTicker, Trade), no orders
//   Quoted   its whole book (BookDelta), orders
// An instrument of the configuration is Quoted. One with orders working or a position has its whole
// book whatever its tier, so its risk is measured; a tier below Quoted takes no new orders and
// pulls its quotes, while cancels and a flatten still go.
enum class Tier : std::uint8_t { Known = 0, Watched = 1, Quoted = 2 };
[[nodiscard]] constexpr std::string_view to_string(Tier t) noexcept {
  switch (t) {
    case Tier::Known:
      return "known";
    case Tier::Watched:
      return "watched";
    case Tier::Quoted:
      return "quoted";
  }
  return "?";
}
// "known", "watched" or "quoted"; false leaves `out` untouched.
[[nodiscard]] constexpr bool parse_tier(std::string_view text, Tier& out) noexcept {
  for (const Tier t : {Tier::Known, Tier::Watched, Tier::Quoted}) {
    if (text == to_string(t)) {
      out = t;
      return true;
    }
  }
  return false;
}

// Which of an instrument's market data a venue carries (ControlCommand::MdDemand): none, its top of
// book and trades, or its whole book as well.
enum class MdLevel : std::uint8_t { None = 0, Top = 1, Full = 2 };
[[nodiscard]] constexpr std::string_view to_string(MdLevel l) noexcept {
  switch (l) {
    case MdLevel::None:
      return "none";
    case MdLevel::Top:
      return "top";
    case MdLevel::Full:
      return "full";
  }
  return "?";
}

enum class ConnState : std::uint8_t {
  Disconnected = 0,
  Connecting = 1,
  Live = 2,
  Stale = 3,
  Resyncing = 4,
  Dead = 5,
};
[[nodiscard]] constexpr std::string_view to_string(ConnState s) noexcept {
  switch (s) {
    case ConnState::Disconnected:
      return "Disconnected";
    case ConnState::Connecting:
      return "Connecting";
    case ConnState::Live:
      return "Live";
    case ConnState::Stale:
      return "Stale";
    case ConnState::Resyncing:
      return "Resyncing";
    case ConnState::Dead:
      return "Dead";
  }
  return "?";
}

// The asset a fill's commission is charged in. Binance spot charges a buy in the base asset
// (you receive less), a sell in the quote asset, and either in BNB when the discount is enabled.
enum class FeeAsset : std::uint8_t { Quote = 0, Base = 1, Other = 2 };

enum class Liquidity : std::uint8_t { Unknown = 0, Maker = 1, Taker = 2 };
[[nodiscard]] constexpr std::string_view to_string(Liquidity l) noexcept {
  switch (l) {
    case Liquidity::Unknown:
      return "Unknown";
    case Liquidity::Maker:
      return "Maker";
    case Liquidity::Taker:
      return "Taker";
  }
  return "?";
}

enum class ControlCommand : std::uint8_t {
  Stop = 0,
  PullQuotes = 1,
  ResumeQuotes = 2,
  TripKill = 3,
  ResetKill = 4,
  Reload = 5,
  FlushStats = 6,
  RecalibrateTsc = 7,
  // A venue connector gave up on one venue (arg: KillReason, hdr.venue: the venue): the engine
  // trips that venue's kill bit only. Sent through the venue's order ring, so it is journaled and
  // replays like any other engine input.
  TripVenueKill = 8,
  // Operator flatten (arg: the slippage allowance in basis points, 0 takes [engine]
  // flatten_slippage_bps; hdr.instrument: one instrument, invalid for every one): the engine
  // stops quoting in that scope, cancels its orders and sends reduce-only IOC slices through the
  // touch until the position is flat (core/engine.hpp).
  Flatten = 9,
  // New risk limits for RiskEngine::set_limits. The message is a ControlLimitsMsg: a ControlMsg
  // with a RiskLimits payload (core/messages.hpp).
  SetLimits = 10,
  // Engine -> venue, on the outbound ring (hdr.venue: the venue): the engine and the venue
  // disagree about an order (a cancel rejected more than three times), so the connector runs the
  // reconciliation it runs after a reconnect. The engine ignores it as an input.
  Reconcile = 11,
  // A new [risk.underlying.<BASE>] max_net for RiskEngine::set_underlying_limit. The message is a
  // ControlUnderlyingMsg: the underlying's index in the session's plan, and the limit in `arg`.
  SetUnderlyingLimit = 12,
  // A warm standby took the instance lock (fastmm-live --standby): arg is the PnL carried from
  // earlier sessions (Notional raw, two's complement), read from the kill file once the session
  // before it had written it last, and the strategy restores the state staged with
  // Engine::stage_strategy_state (none in a replay).
  TakeOver = 13,
  // A pool treasury's transfer (core/treasury.hpp): planned, sent, done, failed or timed out. The
  // message is a ControlTransferMsg; the engine counts it and changes nothing, so the journal holds
  // every transfer next to the balances it moved.
  Transfer = 14,
  // A new [risk] max_loss period began (max_loss_period = "utc_day"): the engine measures net PnL
  // from zero again, unrealized PnL included; a tripped kill switch stays tripped.
  ResetLossBudget = 15,
  // Reduce-only mode (arg: 1 on, 0 off; hdr.instrument: one instrument, else hdr.venue: one
  // venue's instruments, else the whole session): new orders and replaces that would take a
  // position further from zero are refused (RejectReason::ReduceOnly), and turning it on cancels
  // the working orders on each instrument's adding side. An off without a scope clears every scope.
  ReduceOnly = 16,
  // An instrument's home in its account pool (core/pool_homes.hpp): hdr.instrument, arg
  // pool_home_arg(to, source, from). From the planner and the operator; the engine journals its
  // own (kSynthetic), which a replay does not take as input.
  PoolHome = 17,
  // A pool's sweep (core/transfer_lane.hpp): hdr.venue the pool's primary, arg kSweepOff, kSweepOn,
  // kSweepPause or kSweepNow (hdr.instrument: the instrument whose pieces go home at the next
  // look). From the operator (fastmm-ctl pool sweep).
  PoolSweep = 18,
  // A change of a spot instrument's base asset on its accounts that no fill and no transfer of the
  // engine's made ([engine] base_flows): a token dividend, an airdrop, a venue's adjustment, a
  // deposit. The message is a ControlBaseFlowMsg, a record the engine journals (kSynthetic): a
  // replay finds the flow again from the balances.
  BaseFlow = 19,
  // Engine -> venue, on the outbound ring ([engine] md_on_demand; hdr.instrument, arg 1: the
  // engine needs the instrument's market data, 0: it does not). A connector that subscribes streams
  // on an open connection (Binance Spot and USD-M) unsubscribes the instrument's streams on 0 and
  // reports its book gone (ConnectionStateMsg::kMdReleased), and subscribes them again on 1, the
  // book coming back by its snapshot; on 2 it carries the top of book and trades only, the book
  // reported gone (md_demand_arg). Others ignore it. The engine ignores it as an input.
  MdDemand = 20,
  // Operator -> engine -> venue (ControlInstrumentMsg: hdr.venue, the venue's symbol, arg the Tier
  // it starts at): add the symbol to the table. The engine forwards it to the venue on the outbound
  // ring unless the table has it already or is full; a venue that lists instruments while it runs
  // (VenueCaps::listing) reads the symbol's rules and answers with an InstrumentListMsg.
  ListInstrument = 21,
  // Engine -> venue, on the outbound ring (hdr.instrument, hdr.venue: the instrument's venue and
  // each member of its pool): the instrument is in the shared table and the venue's symbol table
  // under that id; the venue takes it in (order path, market data at the level MdDemand asks for).
  // The engine ignores it as an input.
  InstrumentListed = 22,
  // Operator -> engine (hdr.instrument, arg: the Tier): the instrument's tier from now on, as
  // StrategyContext::admit (a retire in progress ends; an instrument expiring or gone refuses).
  SetTier = 23,
  // Operator -> engine (hdr.instrument): retire the instrument, as StrategyContext::retire.
  Retire = 24,
  // Engine -> venue, on the outbound ring (hdr.instrument): the strategy wants to trade an
  // instrument it is not enabled for (admit to Quoted, a listing at Quoted). fastmm-gateway owns
  // the instruments of its attachments: it grants the claim unless another strategy trades the
  // instrument ([gateway.shared] aside), and answers on the order ring with the same command, arg
  // 1 granted, 0 refused; the engine then enables the instrument and gives it the tier asked for.
  // A connector ignores it.
  Claim = 25,
  // The session's lease from its sentinel ([engine] sentinel, live/sentinel.hpp; arg 1: held, 0:
  // lost). Lost: quoting stops, the quotes are pulled and every working order is cancelled, as the
  // sentinel is about to do; held again: quoting may resume. fastmm-live sends a lost before the
  // engine starts, so nothing is quoted before the first grant.
  Lease = 26,
  // The session hands its resting orders to a successor (fastmm-live, a `handoff keep` on the
  // control socket; arg: bit per venue whose orders stay): nothing new is sent from here (no order,
  // no replace, no quote), the quotes are held where they rest, and on every other venue they are
  // pulled and the working orders cancelled. The successor adopts what rests at its first
  // reconciliation (EngineConfig::adopt_venues).
  HandOver = 27,
};
[[nodiscard]] constexpr std::string_view to_string(ControlCommand c) noexcept {
  switch (c) {
    case ControlCommand::Stop:
      return "Stop";
    case ControlCommand::PullQuotes:
      return "PullQuotes";
    case ControlCommand::ResumeQuotes:
      return "ResumeQuotes";
    case ControlCommand::TripKill:
      return "TripKill";
    case ControlCommand::ResetKill:
      return "ResetKill";
    case ControlCommand::Reload:
      return "Reload";
    case ControlCommand::FlushStats:
      return "FlushStats";
    case ControlCommand::RecalibrateTsc:
      return "RecalibrateTsc";
    case ControlCommand::TripVenueKill:
      return "TripVenueKill";
    case ControlCommand::Flatten:
      return "Flatten";
    case ControlCommand::SetLimits:
      return "SetLimits";
    case ControlCommand::Reconcile:
      return "Reconcile";
    case ControlCommand::SetUnderlyingLimit:
      return "SetUnderlyingLimit";
    case ControlCommand::TakeOver:
      return "TakeOver";
    case ControlCommand::Transfer:
      return "Transfer";
    case ControlCommand::ResetLossBudget:
      return "ResetLossBudget";
    case ControlCommand::ReduceOnly:
      return "ReduceOnly";
    case ControlCommand::PoolHome:
      return "PoolHome";
    case ControlCommand::PoolSweep:
      return "PoolSweep";
    case ControlCommand::BaseFlow:
      return "BaseFlow";
    case ControlCommand::MdDemand:
      return "MdDemand";
    case ControlCommand::ListInstrument:
      return "ListInstrument";
    case ControlCommand::InstrumentListed:
      return "InstrumentListed";
    case ControlCommand::SetTier:
      return "SetTier";
    case ControlCommand::Retire:
      return "Retire";
    case ControlCommand::Claim:
      return "Claim";
    case ControlCommand::Lease:
      return "Lease";
    case ControlCommand::HandOver:
      return "HandOver";
  }
  return "?";
}

// Why a kill switch (global or one venue's) was tripped. The engine records the first reason per
// flag; fastmm-live decides from it whether to exit ([engine] on_kill) and shows it in the status.
enum class KillReason : std::uint8_t {
  None = 0,
  Requested = 1,            // ControlCommand::TripKill: shutdown, operator
  MaxLoss = 2,              // [risk] max_loss
  TransportFull = 3,        // the outbound ring to a venue was full
  JournalOverflow = 4,      // the journal ring was full
  AllVenuesKilled = 5,      // every venue with instruments has its own kill bit set
  VenueFatal = 6,           // venue error map: bad key, signature, permission, failed auth
  VenueHardStop = 7,        // venue error map: REST stopped (IP ban)
  OrderRingOverflow = 8,    // fastmm-live: a venue's order-event ring overflowed
  StrategyError = 9,        // a strategy hook reported an error (Python hot hooks)
  FeedLost = 10,            // a multicast feed cannot rebuild its books (nasdaq_itch)
  OrderIdsExhausted = 11,   // the session's 32-bit client order id sequence is used up
  DeadMansSwitchLost = 12,  // the venue-side countdown could not be refreshed within its window
  GatewayMaxLoss = 13,      // fastmm-gateway: the account's [gateway] max_loss, over every strategy
  GatewayOperator = 14,     // fastmm-gateway: an operator's `kill` on the gateway's control socket
  StoreFailure =
      15,  // fastmm-live: the store failed or dropped records ([storage] kill_on_failure)
};
// Kill reasons are kept per venue id for ids 0..kKillVenueSlots-1; higher ids share the last slot,
// as they share the last kill bit (RiskEngine::venue_bit).
inline constexpr std::size_t kKillVenueSlots = 63;  // == kMaxVenues (core/strong_id.hpp)
[[nodiscard]] constexpr std::string_view to_string(KillReason r) noexcept {
  switch (r) {
    case KillReason::None:
      return "None";
    case KillReason::Requested:
      return "Requested";
    case KillReason::MaxLoss:
      return "MaxLoss";
    case KillReason::TransportFull:
      return "TransportFull";
    case KillReason::JournalOverflow:
      return "JournalOverflow";
    case KillReason::AllVenuesKilled:
      return "AllVenuesKilled";
    case KillReason::VenueFatal:
      return "VenueFatal";
    case KillReason::VenueHardStop:
      return "VenueHardStop";
    case KillReason::OrderRingOverflow:
      return "OrderRingOverflow";
    case KillReason::StrategyError:
      return "StrategyError";
    case KillReason::FeedLost:
      return "FeedLost";
    case KillReason::OrderIdsExhausted:
      return "OrderIdsExhausted";
    case KillReason::DeadMansSwitchLost:
      return "DeadMansSwitchLost";
    case KillReason::GatewayMaxLoss:
      return "GatewayMaxLoss";
    case KillReason::GatewayOperator:
      return "GatewayOperator";
    case KillReason::StoreFailure:
      return "StoreFailure";
  }
  return "?";
}

// How far an operator flatten (ControlCommand::Flatten) got. The engine publishes it with its
// live stats and fastmm-live copies it into the status file and the control socket's `status`.
enum class FlattenState : std::uint8_t {
  Off = 0,       // none was asked for in this session
  Working = 1,   // quoting is off in its scope and reduce-only slices are going out
  Flat = 2,      // it finished: no position left in its scope
  TimedOut = 3,  // [engine] flatten_timeout_ms elapsed with a position left; it gave up
  Stopped = 4,   // the operator resumed quoting before it finished
};
[[nodiscard]] constexpr std::string_view to_string(FlattenState s) noexcept {
  switch (s) {
    case FlattenState::Off:
      return "Off";
    case FlattenState::Working:
      return "Working";
    case FlattenState::Flat:
      return "Flat";
    case FlattenState::TimedOut:
      return "TimedOut";
    case FlattenState::Stopped:
      return "Stopped";
  }
  return "?";
}

enum class LogLevel : std::uint8_t { Trace = 0, Debug = 1, Info = 2, Warn = 3, Error = 4, Off = 5 };
[[nodiscard]] constexpr std::string_view to_string(LogLevel l) noexcept {
  switch (l) {
    case LogLevel::Trace:
      return "TRACE";
    case LogLevel::Debug:
      return "DEBUG";
    case LogLevel::Info:
      return "INFO";
    case LogLevel::Warn:
      return "WARN";
    case LogLevel::Error:
      return "ERROR";
    case LogLevel::Off:
      return "OFF";
  }
  return "?";
}

}  // namespace fastmm
