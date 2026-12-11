#pragma once
// Event bus message structs (5.5). Every message:
//   * starts with a 64-byte EventHeader whose first 4 bytes are the total length and 5th
//     byte the EventType (MsgRing protocol),
//   * is trivially copyable with sizeof a multiple of 64 (explicit padding),
//   * carries a `version` so journals remain readable across layout changes.
//
// Messages are constructed in place inside a ring/journal buffer; use init_header().
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/enums.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/fixed_string.hpp"
#include "fastmm/core/input.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/risk_limits.hpp"
#include "fastmm/core/strong_id.hpp"
#include "fastmm/core/time.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>

namespace fastmm {

inline constexpr std::uint8_t kMessageVersion = 1;

// One price level. Shared by book messages and the L2 book.
struct Level {
  Price price;
  Qty qty;
  constexpr bool operator==(const Level&) const noexcept = default;
};
static_assert(sizeof(Level) == 16 && std::is_trivially_copyable_v<Level>);

struct EventHeader {
  enum Flags : std::uint8_t {
    kSynthetic = 1U << 0,  // generated locally (reconcile fill, sim), not from the venue
    kReplayed = 1U << 1,   // came from a journal
    kSnapshot = 1U << 2,   // BookDelta carries a full snapshot
    kOutbound = 1U << 3,   // engine -> venue message copied into the journal
    // Journal only (format v2, ADR-0010): reserved0 holds the engine clock at consumption as a
    // signed ns delta from the previous kEngineTime record or EngineTimeMsg.
    kEngineTime = 1U << 4,
    kDropped = 1U << 5,  // journal only: outbound message the transport did not accept
    // BookDelta: the venue's update changed more levels on this side than the message carries,
    // and the side holds the ones nearest the touch (LevelSpill). A book level behind the last
    // one it carries may be stale; L2Book drops those.
    kTruncatedBids = 1U << 6,
    kTruncatedAsks = 1U << 7,
  };

  std::uint32_t len;     // total bytes incl. header, multiple of 64   (offset 0)
  EventType type;        // (offset 4)
  std::uint8_t version;  // kMessageVersion
  VenueId venue;
  std::uint8_t flags;
  InstrumentId instrument;  // dense id, invalid for non-instrument events (offset 8)
  std::uint32_t reserved0;  // journal: engine-time delta when kEngineTime (offset 12)
  std::uint64_t seq;        // engine consumption order; assigned by JournalWriter (16)
  std::uint64_t venue_seq;  // venue update id / sequence number (24)
  Timestamp exch_ts;        // venue event time (32)
  Timestamp recv_ts;        // T0 wall-clock (40)
  Cycles t0_cycles;         // T0 raw TSC at recv (48)
  std::uint32_t t1_delta;   // cycles T0->T1 (decoded)  (56)
  std::uint32_t t2_delta;   // cycles T0->T2 (book applied) (60)
};
static_assert(sizeof(EventHeader) == 64);
static_assert(offsetof(EventHeader, len) == 0 && offsetof(EventHeader, type) == 4);
static_assert(std::is_trivially_copyable_v<EventHeader>);

// For fixed-size messages len defaults to sizeof(M); BookDeltaMsg passes size_for().
template <class M>
constexpr void init_header(M& m,
                           EventType type,
                           InstrumentId inst = {},
                           VenueId venue = {},
                           std::uint32_t len = static_cast<std::uint32_t>(sizeof(M))) noexcept {
  static_assert(std::is_trivially_copyable_v<M>);
  FASTMM_ASSERT(len % 64 == 0 && len >= sizeof(EventHeader));
  m.hdr = EventHeader{};
  m.hdr.len = len;
  m.hdr.type = type;
  m.hdr.version = kMessageVersion;
  m.hdr.venue = venue;
  m.hdr.instrument = inst;
}

// ---- market data ---------------------------------------------------------------------

// Bids then asks follow the fixed part as a flexible array of Level (bid_count + ask_count).
// Used both for deltas (qty == 0 means delete) and full snapshots (flag kSnapshot).
//
// Never construct a BookDeltaMsg by value, not even with zero levels. The fixed part is 96
// bytes but hdr.len is rounded to the 64-byte message granule, so size_for(0, 0) == 128.
// Everything that forwards a message copies hdr.len bytes (MsgRing, journal, BookSyncer), so a
// stack or member BookDeltaMsg is read 32 bytes past its end. Build it in place instead:
//   alignas(64) std::byte buf[BookDeltaMsg::size_for(bids, asks)];   or   ring.try_reserve(len)
struct BookDeltaMsg {
  EventHeader hdr;
  std::uint32_t bid_count;
  std::uint32_t ask_count;
  std::uint64_t first_update_id;  // Binance U
  std::uint64_t last_update_id;   // Binance u / Bybit u
  std::uint64_t prev_update_id;   // Binance futures pu (0 if n/a)

  [[nodiscard]] static constexpr std::uint32_t size_for(std::uint32_t bids,
                                                        std::uint32_t asks) noexcept {
    const std::uint32_t raw =
        static_cast<std::uint32_t>(sizeof(BookDeltaMsg)) + (bids + asks) * 16U;
    return (raw + 63U) & ~63U;
  }
  [[nodiscard]] Level* levels() noexcept {
    return reinterpret_cast<Level*>(reinterpret_cast<std::byte*>(this) + sizeof(BookDeltaMsg));
  }
  [[nodiscard]] const Level* levels() const noexcept {
    return reinterpret_cast<const Level*>(reinterpret_cast<const std::byte*>(this) +
                                          sizeof(BookDeltaMsg));
  }
  [[nodiscard]] std::span<const Level> bids() const noexcept { return {levels(), bid_count}; }
  [[nodiscard]] std::span<const Level> asks() const noexcept {
    return {levels() + bid_count, ask_count};
  }
  [[nodiscard]] std::span<Level> bids() noexcept { return {levels(), bid_count}; }
  [[nodiscard]] std::span<Level> asks() noexcept { return {levels() + bid_count, ask_count}; }
  [[nodiscard]] bool is_snapshot() const noexcept {
    return (hdr.flags & EventHeader::kSnapshot) != 0;
  }
};
static_assert(sizeof(BookDeltaMsg) == 96 && alignof(BookDeltaMsg) == 8);
// The header flags of a delta whose bids and/or asks kept only the levels nearest the touch.
[[nodiscard]] constexpr std::uint8_t truncation_flags(bool bids, bool asks) noexcept {
  std::uint8_t f = 0;
  if (bids) f |= EventHeader::kTruncatedBids;
  if (asks) f |= EventHeader::kTruncatedAsks;
  return f;
}
using BookSnapshotMsg = BookDeltaMsg;  // same layout; hdr.type == BookSnapshot, kSnapshot set
// EventType::OwnLevels, the same layout: each level is our resting quantity at that price as the
// feed shows it from now on, zero for none. The update ids are unused.
using OwnLevelsMsg = BookDeltaMsg;

// One side of a public trade as the venue names it, on venues that publish who traded
// (Hyperliquid: wallet addresses; Lighter: account indexes). Copied as sent; FastMM gives it no
// meaning.
enum class PartyIdKind : std::uint8_t {
  None = 0,     // the venue did not name this side
  Account = 1,  // a numeric account id, `bytes` holds it as a little-endian uint64 (account())
  Address = 2,  // an address or public key, `len` raw bytes in the order written (0x hex text)
};

struct PartyId {
  static constexpr std::size_t kMaxBytes = 30;
  PartyIdKind kind;
  std::uint8_t len;  // bytes used: 8 for an Account, the address's length for an Address
  std::uint8_t bytes[kMaxBytes];

  [[nodiscard]] constexpr bool known() const noexcept { return kind != PartyIdKind::None; }
  // The account id; 0 for another kind.
  [[nodiscard]] std::uint64_t account() const noexcept {
    std::uint64_t v = 0;
    if (kind == PartyIdKind::Account) std::memcpy(&v, bytes, sizeof(v));
    return v;
  }
  [[nodiscard]] std::span<const std::uint8_t> raw() const noexcept { return {bytes, len}; }
  [[nodiscard]] static PartyId of_account(std::uint64_t id) noexcept {
    PartyId p{};
    p.kind = PartyIdKind::Account;
    p.len = sizeof(id);
    std::memcpy(p.bytes, &id, sizeof(id));
    return p;
  }
  // Empty when `raw` is longer than kMaxBytes.
  [[nodiscard]] static PartyId of_address(std::span<const std::uint8_t> raw) noexcept {
    PartyId p{};
    if (raw.empty() || raw.size() > kMaxBytes) return p;
    p.kind = PartyIdKind::Address;
    p.len = static_cast<std::uint8_t>(raw.size());
    std::memcpy(p.bytes, raw.data(), raw.size());
    return p;
  }
  constexpr bool operator==(const PartyId&) const noexcept = default;
};
static_assert(sizeof(PartyId) == 32 && std::is_trivially_copyable_v<PartyId>);

struct TradeParties {
  PartyId buyer;
  PartyId seller;
  constexpr bool operator==(const TradeParties&) const noexcept = default;
};
static_assert(sizeof(TradeParties) == 64 && std::is_trivially_copyable_v<TradeParties>);

// A trade whose venue names the buyer and the seller carries them in the 64 bytes after the
// message: hdr.len is kSizeWithParties and parties() points at them. Every other trade, and every
// trade journaled before them, is 128 bytes and parties() is null; a reader that knows nothing of
// them steps over the tail by hdr.len. As for BookDeltaMsg, such a trade is written in place
// (set_parties() needs kSizeWithParties bytes there), and a TradeMsg copied by value loses the
// tail: copy *parties() instead.
struct TradeMsg {
  static constexpr std::uint32_t kSizeWithParties = 192;
  // pad_[0]: the venue does not say which side took liquidity (a CME trade with AggressorSide 0, an
  // ITCH trade against a non-displayed order or a cross); `aggressor` is then Side::Buy and means
  // nothing, so a queue model cannot tell which side's orders the print reached.
  static constexpr std::uint8_t kNoAggressor = 1;

  EventHeader hdr;
  Price price;
  Qty qty;
  std::uint64_t trade_id;
  Side aggressor;
  std::uint8_t pad_[39];  // pad_[0]: kNoAggressor

  [[nodiscard]] bool has_aggressor() const noexcept { return pad_[0] != kNoAggressor; }

  [[nodiscard]] const TradeParties* parties() const noexcept {
    if (hdr.len < kSizeWithParties) return nullptr;
    return reinterpret_cast<const TradeParties*>(reinterpret_cast<const std::byte*>(this) +
                                                 sizeof(TradeMsg));
  }
  void set_parties(const TradeParties& p) noexcept {
    hdr.len = kSizeWithParties;
    std::memcpy(reinterpret_cast<std::byte*>(this) + sizeof(TradeMsg), &p, sizeof(p));
  }
};
static_assert(sizeof(TradeMsg) == 128);
static_assert(TradeMsg::kSizeWithParties == sizeof(TradeMsg) + sizeof(TradeParties));

struct BookTickerMsg {
  EventHeader hdr;
  Price bid_px;
  Qty bid_qty;
  Price ask_px;
  Qty ask_qty;
  std::uint8_t pad_[32];
};
static_assert(sizeof(BookTickerMsg) == 128);

// Options ticker (EventType::OptionTicker): the venue's mark, implied volatilities and greeks for
// one option instrument. mark_price is in the instrument's price unit (the base coin for Deribit
// inverse options); underlying_price (the forward the venue prices the option on) and
// index_price are in the underlying's quote currency. Implied vols are annualised decimals
// (0.312 = 31.2 %). Greeks are copied as the venue reports them (Deribit: Black-76 delta, gamma
// per quote unit, vega and rho per 1 vol / rate point, theta per day, in the quote currency; see
// core/options/black76.hpp). NaN marks a field the venue did not send.
struct OptionTickerMsg {
  EventHeader hdr;
  Price mark_price;        // 64
  Price underlying_price;  // 72
  Price index_price;       // 80
  double mark_iv;          // 88
  double bid_iv;           // 96
  double ask_iv;           // 104
  double delta;            // 112
  double gamma;            // 120
  double vega;             // 128
  double theta;            // 136
  double rho;              // 144
  double interest_rate;    // 152  annualised decimal
  std::uint8_t pad_[32];   // 160
};
static_assert(sizeof(OptionTickerMsg) == 192);
static_assert(offsetof(OptionTickerMsg, mark_iv) == 88 &&
              offsetof(OptionTickerMsg, interest_rate) == 152);

// ---- order events (venue -> engine) ----------------------------------------------------

struct OrderAckMsg {
  // The venue amended the resting order in place (Binance Spot order.amend.keepPriority,
  // execution type REPLACED): same venue order, same queue position, fills so far kept. Without
  // it an ack under a new client id means a new venue order whose cumulative quantity is zero.
  static constexpr std::uint8_t kAmendedInPlace = 1U << 0;

  EventHeader hdr;
  ClientOrderId cl_ord_id;
  VenueOrderId venue_order_id;
  std::uint8_t flags;
  std::uint8_t pad_[14];
};
static_assert(sizeof(OrderAckMsg) == 128);

struct OrderRejectMsg {
  EventHeader hdr;
  ClientOrderId cl_ord_id;
  RejectReason reason;
  std::uint8_t pad0_[3];
  std::int32_t venue_code;
  FixedString<40> text;
  std::uint8_t pad_[7];
};
static_assert(sizeof(OrderRejectMsg) == 128);

struct OrderCancelAckMsg {
  EventHeader hdr;
  ClientOrderId cl_ord_id;
  VenueOrderId venue_order_id;
  std::uint8_t pad0_[7];
  Qty cum_qty;  // filled before the cancel took effect
};
static_assert(sizeof(OrderCancelAckMsg) == 128);

struct OrderCancelRejectMsg {
  EventHeader hdr;
  ClientOrderId cl_ord_id;
  RejectReason reason;  // VenueUnknownOrder => the venue has no such order
  std::uint8_t pad0_[3];
  std::int32_t venue_code;
  FixedString<40> text;
  std::uint8_t pad_[7];
};
static_assert(sizeof(OrderCancelRejectMsg) == 128);

struct OrderFillMsg {
  // The execution comes from the venue's trade history (Venue::request_executions), not from the
  // private stream: it may already have been booked, so cum_qty and leaves_qty are not reported and
  // the OMS works out how much of it is new (Oms::on_fill, OmsUpdate::corrected_qty).
  static constexpr std::uint8_t kReplayed = 1U << 0;
  // A replayed execution naming no order whose order the connector could not look up yet and will
  // ask for again (ReplayScheduler): a later copy with the same exec_id names it, or, once the
  // connector gives up, a last copy without this flag says it never will. fastmm-gateway holds it
  // back from every strategy until then; an engine books it as any fill naming no order.
  static constexpr std::uint8_t kUnresolved = 1U << 1;
  EventHeader hdr;
  ClientOrderId cl_ord_id;
  VenueOrderId venue_order_id;
  ExecId exec_id;  // dedupe key
  std::uint8_t pad0_[6];
  Price price;
  Qty qty;      // this execution
  Qty cum_qty;  // cumulative after this execution (0 with kReplayed: the venue did not say)
  Qty leaves_qty;
  Notional fee;  // >= 0 paid, < 0 rebate; in units of fee_asset
  Side side;
  Liquidity liquidity;
  FeeAsset fee_asset;  // Quote: `fee` is a quote amount; Base: base units; Other: not convertible
  std::uint8_t flags;  // kReplayed, kUnresolved
  std::uint8_t pad_[52];
};
static_assert(sizeof(OrderFillMsg) == 256);

struct OrderExpiredMsg {
  EventHeader hdr;
  ClientOrderId cl_ord_id;
  VenueOrderId venue_order_id;
  std::uint8_t pad0_[7];
  Qty cum_qty;
};
static_assert(sizeof(OrderExpiredMsg) == 128);

struct PositionUpdateMsg {
  EventHeader hdr;
  Qty qty;  // signed net position
  Price avg_px;
  Notional realized;
  Notional unrealized;
  Notional fees;
  std::uint8_t pad_[24];
};
static_assert(sizeof(PositionUpdateMsg) == 128);

// A perpetual funding payment the venue booked on the account's position in hdr.instrument
// (EventType::Funding). `amount` is signed, in `asset` (the settlement currency): negative paid,
// positive received. hdr.exch_ts is the venue's time of the payment. `funding_id` is the venue's
// id of it (Binance tranId, Bybit execId); the engine and the gateway book one id per instrument
// once, so the private stream and a replay from the venue's history may both deliver it.
struct FundingMsg {
  // From the venue's history (Venue::request_executions), not the private stream.
  static constexpr std::uint8_t kReplayed = 1U << 0;
  EventHeader hdr;
  Notional amount;       // 64
  ExecId funding_id;     // 72 -> 113
  FixedString<8> asset;  // 113 -> 122
  std::uint8_t flags;    // 122 kReplayed
  std::uint8_t pad_[5];  // -> 128
};
static_assert(sizeof(FundingMsg) == 128 && offsetof(FundingMsg, funding_id) == 72 &&
              offsetof(FundingMsg, flags) == 122);

// Money that entered or left one account other than by its trades and funding
// (EventType::AccountFlow): a deposit, a withdrawal or a transfer between accounts, as the venue
// reported it. `amount` is signed, in `asset`: positive in, negative out. hdr.venue is the account
// (a pool member's own id), hdr.exch_ts the venue's time of it; hdr.instrument is invalid.
// `flow_id` is the venue's id of it, empty when the venue gives none. The engine changes nothing
// for it: its balances follow the venue's absolute reports (BalanceMsg), which come with it or
// after it. The journal records it like any input, and a backtest with [backtest]
// balances_from_journal moves the simulated account by it at its time.
struct AccountFlowMsg {
  EventHeader hdr;
  Notional amount;          // 64
  FixedString<8> asset;     // 72 -> 81
  FixedString<40> flow_id;  // 81 -> 122
  std::uint8_t pad_[6];     // -> 128
};
static_assert(sizeof(AccountFlowMsg) == 128 && offsetof(AccountFlowMsg, asset) == 72 &&
              offsetof(AccountFlowMsg, flow_id) == 81);
// The account's holding of one asset on one venue (EventType::Balance), as the venue reports it at
// its time hdr.exch_ts. Every amount is absolute, in `asset`: a venue update replaces the last one
// (a delta would turn one lost message into a lasting error). hdr.instrument is invalid.
//   spot         free (spendable now) and locked (held by open orders); total = free + locked;
//                equity = total; maintenance 0.
//   derivatives  free = available for new orders, locked = initial margin in use (positions and
//                orders), total = wallet balance, equity = wallet + unrealised PnL, maintenance =
//                maintenance margin.
// kAccount: the account's cross-collateral margin (Bybit's unified account, OKX's multi-currency
// modes, Binance USD-M multi-assets mode) valued in `asset`, usually USD; the derivatives of the
// venue draw on it instead of their settlement asset.
// A snapshot (the balance leg of a reconciliation, a REST refresh) is a run of messages flagged
// kSnapshot whose last one also carries kSnapshotEnd: an asset of the venue it did not name holds
// nothing. A snapshot naming no asset is one message with an empty `asset`.
// kWithdrawable: `withdrawable` is what the venue lets leave the account now by an internal
// transfer (Binance USD-M maxWithdrawAmount, which unrealised profit does not count towards).
// Without the flag a venue reports none and `free` is what can leave.
struct BalanceMsg {
  static constexpr std::uint8_t kSnapshot = 1U << 0;
  static constexpr std::uint8_t kSnapshotEnd = 1U << 1;
  static constexpr std::uint8_t kAccount = 1U << 2;
  static constexpr std::uint8_t kWithdrawable = 1U << 3;
  EventHeader hdr;
  Notional free;          // 64
  Notional locked;        // 72
  Notional total;         // 80
  Notional equity;        // 88
  Notional maintenance;   // 96
  FixedString<8> asset;   // 104 -> 113
  std::uint8_t flags;     // 113
  std::uint8_t pad_[6];   // -> 120
  Notional withdrawable;  // 120, with kWithdrawable
};
static_assert(sizeof(BalanceMsg) == 128 && offsetof(BalanceMsg, asset) == 104 &&
              offsetof(BalanceMsg, flags) == 113 && offsetof(BalanceMsg, withdrawable) == 120);

// A record of a recorded session in the stream of a source that follows its journal, ahead of the
// market data it must reach the runs before (backtest/follow_source.hpp): `hdr`, of type Padding,
// which no source yields and no engine takes, then a copy of the record (ParamUpdate, Control,
// AccountFlow, a Balance that ends a snapshot). It is never journaled and never reaches an engine.
struct SessionRecordMsg {
  EventHeader hdr;
  [[nodiscard]] const EventHeader& record() const noexcept {
    return *reinterpret_cast<const EventHeader*>(this + 1);
  }
};
static_assert(sizeof(SessionRecordMsg) == 64);

// The venue's reference prices and funding of one derivative (EventType::PerpState), from its
// public market data. Market data: it rides the market-data ring and the journal, so a replay sees
// the same values at the same engine times. hdr.exch_ts is the venue's time of the values.
// `fields` names what the message carries; the engine keeps the last value of each field with the
// time it arrived (core/perp_book.hpp), so a venue that publishes mark, index and funding on
// separate channels sends one message per channel.
//   mark_price        kMark: the price the venue values positions and liquidations at
//   index_price       kIndex: the spot index the mark and the funding follow
//   funding_rate      kFunding: the rate the venue will apply at next_funding, per funding
//                     interval, as a decimal (0.0001 = 1 bp); positive: longs pay shorts
//   funding_interval  kFunding: how often funding is paid (a continuous venue reports the rate
//                     over this interval: Deribit's current_funding, 8 h)
//   next_funding      kFunding: venue time of the next payment; zero when funding is continuous
//   open_interest     kOpenInterest: contracts open
struct PerpStateMsg {
  static constexpr std::uint8_t kMark = 1U << 0;
  static constexpr std::uint8_t kIndex = 1U << 1;
  static constexpr std::uint8_t kFunding = 1U << 2;
  static constexpr std::uint8_t kOpenInterest = 1U << 3;
  EventHeader hdr;
  Price mark_price;           // 64
  Price index_price;          // 72
  double funding_rate;        // 80
  Duration funding_interval;  // 88
  Timestamp next_funding;     // 96
  Qty open_interest;          // 104
  std::uint8_t fields;        // 112
  std::uint8_t pad_[15];      // -> 128
};
static_assert(sizeof(PerpStateMsg) == 128 && offsetof(PerpStateMsg, funding_rate) == 80 &&
              offsetof(PerpStateMsg, fields) == 112);

// A venue changed an instrument's trading rules or trading status while the session ran
// (EventType::InstrumentRules): the connector read them again (venues/instrument_rules.hpp) and
// found them different from the last it reported. It rides the order ring, which drops nothing,
// and the journal, so a replay changes the rules at the same engine time. `changed` names the
// fields that differ; the engine takes those and leaves the rest of the instrument as it is, so a
// field the session kept from its configuration ([venues.<name>] rules_mismatch = "warn") stays
// until the venue changes it. A zero max_qty or max_notional is no limit, as in Instrument.
//   cause  kRefresh: the periodic read; kRefusal: a read after the venue refused an order for its
//          rules or status
struct InstrumentRulesMsg {
  static constexpr std::uint8_t kTick = 1U << 0;
  static constexpr std::uint8_t kLot = 1U << 1;
  static constexpr std::uint8_t kMinQty = 1U << 2;
  static constexpr std::uint8_t kMaxQty = 1U << 3;
  static constexpr std::uint8_t kMinNotional = 1U << 4;
  static constexpr std::uint8_t kMaxNotional = 1U << 5;
  static constexpr std::uint8_t kStatus = 1U << 6;
  static constexpr std::uint8_t kRefresh = 0;
  static constexpr std::uint8_t kRefusal = 1;
  EventHeader hdr;
  Price tick;             // 64
  Qty lot;                // 72
  Qty min_qty;            // 80
  Qty max_qty;            // 88
  Notional min_notional;  // 96
  Notional max_notional;  // 104
  TradingStatus status;   // 112
  std::uint8_t changed;   // 113
  std::uint8_t cause;     // 114
  std::uint8_t pad_[13];  // -> 128
};
static_assert(sizeof(InstrumentRulesMsg) == 128 && offsetof(InstrumentRulesMsg, tick) == 64 &&
              offsetof(InstrumentRulesMsg, status) == 112);

// An instrument joins the table while the session runs (EventType::InstrumentList). A venue that
// lists instruments (VenueCaps::listing) read the rules of a symbol an operator asked for
// (ControlCommand::ListInstrument) and sends them on the order ring, which drops nothing, with no
// id: hdr.instrument and inst.id are invalid. The engine gives the instrument the next id of its
// table (ids are never reused within a session), journals its own copy with that id (kSynthetic)
// and tells the venue (ControlCommand::InstrumentListed). A replay lists it again under the same id
// from the venue's record; the engine's copy lets a later part of a journal, whose header table
// was written before it, and a reader of the journal, know the id. A listing whose table is not the
// engine's names its id in hdr.instrument and inst.id (a gateway's, which every strategy attached
// to it lists alike; a simulator's): the engine takes it at that id or not at all.
//   tier   the Tier it starts at (ControlInstrumentMsg::arg, the [[universe]] rule's)
//   cause  kRequested: an operator's ListInstrument; kDiscovered: a [[universe]] rule matched it on
//          the venue's instrument list; kFirstData: a backtest's [[universe]] rule, at the
//          instrument's first market data
struct InstrumentListMsg {
  static constexpr std::uint8_t kRequested = 0;
  static constexpr std::uint8_t kDiscovered = 1;
  static constexpr std::uint8_t kFirstData = 2;
  EventHeader hdr;
  Instrument inst;        // 64
  Tier tier;              // 192
  std::uint8_t cause;     // 193
  std::uint8_t pad_[62];  // -> 256
};
static_assert(sizeof(InstrumentListMsg) == 256 && offsetof(InstrumentListMsg, inst) == 64 &&
              offsetof(InstrumentListMsg, tier) == 192 &&
              std::is_trivially_copyable_v<InstrumentListMsg>);

// A funding id in the list of venue ids a restarted session's store already holds
// (store::Recovery::VenueResume::known_exec_ids, next to the trade ids): the prefix keeps the two
// id spaces apart.
inline constexpr std::string_view kFundingIdPrefix = "funding:";

// ---- engine-internal -------------------------------------------------------------------

struct TimerMsg {
  EventHeader hdr;
  TimerId timer_id;
  std::uint8_t engine;  // 1: the engine's own timer (max_param_age), not the strategy's
  std::uint8_t pad0_[3];
  std::uint64_t user_data;
  Timestamp fire_ts;
  std::uint8_t pad_[40];
};
static_assert(sizeof(TimerMsg) == 128);

struct ControlMsg {
  EventHeader hdr;
  ControlCommand command;
  std::uint8_t pad0_[7];
  std::uint64_t arg;
  std::uint8_t pad_[48];
};
static_assert(sizeof(ControlMsg) == 128);
// ControlCommand::TripKill's arg for a stop that was asked for (fastmm-live's --duration, a signal,
// fastmm-ctl stop): the engine pulls its quotes and cancels as for any trip, and logs it as a stop.
inline constexpr std::uint64_t kTripKillPlannedStop = 1;
// ControlCommand::TripKill's arg when the store failed or dropped records and [storage]
// kill_on_failure is set: the engine trips with KillReason::StoreFailure.
inline constexpr std::uint64_t kTripKillStoreFailure = 2;

// ControlCommand::SetLimits: a ControlMsg with the new limits after it. The prefix is a ControlMsg
// (same type, same offsets), so the engine's dispatch reads `command` from either and only this
// command looks past it; hdr.len tells the rings, the journal and a replay how long the record is.
// ControlLimitsMsg::arg. A record without kLimitsCheckBalance leaves [risk] check_balance alone
// (journals from before the flag).
inline constexpr std::uint64_t kLimitsCheckBalance = 1;    // kLimitsCheckBalanceOn is the value
inline constexpr std::uint64_t kLimitsCheckBalanceOn = 2;  // check_balance = true
// The operator turned a limit off (fastmm-ctl limits --force); ControlUnderlyingMsg::flags too.
inline constexpr std::uint64_t kLimitsForced = 4;
struct ControlLimitsMsg {
  EventHeader hdr;
  ControlCommand command;
  std::uint8_t pad0_[7];
  std::uint64_t arg;
  RiskLimits limits;
  std::uint8_t pad_[16];
};
static_assert(sizeof(ControlLimitsMsg) == 192 && std::is_trivially_copyable_v<ControlLimitsMsg>);
static_assert(offsetof(ControlLimitsMsg, command) == offsetof(ControlMsg, command) &&
              offsetof(ControlLimitsMsg, arg) == offsetof(ControlMsg, arg));

// ControlCommand::ListInstrument: a ControlMsg naming a venue's symbol (hdr.venue; the pool's
// primary for a pooled venue) and, in `arg`, the Tier it starts at.
struct ControlInstrumentMsg {
  EventHeader hdr;
  ControlCommand command;
  std::uint8_t pad0_[7];
  std::uint64_t arg;
  Symbol symbol;
  std::uint8_t pad_[27];
};
static_assert(sizeof(ControlInstrumentMsg) == sizeof(ControlMsg) &&
              std::is_trivially_copyable_v<ControlInstrumentMsg>);
static_assert(offsetof(ControlInstrumentMsg, command) == offsetof(ControlMsg, command) &&
              offsetof(ControlInstrumentMsg, arg) == offsetof(ControlMsg, arg));

// ControlCommand::MdDemand's arg for a level: 0 none, 1 the whole book (what every journal before
// the levels says for "needed"), 2 the top of book and trades.
[[nodiscard]] constexpr std::uint64_t md_demand_arg(MdLevel l) noexcept {
  return l == MdLevel::Full ? 1 : l == MdLevel::Top ? 2 : 0;
}
[[nodiscard]] constexpr MdLevel md_demand_level(std::uint64_t arg) noexcept {
  return arg == 1 ? MdLevel::Full : arg == 2 ? MdLevel::Top : MdLevel::None;
}

// ControlCommand::SetUnderlyingLimit: a ControlMsg whose `arg` is the new max_net (raw Qty, base
// units; 0 lifts the limit) of the underlying at index `underlying` of the session's plan
// (core/underlying.hpp), named in `name` for the log and a journal reader.
struct ControlUnderlyingMsg {
  EventHeader hdr;
  ControlCommand command;
  std::uint8_t underlying;
  std::uint8_t flags;  // kLimitsForced
  std::uint8_t pad0_[5];
  std::uint64_t arg;
  FixedString<8> name;
  std::uint8_t pad_[39];
};
static_assert(sizeof(ControlUnderlyingMsg) == sizeof(ControlMsg) &&
              std::is_trivially_copyable_v<ControlUnderlyingMsg>);
static_assert(offsetof(ControlUnderlyingMsg, command) == offsetof(ControlMsg, command) &&
              offsetof(ControlUnderlyingMsg, arg) == offsetof(ControlMsg, arg));

// ControlCommand::Transfer: one step of a pool treasury's transfer (core/treasury.hpp), on the
// treasury's ring into the engine, which journals it. hdr.venue is the pool's primary; `arg` the
// amount (raw Notional) of `asset` moved from account `from` to account `to`.
//
// With kHeld (the treasury's reserve = true) the engine keeps the payout out of the payer's
// balance (BalanceBook::reserve), by `seq`: a Reserve holds at most the payer's free estimate, a
// Sent sets the hold to `arg`, Failed and Released give it back, Done gives it back and moves `arg`
// out of `from` and into `to` until their next reports. Without it the engine counts the record.
// With kLane the record belongs to the pool's transfer lane (core/transfer_lane.hpp): the engine's
// own Request, Planned and Done are kSynthetic, the worker's answers are inputs; `code` and
// `http_status` carry the venue's answer to a refusal.
struct ControlTransferMsg {
  static constexpr std::uint8_t kHeld = 1;
  static constexpr std::uint8_t kLane = 2;

  EventHeader hdr;
  ControlCommand command;
  std::uint8_t event;  // TreasuryEventKind: planned (dry run), sent, done, failed, timed out, ...
  std::uint8_t state;  // TransferState of the venue's answer; Unknown without one
  VenueId from;
  VenueId to;
  std::uint8_t flags;  // kHeld
  std::uint8_t pad0_[2];
  std::uint64_t arg;
  FixedString<8> asset;       // 80
  FixedString<31> client_id;  // 89
  FixedString<23> venue_ref;  // 121: the venue's id of the transfer
  std::uint8_t pad1_[7];      // 145
  std::uint64_t seq;          // 152: the treasury's counter of the transfer
  std::int32_t code;          // 160: the venue's error code, 0 without one
  std::uint16_t http_status;  // 164
  std::uint8_t pad_[26];      // 166 -> 192
};
static_assert(sizeof(ControlTransferMsg) == 192 &&
              std::is_trivially_copyable_v<ControlTransferMsg>);
static_assert(offsetof(ControlTransferMsg, command) == offsetof(ControlMsg, command) &&
              offsetof(ControlTransferMsg, arg) == offsetof(ControlMsg, arg) &&
              offsetof(ControlTransferMsg, asset) == 80 &&
              offsetof(ControlTransferMsg, client_id) == 89 &&
              offsetof(ControlTransferMsg, venue_ref) == 121 &&
              offsetof(ControlTransferMsg, seq) == 152 &&
              offsetof(ControlTransferMsg, code) == 160 &&
              offsetof(ControlTransferMsg, http_status) == 164);

// ControlCommand::BaseFlow: a change of the base asset of spot instrument hdr.instrument on the
// accounts of pool hdr.venue (the primary) that the engine's fills and transfers do not explain
// ([engine] base_flows). `arg` is the change (raw Qty, two's complement: negative left the
// accounts), `balance` the accounts' total of `asset` and `position` the position of the
// instrument(s) of that base before it (raw); kBooked: the position took it. The engine journals it
// as a record (kSynthetic); a replay finds it again.
struct ControlBaseFlowMsg {
  static constexpr std::uint8_t kBooked = 1;

  EventHeader hdr;
  ControlCommand command;
  std::uint8_t flags;  // kBooked
  std::uint8_t pad0_[6];
  std::uint64_t arg;
  std::int64_t balance;   // 80
  std::int64_t position;  // 88
  FixedString<8> asset;   // 96
  std::uint8_t pad_[23];  // 105 -> 128
};
static_assert(sizeof(ControlBaseFlowMsg) == sizeof(ControlMsg) &&
              std::is_trivially_copyable_v<ControlBaseFlowMsg>);
static_assert(offsetof(ControlBaseFlowMsg, command) == offsetof(ControlMsg, command) &&
              offsetof(ControlBaseFlowMsg, arg) == offsetof(ControlMsg, arg) &&
              offsetof(ControlBaseFlowMsg, balance) == 80 &&
              offsetof(ControlBaseFlowMsg, position) == 88 &&
              offsetof(ControlBaseFlowMsg, asset) == 96);

struct ConnectionStateMsg {
  // reason_code of a Disconnected naming an instrument on channel 0: the venue stopped that
  // instrument's market data because the engine asked it to (ControlCommand::MdDemand).
  static constexpr std::int32_t kMdReleased = 0x4d44;
  // flags of a Live on channel 1: the venue reconciles its orders and executions now (a Reconcile
  // Begin ... End follows), so the engine keeps the venue's new orders refused until that End.
  static constexpr std::uint8_t kReconcileFollows = 1;
  EventHeader hdr;
  ConnState state;
  std::uint8_t channel;  // 0 = market data, 1 = order/user stream
  // Channel 1: which of the venue's private connections this is, when it has more than one (a
  // user stream and an order connection, say). Channel 1 is live when every link that reported
  // is: one link coming back does not hide another that is still down.
  std::uint8_t link;
  std::uint8_t flags;  // kReconcileFollows
  std::int32_t reason_code;
  std::uint8_t pad_[56];
};
static_assert(sizeof(ConnectionStateMsg) == 128);

// Control thread injects the venue's view after a reconnect (5.8). A reconciliation is a
// Begin, N OpenOrder / Position records, then End.
//
// Begin with kSentWatermark set carries the highest client order id (New or Replace) the venue had
// taken from the outbound ring when it requested the snapshot. Orders with a higher id were not yet
// sent, so the snapshot cannot contain them and End must not mark them cancelled. Without the flag
// every order of the venue missing from the snapshot is cancelled.
struct ReconcileMsg {
  enum class Kind : std::uint8_t { Begin = 0, OpenOrder = 1, Position = 2, End = 3 };
  static constexpr std::uint8_t kSentWatermark = 1U << 0;
  // Begin: every execution the venue made since the last one the engine booked was replayed before
  // this snapshot (Venue::request_executions succeeded), so the snapshot's quantities are the
  // venue's own and nothing in it has to be guessed at. Without it the connector could not ask, and
  // a quantity the snapshot reports that no fill covered is an estimate: see
  // Engine::book_missed_fill and Oms::reconcile_end.
  static constexpr std::uint8_t kExecutionsExact = 1U << 1;
  EventHeader hdr;
  Kind kind;
  Side side;
  OrderState state;
  // Kind::OpenOrder: the order's type and time in force as the venue reports them, for an order the
  // engine adopts ([engine] succession = "adopt"); Limit and Gtc from a connector that does not
  // say.
  OrderType type;
  TimeInForce tif;
  std::uint8_t pad0_[3];
  ClientOrderId cl_ord_id;
  VenueOrderId venue_order_id;
  std::uint8_t pad1_[7];
  Price price;
  Qty orig_qty;
  Qty cum_qty;
  Qty position_qty;              // Kind::Position
  Price avg_px;                  // Kind::Position
  ClientOrderId sent_watermark;  // Kind::Begin, valid with kSentWatermark
  std::uint8_t flags;            // Kind::Begin: kSentWatermark
  std::uint8_t pad_[15];
};
static_assert(sizeof(ReconcileMsg) == 192);

struct LatencySampleMsg {
  EventHeader hdr;
  std::uint8_t interval;  // LatencyInterval index
  std::uint8_t pad0_[7];
  std::uint64_t count;
  std::int64_t p50_ns;
  std::int64_t p90_ns;
  std::int64_t p99_ns;
  std::int64_t p999_ns;
  std::int64_t max_ns;
  std::uint8_t pad_[8];
};
static_assert(sizeof(LatencySampleMsg) == 128);

// Journal only: what a replay or a backtest over the journal can start from. The bytes the strategy
// was handed to restore() at the start (Kind::Restored, flagged kAccepted when it took them), and
// the checkpoints (Kind::Snapshot): every [engine] checkpoint_s, and at a warm standby's take-over,
// the strategy's state() (no bytes for a strategy that keeps none), the engine's positions and its
// open orders. One state is written as records of at most kChunkBytes each: `id` numbers the
// states of the session, `part` says what the bytes are (kStatePart: the strategy's state;
// kPositionsPart: StatePosition entries; kOrdersPart: StateOrder entries, format v4), and
// `offset` / `total` place them in it. `version` is the strategy's state_version
// (strategies/hooks.hpp) when it wrote the bytes; 0 in journals from before it was recorded. A
// record is the 128-byte head and its bytes padded to 64. Never dispatched.
struct StrategyStateMsg {
  enum class Kind : std::uint8_t { Restored = 0, Snapshot = 1 };
  static constexpr std::uint8_t kStatePart = 0;
  static constexpr std::uint8_t kPositionsPart = 1;
  static constexpr std::uint8_t kOrdersPart = 2;
  static constexpr std::uint8_t kAccepted = 1U << 0;
  static constexpr std::uint32_t kChunkBytes = 16384;
  EventHeader hdr;
  std::uint64_t id;
  std::uint32_t total;   // bytes of the part
  std::uint32_t offset;  // of this record's bytes in the part
  std::uint32_t bytes;   // after the head
  Kind kind;
  std::uint8_t part;
  std::uint8_t flags;
  std::uint8_t pad0_;
  std::uint32_t version;
  std::uint8_t pad_[36];
  [[nodiscard]] static constexpr std::uint32_t size_for(std::uint32_t n) noexcept {
    return 128 + (n + 63) / 64 * 64;
  }
  [[nodiscard]] const std::byte* data() const noexcept {
    return reinterpret_cast<const std::byte*>(this) + 128;
  }
};
static_assert(sizeof(StrategyStateMsg) == 128 && offsetof(StrategyStateMsg, version) == 88);

// One instrument's position in a StrategyStateMsg's kPositionsPart: on the account (venue) whose
// Reconcile Position would set it.
struct StatePosition {
  std::uint32_t instrument;
  std::uint8_t venue;
  std::uint8_t pad_[3];
  std::int64_t qty_raw;
  std::int64_t avg_px_raw;
};
static_assert(sizeof(StatePosition) == 24 && std::is_trivially_copyable_v<StatePosition>);

// One open order in a StrategyStateMsg's kOrdersPart: on the account (venue) it went to, its
// OrderState and Order::flags, its price and what it has left.
struct StateOrder {
  std::uint64_t cl_ord_id;
  std::uint32_t instrument;
  std::uint8_t venue;
  std::uint8_t side;   // Side
  std::uint8_t state;  // OrderState
  std::uint8_t flags;  // Order::flags
  std::int64_t price_raw;
  std::int64_t leaves_raw;
};
static_assert(sizeof(StateOrder) == 32 && std::is_trivially_copyable_v<StateOrder>);

// Journal only (format v2): the engine clock as an absolute value. Written when the engine starts
// and finishes, and before a consumed event whose clock delta does not fit kEngineTime's int32 ns.
// Never dispatched.
struct EngineTimeMsg {
  enum class Kind : std::uint8_t { Sync = 0, Start = 1, Finish = 2 };
  EventHeader hdr;
  Timestamp engine_ts;
  Kind kind;
  std::uint8_t pad_[55];
};
static_assert(sizeof(EngineTimeMsg) == 128);

// New strategy parameter values (ADR-0013): up to kMaxFields (field index, raw value) pairs, built
// and validated off the engine thread (strategies/param_publisher.hpp). The engine applies them
// together at one event, journals the message and calls on_params. A field index is the position
// of the parameter in the strategy's schema; the journal header records the schema, so a replay
// resolves indices by name. A raw value is the field's int64 form (ParamDesc::get_raw): the value
// of an integer or bool, the raw fixed-point value of Price, Qty, Notional and Ratio, the
// nanoseconds of a Duration and the IEEE-754 bits of a double. `origin` names the publisher (the
// control socket's sequence is the one fastmm-ctl waits on) and `source` who asked for the change
// (`fastmm-ctl param --source`), both zero in journals written before they existed. `arm` moves
// the update's instruments into an arm of the [ab] test (strategies/ab_test.hpp): kArmKeep leaves
// them where they are, kArmNone takes them out of the test, k + 1 puts them in arm k.
struct ParamUpdateMsg {
  static constexpr std::size_t kMaxFields = 32;
  static constexpr std::size_t kSourceLen = 40;  // `source`, NUL-terminated
  static constexpr std::uint8_t kArmKeep = 0;
  static constexpr std::uint8_t kArmNone = 0xFF;
  // hdr.instrument of an update for every instrument: the invalid id.
  static constexpr InstrumentId kAllInstruments{};
  enum class Origin : std::uint8_t {
    Strategy = 0,    // the strategy's own publisher (a slow tier, a model), or not recorded
    Control = 1,     // the control socket (fastmm-ctl param)
    Experiment = 2,  // the [ab] test: an arm's parameters at a block boundary, a stop, a promote
    Config = 3,      // [strategy.overrides], at the start of the session
  };
  // `flags`. kReset: the named parameters stop being the instrument's own and take the shared
  // value again, which `value` carries; for every instrument, each instrument's own value of them
  // is dropped. An update for every instrument with an arm is a reset as well.
  static constexpr std::uint8_t kReset = 1U << 0;

  EventHeader hdr;
  std::uint32_t count;              // pairs used
  Origin origin;                    //
  std::uint8_t arm;                 // kArmKeep, kArmNone or arm + 1
  std::uint8_t flags;               // kReset
  std::uint8_t pad0_[1];            //
  std::uint64_t publish_seq;        // the publisher's sequence number, from 1
  std::uint16_t field[kMaxFields];  // schema index of each pair
  char source[kSourceLen];          // who asked for it, e.g. "manual", "scheduled:drain"
  std::uint8_t pad1_[8];            //
  std::int64_t value[kMaxFields];   // raw value of each pair

  [[nodiscard]] bool all_instruments() const noexcept { return !hdr.instrument.valid(); }
  // The update drops the instruments' own values of the parameters it names (kReset).
  [[nodiscard]] bool resets() const noexcept {
    return (flags & kReset) != 0 || (all_instruments() && arm != kArmKeep);
  }
  [[nodiscard]] std::string_view source_view() const noexcept {
    std::size_t n = 0;
    while (n < kSourceLen && source[n] != '\0') ++n;
    return {source, n};
  }
  // Copies `s` into `source`, cut to kSourceLen - 1 bytes.
  void set_source(std::string_view s) noexcept {
    const std::size_t n = s.size() < kSourceLen - 1 ? s.size() : kSourceLen - 1;
    for (std::size_t i = 0; i < kSourceLen; ++i) source[i] = i < n ? s[i] : '\0';
  }
};
// "strategy", "control", "ab", "config": the store's param_updates.origin.
[[nodiscard]] constexpr std::string_view to_string(ParamUpdateMsg::Origin o) noexcept {
  switch (o) {
    case ParamUpdateMsg::Origin::Control:
      return "control";
    case ParamUpdateMsg::Origin::Experiment:
      return "ab";
    case ParamUpdateMsg::Origin::Config:
      return "config";
    case ParamUpdateMsg::Origin::Strategy:
      break;
  }
  return "strategy";
}
static_assert(sizeof(ParamUpdateMsg) == 448 && std::is_trivially_copyable_v<ParamUpdateMsg>);
static_assert(offsetof(ParamUpdateMsg, count) == 64 && offsetof(ParamUpdateMsg, origin) == 68 &&
              offsetof(ParamUpdateMsg, arm) == 69 && offsetof(ParamUpdateMsg, flags) == 70 &&
              offsetof(ParamUpdateMsg, field) == 80 && offsetof(ParamUpdateMsg, source) == 144 &&
              offsetof(ParamUpdateMsg, value) == 192);

// ---- input and output streams (core/input.hpp) ----------------------------------------

// A record of an [[inputs]] stream (EventType::Input) as the engine consumes it, or one the
// strategy sent on an [[outputs]] stream (EventType::Output, journal only). hdr.instrument is the
// key (invalid for a stream without keys), hdr.exch_ts the producer's clock when it wrote the
// record, hdr.recv_ts the reader's when it took it, hdr.venue_seq the producer's sequence number.
// Like BookDeltaMsg it is variable-length: hdr.len is length_for(size), and only `size` bytes of
// `data` travel.
struct InputMsg {
  EventHeader hdr;
  std::uint16_t stream;  // InputId (OutputId for Output)
  std::uint16_t size;    // data bytes
  std::uint32_t pad_;
  std::byte data[kMaxInputBytes];

  [[nodiscard]] static constexpr std::uint32_t length_for(std::size_t data_bytes) noexcept {
    return static_cast<std::uint32_t>((72 + data_bytes + 63) & ~std::size_t{63});
  }
  [[nodiscard]] std::span<const std::byte> bytes() const noexcept {
    return {data, size <= kMaxInputBytes ? size : kMaxInputBytes};
  }
};
static_assert(sizeof(InputMsg) == 512 && offsetof(InputMsg, data) == 72 &&
              std::is_trivially_copyable_v<InputMsg>);
static_assert(InputWire::kType == static_cast<std::uint8_t>(EventType::Input));

// ---- outbound (engine -> venue) --------------------------------------------------------

struct OutNewOrderMsg {
  EventHeader hdr;
  ClientOrderId cl_ord_id;
  Price price;
  Qty qty;
  Side side;
  OrderType type;
  TimeInForce tif;
  std::uint8_t reduce_only;
  std::uint8_t arm;  // the [ab] arm it was sent under: 0 none, k + 1 arm k (Order::arm)
  std::uint8_t pad_[35];
};
static_assert(sizeof(OutNewOrderMsg) == 128 && offsetof(OutNewOrderMsg, arm) == 92);

struct OutCancelMsg {
  EventHeader hdr;
  ClientOrderId cl_ord_id;
  VenueOrderId venue_order_id;  // may be empty if not yet acked
  std::uint8_t pad_[15];
};
static_assert(sizeof(OutCancelMsg) == 128);

struct OutReplaceMsg {
  EventHeader hdr;
  ClientOrderId cl_ord_id;       // new id
  ClientOrderId orig_cl_ord_id;  // order being replaced
  VenueOrderId venue_order_id;
  std::uint8_t pad0_[7];
  Price price;
  Qty qty;
  std::uint8_t arm;  // the [ab] arm it was sent under: 0 none, k + 1 arm k (Order::arm)
  std::uint8_t pad_[47];
};
static_assert(sizeof(OutReplaceMsg) == 192 && offsetof(OutReplaceMsg, arm) == 144);

// ---- L3 (ITCH-style) -------------------------------------------------------------------

struct OrderAddL3Msg {
  EventHeader hdr;
  std::uint64_t order_ref;
  Price price;
  Qty qty;
  Side side;
  std::uint8_t pad_[39];
};
static_assert(sizeof(OrderAddL3Msg) == 128);

struct OrderExecL3Msg {
  // exec_flags. Zero (E, and records written before the field existed) is a printable execution.
  static constexpr std::uint8_t kNonPrintable = 1U << 0;  // ITCH C with Printable = N

  EventHeader hdr;
  std::uint64_t order_ref;
  Qty exec_qty;
  Price exec_price;  // zero -> at the order's price
  std::uint64_t match_id;
  std::uint8_t exec_flags;
  std::uint8_t pad_[31];

  [[nodiscard]] bool printable() const noexcept { return (exec_flags & kNonPrintable) == 0; }
};
static_assert(sizeof(OrderExecL3Msg) == 128);

struct OrderCancelL3Msg {
  EventHeader hdr;
  std::uint64_t order_ref;
  Qty canceled_qty;  // zero -> delete the whole order
  std::uint8_t pad_[48];
};
static_assert(sizeof(OrderCancelL3Msg) == 128);

struct OrderReplaceL3Msg {
  EventHeader hdr;
  std::uint64_t old_order_ref;
  std::uint64_t new_order_ref;
  Price price;
  Qty qty;
  std::uint8_t pad_[32];
};
static_assert(sizeof(OrderReplaceL3Msg) == 128);

// Largest fixed-size message; BookDelta is bounded separately by kMaxBookLevelsPerMsg.
inline constexpr std::uint32_t kMaxBookLevelsPerMsg = 1024;
inline constexpr std::uint32_t kMaxMsgBytes =
    BookDeltaMsg::size_for(kMaxBookLevelsPerMsg, kMaxBookLevelsPerMsg);

// Every message: trivially copyable with the EventHeader first. Fixed-size messages are
// additionally a multiple of 64 bytes (BookDeltaMsg is variable-length: see size_for()).
template <class M>
concept MessageLike = std::is_trivially_copyable_v<M> &&
                      std::is_same_v<decltype(M::hdr), EventHeader> && alignof(M) <= 64;
template <class M>
concept FixedSizeMessage = MessageLike<M> && (sizeof(M) % 64 == 0);
static_assert(MessageLike<BookDeltaMsg> && MessageLike<InputMsg> &&
              FixedSizeMessage<OrderFillMsg> && FixedSizeMessage<OutReplaceMsg>);
static_assert(FixedSizeMessage<TradeMsg> && FixedSizeMessage<BookTickerMsg> &&
              FixedSizeMessage<OptionTickerMsg> && FixedSizeMessage<OrderAckMsg> &&
              FixedSizeMessage<OrderRejectMsg> && FixedSizeMessage<OrderCancelAckMsg> &&
              FixedSizeMessage<OrderCancelRejectMsg> && FixedSizeMessage<OrderExpiredMsg> &&
              FixedSizeMessage<PositionUpdateMsg> && FixedSizeMessage<FundingMsg> &&
              FixedSizeMessage<AccountFlowMsg> && FixedSizeMessage<BalanceMsg> &&
              FixedSizeMessage<PerpStateMsg> && FixedSizeMessage<InstrumentRulesMsg> &&
              FixedSizeMessage<InstrumentListMsg> && FixedSizeMessage<ControlInstrumentMsg> &&
              FixedSizeMessage<TimerMsg> && FixedSizeMessage<ControlMsg> &&
              FixedSizeMessage<ConnectionStateMsg> && FixedSizeMessage<ReconcileMsg> &&
              FixedSizeMessage<LatencySampleMsg> && FixedSizeMessage<EngineTimeMsg> &&
              FixedSizeMessage<StrategyStateMsg> && FixedSizeMessage<OutNewOrderMsg> &&
              FixedSizeMessage<OutCancelMsg> && FixedSizeMessage<OrderAddL3Msg> &&
              FixedSizeMessage<OrderExecL3Msg> && FixedSizeMessage<OrderCancelL3Msg> &&
              FixedSizeMessage<OrderReplaceL3Msg>);

template <MessageLike M>
[[nodiscard]] FASTMM_FORCE_INLINE const M& msg_cast(const EventHeader* h) noexcept {
  return *reinterpret_cast<const M*>(h);
}

}  // namespace fastmm
