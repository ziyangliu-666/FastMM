// Balances (BalanceMsg, core/balance_book.hpp): the table the engine keeps per venue and asset, the
// estimate its own orders and fills move between the venue's reports, the pre-trade check and the
// strategy's view (ctx.balance, ctx.margin, ctx.balance_room, on_balance).
#include "fastmm/core/balance_book.hpp"
#include "fastmm/core/engine.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace fastmm;

namespace {

Price px(const char* s) {
  return Price::from_decimal(s).value();
}
Qty qt(const char* s) {
  return Qty::from_decimal(s).value();
}
Notional nt(const char* s) {
  return Notional::from_decimal(s).value();
}

constexpr InstrumentId kSpot{0};  // BTCUSDT spot, venue 0
constexpr InstrumentId kPerp{1};  // BTCUSDT linear perpetual, venue 1, USDT margin
constexpr InstrumentId kEth{2};   // ETHUSDT spot, venue 0: shares USDT with kSpot
constexpr VenueId kSpotVenue{0};
constexpr VenueId kPerpVenue{1};

InstrumentTable make_table() {
  InstrumentTable t;
  Instrument s{};
  s.symbol = "BTCUSDT";
  s.base = "BTC";
  s.quote = "USDT";
  s.venue = kSpotVenue;
  s.asset_class = AssetClass::Spot;
  s.flags = Instrument::kEnabled;
  s.tick = px("0.01");
  s.lot = qt("0.0001");
  s.min_qty = qt("0.0001");
  REQUIRE(t.add(s));
  Instrument p = s;
  p.venue = kPerpVenue;
  p.asset_class = AssetClass::Perpetual;
  p.lot = qt("0.001");
  p.min_qty = qt("0.001");
  REQUIRE(t.add(p));
  Instrument e = s;
  e.symbol = "ETHUSDT";
  e.base = "ETH";
  REQUIRE(t.add(e));
  return t;
}

// 10 bps taker on every instrument; the perpetual's initial margin is 10 % of its notional.
EngineConfig make_config() {
  EngineConfig cfg;
  cfg.fees = FeeTable::from_bps(2, 10);
  cfg.balance.initial_margin[kPerp.value] = Ratio::from_decimal("0.1").value();
  return cfg;
}

BalanceMsg report(VenueId venue,
                  const char* asset,
                  const char* free,
                  const char* locked,
                  std::int64_t venue_ms,
                  std::uint8_t flags = 0) {
  BalanceMsg m{};
  init_header(m, EventType::Balance, InstrumentId::invalid(), venue);
  m.asset.assign(asset);
  m.free = nt(free);
  m.locked = nt(locked);
  m.total = m.free + m.locked;
  m.equity = m.total;
  m.flags = flags;
  if (venue_ms > 0) m.hdr.exch_ts = Timestamp{venue_ms * 1'000'000};
  return m;
}

struct Transport {
  std::vector<std::vector<std::byte>> out;
  bool send(const EventHeader& m) noexcept {
    const auto* b = reinterpret_cast<const std::byte*>(&m);
    out.emplace_back(b, b + m.len);
    return true;
  }
  std::size_t send(std::span<const EventHeader* const> batch) noexcept {
    for (const EventHeader* m : batch) static_cast<void>(send(*m));
    return batch.size();
  }
  [[nodiscard]] bool supports_replace(VenueId) const noexcept { return true; }
  [[nodiscard]] std::vector<const OutNewOrderMsg*> news() const {
    std::vector<const OutNewOrderMsg*> r;
    for (const auto& b : out) {
      const auto* h = reinterpret_cast<const EventHeader*>(b.data());
      if (h->type == EventType::OutNewOrder)
        r.push_back(reinterpret_cast<const OutNewOrderMsg*>(h));
    }
    return r;
  }
};

// Records what on_balance saw and what the context said at that moment; with sell_on_fill, sells
// 0.001 BTC at 51000 from every on_fill.
struct Watcher {
  std::vector<BalanceMsg> seen;
  Balance usdt_at_hook;
  bool sell_on_fill = false;
  std::vector<ClientOrderId> sent;
  template <class Ctx>
  void on_balance(Ctx& ctx, const BalanceMsg& m) {
    seen.push_back(m);
    usdt_at_hook = ctx.balance(kSpotVenue, "USDT");
  }
  template <class Ctx>
  void on_fill(Ctx& ctx, const Fill&) {
    if (!sell_on_fill) return;
    auto id = ctx.send(NewOrderRequest::limit(kSpot, Side::Sell, px("51000"), qt("0.001")));
    REQUIRE(id.has_value());
    sent.push_back(*id);
  }
};

struct Rig {
  using E = Engine<Watcher, SimClock, Transport, InlineFeed>;
  InstrumentTable table = make_table();
  SimClock clock{Timestamp{seconds(1000).ns}};
  Transport transport;
  InlineFeed feed{1 << 20};
  Watcher strategy;
  std::unique_ptr<E> engine;
  std::uint32_t execs = 0;

  explicit Rig(const EngineConfig& cfg = make_config()) {
    engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy);
    engine->warm_up();
    engine->start();
    book(kSpot, "49990", "50010");
    book(kPerp, "49990", "50010");
    book(kEth, "2999", "3001");
  }
  void drain() {
    while (engine->step() > 0) {
    }
  }
  template <class M>
  void push(M& m) {
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
    drain();
  }
  void book(InstrumentId id, const char* bid, const char* ask) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d, EventType::BookSnapshot, id, table.get(id).venue, BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->bid_count = d->ask_count = 1;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
    drain();
  }
  void balance(BalanceMsg m) { push(m); }
  Result<ClientOrderId, RejectReason> send(
      InstrumentId id, Side side, const char* price, const char* qty, bool reduce_only = false) {
    NewOrderRequest r = NewOrderRequest::limit(id, side, px(price), qt(qty));
    r.reduce_only = reduce_only;
    return engine->send_order(r);
  }
  void ack(InstrumentId id, ClientOrderId cl, std::int64_t venue_ms = 0) {
    OrderAckMsg m{};
    init_header(m, EventType::OrderAck, id, table.get(id).venue);
    m.cl_ord_id = cl;
    m.venue_order_id.assign("v" + std::to_string(cl.value));
    if (venue_ms > 0) m.hdr.exch_ts = Timestamp{venue_ms * 1'000'000};
    push(m);
  }
  void cancel_ack(InstrumentId id, ClientOrderId cl, std::int64_t venue_ms, const char* cum = "0") {
    OrderCancelAckMsg m{};
    init_header(m, EventType::OrderCancelAck, id, table.get(id).venue);
    m.cl_ord_id = cl;
    m.cum_qty = qt(cum);
    m.hdr.exch_ts = Timestamp{venue_ms * 1'000'000};
    push(m);
  }
  void fill(InstrumentId id,
            ClientOrderId cl,
            Side side,
            const char* price,
            const char* qty,
            const char* cum,
            const char* leaves,
            const char* fee,
            FeeAsset fee_asset,
            std::int64_t venue_ms) {
    OrderFillMsg m{};
    init_header(m, EventType::OrderFill, id, table.get(id).venue);
    m.cl_ord_id = cl;
    m.side = side;
    m.price = px(price);
    m.qty = qt(qty);
    m.cum_qty = qt(cum);
    m.leaves_qty = qt(leaves);
    m.fee = nt(fee);
    m.fee_asset = fee_asset;
    m.exec_id.assign(std::to_string(++execs));
    m.hdr.exch_ts = Timestamp{venue_ms * 1'000'000};
    push(m);
  }
  [[nodiscard]] Balance bal(VenueId v, const char* asset) const {
    return engine->context().balance(v, asset);
  }
};

}  // namespace

TEST_CASE("core.balance: the table keeps the base and quote of each venue's instruments") {
  const InstrumentTable t = make_table();
  BalanceBook b;
  b.build(t, FeeTable::from_bps(0, 10));
  // venue 0: BTC, USDT, ETH; venue 1: USDT (the perpetual settles in it) and its account row.
  CHECK(b.size() == 5);
  CHECK_FALSE(b.live());
  CHECK_FALSE(b.balance(kSpotVenue, "USDT").known);
  CHECK(b.on_report(report(kSpotVenue, "usdt", "1000", "0", 5)));  // case-insensitive
  CHECK_FALSE(b.on_report(report(kSpotVenue, "DOGE", "7", "0", 5)));
  CHECK(b.stats().untracked == 1);
  CHECK(b.live());
  const Balance usdt = b.balance(kSpotVenue, "USDT");
  CHECK(usdt.known);
  CHECK(usdt.free == nt("1000"));
  CHECK(usdt.total == nt("1000"));
  CHECK(usdt.as_of == Timestamp{5'000'000});
  CHECK_FALSE(b.balance(kPerpVenue, "USDT").known);  // another venue's account
}

TEST_CASE("core.balance: a snapshot zeroes the assets it does not name") {
  const InstrumentTable t = make_table();
  BalanceBook b;
  b.build(t);
  REQUIRE(b.on_report(report(kSpotVenue, "BTC", "1", "0", 1)));
  REQUIRE(b.on_report(report(kSpotVenue, "ETH", "3", "0", 1)));
  b.on_report(report(kSpotVenue, "USDT", "500", "20", 9, BalanceMsg::kSnapshot));
  b.on_report(report(kSpotVenue, "BTC", "0.5", "0", 9, BalanceMsg::kSnapshot));
  CHECK(b.balance(kSpotVenue, "ETH").free == nt("3"));  // not over yet
  b.on_report(
      report(kSpotVenue, "", "0", "0", 9, BalanceMsg::kSnapshot | BalanceMsg::kSnapshotEnd));
  CHECK(b.balance(kSpotVenue, "ETH").known);
  CHECK(b.balance(kSpotVenue, "ETH").free.is_zero());
  CHECK(b.balance(kSpotVenue, "BTC").free == nt("0.5"));
  CHECK(b.balance(kSpotVenue, "USDT").locked == nt("20"));
  CHECK(b.stats().snapshots == 1);
  // The perpetual venue did not report: its rows stay unknown, its account row too.
  CHECK_FALSE(b.balance(kPerpVenue, "USDT").known);
  CHECK_FALSE(b.margin(kPerpVenue).known);
}

TEST_CASE("core.balance: what can be transferred out is free, capped where the venue says") {
  const InstrumentTable t = make_table();
  BalanceBook b;
  b.build(t);
  const auto row = [&](VenueId v) -> const BalanceBook::Row& {
    for (std::size_t i = 0; i < b.size(); ++i) {
      if (b.row(i).venue == v && b.row(i).asset.view() == "USDT" && !b.row(i).account)
        return b.row(i);
    }
    FAIL("no row");
    return b.row(0);
  };
  REQUIRE(b.on_report(report(kPerpVenue, "USDT", "1000", "0", 1)));
  CHECK(row(kPerpVenue).transferable() == nt("1000").raw);  // the venue does not say
  BalanceMsg m = report(kPerpVenue, "USDT", "1000", "0", 2);
  m.withdrawable = nt("600");
  m.flags = static_cast<std::uint8_t>(m.flags | BalanceMsg::kWithdrawable);
  REQUIRE(b.on_report(m));
  CHECK(row(kPerpVenue).transferable() == nt("600").raw);
  // A report without it keeps the last one; a lower free caps it.
  REQUIRE(b.on_report(report(kPerpVenue, "USDT", "400", "0", 3)));
  CHECK(row(kPerpVenue).transferable() == nt("400").raw);
  REQUIRE(b.on_report(report(kPerpVenue, "USDT", "900", "0", 4)));
  CHECK(row(kPerpVenue).transferable() == nt("600").raw);
}

TEST_CASE("core.balance: nothing is checked before a venue reports") {
  Rig r;
  auto id = r.send(kSpot, Side::Buy, "50000", "1000");  // 50 M USDT
  CHECK(id.has_value());
  CHECK_FALSE(r.engine->balances().live());
  CHECK(r.engine->context().balance_room(kSpot, Side::Buy, px("50000")) == Qty::max());
}

TEST_CASE("core.balance: spot orders hold the quote or the base and the check refuses the rest") {
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  r.balance(report(kSpotVenue, "BTC", "0.01", "0", 100));
  REQUIRE(r.strategy.seen.size() == 2);
  CHECK(r.strategy.usdt_at_hook.free == nt("1000"));

  // A buy of 0.01 at 50000 holds 500 plus the 10 bps taker fee.
  auto b1 = r.send(kSpot, Side::Buy, "49990", "0.01");
  REQUIRE(b1.has_value());
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("499.6001"));  // 1000 - 499.9 - 0.4999
  CHECK(r.bal(kSpotVenue, "USDT").locked == nt("500.3999"));
  // The same again does not fit.
  auto b2 = r.send(kSpot, Side::Buy, "49990", "0.01");
  REQUIRE_FALSE(b2.has_value());
  CHECK(b2.error() == RejectReason::BalanceShort);
  CHECK(r.engine->stats().risk_rejects_by_reason[RejectReason::BalanceShort] == 1);
  // ETHUSDT draws on the same USDT.
  CHECK(r.send(kEth, Side::Buy, "2999", "0.2").error() == RejectReason::BalanceShort);
  CHECK(r.send(kEth, Side::Buy, "2999", "0.1").has_value());
  // Sells draw on the base.
  CHECK(r.send(kSpot, Side::Sell, "50010", "0.02").error() == RejectReason::BalanceShort);
  auto s1 = r.send(kSpot, Side::Sell, "50010", "0.01");
  REQUIRE(s1.has_value());
  CHECK(r.bal(kSpotVenue, "BTC").free.is_zero());
  CHECK(r.bal(kSpotVenue, "BTC").locked == nt("0.01"));
  CHECK(r.bal(kSpotVenue, "BTC").total == nt("0.01"));

  // The room the context reports is what the check lets through.
  const Qty room = r.engine->context().balance_room(kSpot, Side::Buy, px("49990"));
  CHECK(room == qt("0.0039"));
  CHECK(r.send(kSpot, Side::Buy, "49990", "0.004").error() == RejectReason::BalanceShort);
  CHECK(r.send(kSpot, Side::Buy, "49990", "0.0039").has_value());
  const RiskHeadroom h = r.engine->context().risk_headroom(kSpot);
  CHECK(h.balance_sell_qty.is_zero());
  CHECK(h.balance_buy_qty < qt("0.0001"));  // the rest is fee rounding
}

TEST_CASE("core.balance: an order's end releases its hold and a fill moves the assets") {
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  r.balance(report(kSpotVenue, "BTC", "0", "0", 100));
  auto b1 = r.send(kSpot, Side::Buy, "50000", "0.01");  // holds 500.5
  REQUIRE(b1.has_value());
  r.ack(kSpot, *b1, 110);
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("499.5"));
  // Half fills at 49990 with 0.000005 BTC commission: the base arrives less the fee; the quote
  // pays the fill and the hold of the filled half goes.
  r.fill(
      kSpot, *b1, Side::Buy, "49990", "0.005", "0.005", "0.005", "0.000005", FeeAsset::Base, 120);
  const Balance usdt = r.bal(kSpotVenue, "USDT");
  CHECK(usdt.locked == nt("250.25"));
  CHECK(usdt.total == nt("750.05"));  // 1000 - 249.95
  CHECK(usdt.free == nt("499.8"));    // 750.05 - 250.25
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.004995"));
  // The cancel releases the rest.
  REQUIRE(r.engine->cancel_order(*b1).has_value());
  r.cancel_ack(kSpot, *b1, 130);
  CHECK(r.bal(kSpotVenue, "USDT").locked.is_zero());
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("750.05"));
  // A sell fill with the fee in the quote.
  auto s1 = r.send(kSpot, Side::Sell, "51000", "0.004");
  REQUIRE(s1.has_value());
  r.ack(kSpot, *s1, 140);
  r.fill(kSpot, *s1, Side::Sell, "51000", "0.004", "0.004", "0", "0.204", FeeAsset::Quote, 150);
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.000995"));
  CHECK(r.bal(kSpotVenue, "BTC").locked.is_zero());
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("953.846"));  // 750.05 + 204 - 0.204
}

TEST_CASE("core.balance: the venue's next report replaces the estimate and stamps decide") {
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  r.balance(report(kSpotVenue, "BTC", "0", "0", 100));
  auto b1 = r.send(kSpot, Side::Buy, "50000", "0.01");
  REQUIRE(b1.has_value());
  r.ack(kSpot, *b1, 110);
  // The venue reports after taking the order: its free already excludes the hold.
  r.balance(report(kSpotVenue, "USDT", "500", "500", 115));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("500"));
  // A fill the venue stamped before that report is in it already: nothing moves.
  r.fill(kSpot, *b1, Side::Buy, "50000", "0.002", "0.002", "0.008", "0", FeeAsset::Quote, 112);
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("500"));
  CHECK(r.bal(kSpotVenue, "USDT").total == nt("1000"));
  // One stamped after it moves the estimate.
  r.fill(kSpot, *b1, Side::Buy, "50000", "0.002", "0.004", "0.006", "0", FeeAsset::Quote, 120);
  CHECK(r.bal(kSpotVenue, "USDT").total == nt("900"));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("500.1"));  // the fee part of the hold comes back
  // A snapshot replaces everything again, and an asset it leaves out holds nothing.
  r.balance(report(kSpotVenue, "USDT", "600", "300", 130, BalanceMsg::kSnapshot));
  r.balance(
      report(kSpotVenue, "", "0", "0", 130, BalanceMsg::kSnapshot | BalanceMsg::kSnapshotEnd));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("600"));
  CHECK(r.bal(kSpotVenue, "BTC").known);
  CHECK(r.bal(kSpotVenue, "BTC").free.is_zero());
  CHECK(r.bal(kSpotVenue, "ETH").free.is_zero());
}

TEST_CASE("core.balance: orders sent before the first report hold from the report on") {
  Rig r;
  auto b1 = r.send(kSpot, Side::Buy, "50000", "0.01");
  REQUIRE(b1.has_value());
  r.ack(kSpot, *b1, 50);
  r.balance(report(kSpotVenue, "USDT", "499.5", "500.5", 100));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("499.5"));
  // Its end releases what it holds.
  REQUIRE(r.engine->cancel_order(*b1).has_value());
  r.cancel_ack(kSpot, *b1, 110);
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("1000"));
}

TEST_CASE("core.balance: a derivative holds its initial margin, reducing orders pass") {
  Rig r;
  r.balance(report(kPerpVenue, "USDT", "1000", "0", 100));
  // 0.1 at 50000 is 5000 notional, 500 initial margin.
  auto b1 = r.send(kPerp, Side::Buy, "50000", "0.1");
  REQUIRE(b1.has_value());
  CHECK(r.engine->context().margin(kPerpVenue).known);
  CHECK(r.engine->context().margin(kPerpVenue).available == nt("500"));
  CHECK(r.engine->context().margin(kPerpVenue).asset.view() == "USDT");
  // The sell side nets against the buy: the larger side holds.
  auto s1 = r.send(kPerp, Side::Sell, "50010", "0.1");  // 500.1: adds 0.1
  REQUIRE(s1.has_value());
  CHECK(r.engine->context().margin(kPerpVenue).available == nt("499.9"));
  CHECK(r.send(kPerp, Side::Buy, "49990", "0.11").error() == RejectReason::BalanceShort);
  CHECK(r.engine->context().balance_room(kPerp, Side::Buy, px("50000")) == qt("0.099"));
  // A fill turns the order's margin into the position's.
  r.ack(kPerp, *b1, 110);
  r.fill(kPerp, *b1, Side::Buy, "50000", "0.1", "0.1", "0", "1", FeeAsset::Quote, 120);
  const Margin m = r.engine->context().margin(kPerpVenue);
  CHECK(m.initial == nt("1000.1"));  // 500 for the position, 500.1 for the resting sell
  CHECK(m.available == nt("-1.1"));  // less the fee
  // The position is long 0.1: a sell that reduces it passes on no margin, a buy does not.
  CHECK(r.send(kPerp, Side::Buy, "49990", "0.001").error() == RejectReason::BalanceShort);
  r.ack(kPerp, *s1, 125);
  REQUIRE(r.engine->cancel_order(*s1).has_value());
  CHECK(r.send(kPerp, Side::Sell, "50010", "0.05", /*reduce_only=*/true).has_value());
}

TEST_CASE("core.balance: an account-wide margin row takes over the venue's derivatives") {
  Rig r;
  r.balance(report(kPerpVenue, "USDT", "10", "0", 100));
  CHECK(r.send(kPerp, Side::Buy, "50000", "0.01").error() == RejectReason::BalanceShort);
  BalanceMsg acct = report(kPerpVenue, "USD", "20000", "0", 101, BalanceMsg::kAccount);
  r.balance(acct);
  const Margin m = r.engine->context().margin(kPerpVenue);
  CHECK(m.account);
  CHECK(m.asset.view() == "USD");
  CHECK(m.available == nt("20000"));
  CHECK(r.send(kPerp, Side::Buy, "50000", "0.01").has_value());
  CHECK(r.engine->context().margin(kPerpVenue).available == nt("19950"));
}

TEST_CASE("core.balance: check_balance false keeps the table and refuses nothing") {
  EngineConfig cfg = make_config();
  cfg.balance.check = false;
  Rig r(cfg);
  r.balance(report(kSpotVenue, "USDT", "1", "0", 100));
  CHECK(r.send(kSpot, Side::Buy, "50000", "1").has_value());
  CHECK(r.bal(kSpotVenue, "USDT").free.raw < 0);
}

TEST_CASE("core.balance: replacing an order checks only what it adds") {
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "600", "0", 100));
  auto b1 = r.send(kSpot, Side::Buy, "50000", "0.01");  // holds 500.5
  REQUIRE(b1.has_value());
  r.ack(kSpot, *b1, 110);
  CHECK(r.engine->replace_order(*b1, px("50000"), qt("0.0119")).has_value());  // +95.095 fits
  auto b2 = r.send(kSpot, Side::Buy, "50000", "0.0001");
  REQUIRE(b2.has_value());
  r.ack(kSpot, *b2, 111);
  CHECK(r.engine->replace_order(*b2, px("50000"), qt("0.003")).error() ==
        RejectReason::BalanceShort);
}

// Found on the OKX demo: a report the venue sent while a post-only order was on its way held none
// of it, and the post-only's reject then released a hold the estimate no longer had (locked went to
// -1.69 USDT). An order the venue has not acknowledged keeps its hold on top of every report.
TEST_CASE("core.balance: an order in flight holds on top of a report until its ack") {
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  auto b1 = r.send(kSpot, Side::Buy, "50000", "0.01");  // holds 500.5, not acknowledged
  REQUIRE(b1.has_value());
  // A report the venue made before it took the order.
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 105));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("499.5"));
  CHECK(r.bal(kSpotVenue, "USDT").locked == nt("500.5"));
  // The venue refuses it (post-only would cross), stamped before the report: its hold goes all
  // the same, since no report had it.
  OrderRejectMsg rej{};
  init_header(rej, EventType::OrderReject, kSpot, kSpotVenue);
  rej.cl_ord_id = *b1;
  rej.reason = RejectReason::PostOnlyWouldCross;
  rej.hdr.exch_ts = Timestamp{104LL * 1'000'000};
  r.push(rej);
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("1000"));
  CHECK(r.bal(kSpotVenue, "USDT").locked.is_zero());

  // An ack stamped at or before a report that has the order gives the extra back.
  auto b2 = r.send(kSpot, Side::Buy, "50000", "0.01");
  REQUIRE(b2.has_value());
  r.balance(report(kSpotVenue, "USDT", "499.5", "500.5", 120));  // the venue has it
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("-1"));             // counted twice meanwhile
  r.ack(kSpot, *b2, 118);
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("499.5"));
  CHECK(r.bal(kSpotVenue, "USDT").locked == nt("500.5"));
  // One stamped after the report keeps it: the report did not have the order.
  auto s1 = r.send(kSpot, Side::Sell, "51000", "0.001");
  REQUIRE(s1.has_value());
  r.balance(report(kSpotVenue, "BTC", "0.01", "0", 130));
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.009"));
  r.ack(kSpot, *s1, 131);
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.009"));
}

TEST_CASE("core.balance: an order sent from on_fill into the slot the fill freed keeps its hold") {
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  r.balance(report(kSpotVenue, "BTC", "0.01", "0", 100));
  auto b1 = r.send(kSpot, Side::Buy, "50000", "0.001");
  REQUIRE(b1.has_value());
  r.ack(kSpot, *b1, 110);
  r.strategy.sell_on_fill = true;
  // The last fill ends the buy and frees its slot; the strategy's sell takes it.
  r.fill(kSpot, *b1, Side::Buy, "50000", "0.001", "0.001", "0", "0", FeeAsset::Quote, 120);
  REQUIRE(r.strategy.sent.size() == 1);
  r.strategy.sell_on_fill = false;
  CHECK(r.bal(kSpotVenue, "BTC").locked == nt("0.001"));
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.01"));
  CHECK(r.bal(kSpotVenue, "USDT").locked.is_zero());
  // Acknowledged, then a report that has it: held once.
  r.ack(kSpot, r.strategy.sent[0], 130);
  r.balance(report(kSpotVenue, "BTC", "0.01", "0.001", 131));
  CHECK(r.bal(kSpotVenue, "BTC").locked == nt("0.001"));
  // Its cancel releases it.
  REQUIRE(r.engine->cancel_order(r.strategy.sent[0]).has_value());
  r.cancel_ack(kSpot, r.strategy.sent[0], 140);
  CHECK(r.bal(kSpotVenue, "BTC").locked.is_zero());
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.011"));
}

namespace {

// One ask of `qty` at `price`.
DesiredQuotes ask(const char* price, const char* qty) {
  DesiredQuotes q;
  REQUIRE(q.ask(px(price), qt(qty)));
  return q;
}

std::vector<const OutNewOrderMsg*> news_after(const Transport& t, std::size_t from) {
  const auto all = t.news();
  return {all.begin() + static_cast<std::ptrdiff_t>(std::min(from, all.size())), all.end()};
}

std::size_t cancels(const Transport& t) {
  std::size_t n = 0;
  for (const auto& b : t.out) {
    if (reinterpret_cast<const EventHeader*>(b.data())->type == EventType::OutCancel) ++n;
  }
  return n;
}

}  // namespace

// Found live (Binance spot, supports_replace = false): 0.00059 BTC, a resting ask of 0.0005. A
// requote cancels the ask and sends its New once the cancel's ack has released the hold; the
// balance check sees the old order's hold gone and passes. No BalanceShort.
TEST_CASE("core.balance: a requote on a balance-limited side waits for the cancel's ack") {
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  r.balance(report(kSpotVenue, "BTC", "0.00059", "0", 100));
  REQUIRE(r.engine->set_quotes(kSpot, ask("50100", "0.0005")));
  REQUIRE(r.transport.news().size() == 1);
  const ClientOrderId first = r.transport.news()[0]->cl_ord_id;
  r.ack(kSpot, first, 110);
  r.balance(report(kSpotVenue, "BTC", "0.00009", "0.0005", 110));
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.00009"));

  // The price moves: the cancel goes now, the New waits for its ack.
  r.clock.set(r.clock.now() + milliseconds(100));
  REQUIRE(r.engine->set_quotes(kSpot, ask("50200", "0.0005")));
  CHECK(cancels(r.transport) == 1);
  CHECK(r.transport.news().size() == 1);
  r.cancel_ack(kSpot, first, 120);
  const auto sent = news_after(r.transport, 1);
  REQUIRE(sent.size() == 1);
  CHECK(sent[0]->price == px("50200"));
  CHECK(sent[0]->qty == qt("0.0005"));
  CHECK(r.engine->stats().risk_rejects_by_reason[RejectReason::BalanceShort] == 0);
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.00009"));
  CHECK(r.bal(kSpotVenue, "BTC").locked == nt("0.0005"));
  // The cancel's report, then the New's ack and report: the estimate stays where the venue is.
  r.balance(report(kSpotVenue, "BTC", "0.00059", "0", 120));
  r.ack(kSpot, sent[0]->cl_ord_id, 121);
  r.balance(report(kSpotVenue, "BTC", "0.00009", "0.0005", 121));
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.00009"));
  CHECK(r.bal(kSpotVenue, "BTC").locked == nt("0.0005"));
}

// The incident's cause: the venue's report of the account came before the order's ack. An ack
// stamped with the venue's time of the placement says the report had the order, and the estimate
// gives the second hold back; the next requote then fits. Unstamped (Binance's WS API acks before
// the fix), the order stayed held twice until the next report, and the New after the cancel was
// refused.
TEST_CASE("core.balance: a report before the ack, then a requote: a stamped ack keeps it right") {
  for (const bool stamped : {true, false}) {
    CAPTURE(stamped);
    Rig r;
    r.balance(report(kSpotVenue, "BTC", "0.00059", "0", 100));
    REQUIRE(r.engine->set_quotes(kSpot, ask("50100", "0.0005")));
    const ClientOrderId first = r.transport.news().at(0)->cl_ord_id;
    r.balance(report(kSpotVenue, "BTC", "0.00009", "0.0005", 110));  // has the order
    r.ack(kSpot, first, stamped ? 110 : 0);
    CHECK(r.bal(kSpotVenue, "BTC").locked == (stamped ? nt("0.0005") : nt("0.001")));
    r.clock.set(r.clock.now() + milliseconds(100));
    REQUIRE(r.engine->set_quotes(kSpot, ask("50200", "0.0005")));
    r.cancel_ack(kSpot, first, 120);
    CHECK(news_after(r.transport, 1).size() == (stamped ? 1U : 0U));
    CHECK(r.engine->quote_manager().stats().kept_balance == (stamped ? 0U : 1U));
    CHECK(r.engine->stats().risk_rejects_by_reason[RejectReason::BalanceShort] == 0);
  }
}

// The cancel lost the race: the ask filled. The New recorded for after the cancel was decided
// against BTC the fill took, so it is withheld (not a risk reject) and the strategy's next quotes
// decide; the cancel's reject changes nothing. With BTC to spare it goes out.
TEST_CASE("core.balance: a requote whose old order filled instead re-checks the balance") {
  for (const char* btc : {"0.00059", "0.002"}) {
    CAPTURE(btc);
    Rig r;
    r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
    r.balance(report(kSpotVenue, "BTC", btc, "0", 100));
    REQUIRE(r.engine->set_quotes(kSpot, ask("50100", "0.0005")));
    const ClientOrderId first = r.transport.news().at(0)->cl_ord_id;
    r.ack(kSpot, first, 110);
    r.clock.set(r.clock.now() + milliseconds(100));
    REQUIRE(r.engine->set_quotes(kSpot, ask("50200", "0.0005")));
    REQUIRE(cancels(r.transport) == 1);
    r.fill(kSpot, first, Side::Sell, "50100", "0.0005", "0.0005", "0", "0", FeeAsset::Quote, 115);
    OrderCancelRejectMsg rej{};
    init_header(rej, EventType::OrderCancelReject, kSpot, kSpotVenue);
    rej.cl_ord_id = first;
    rej.reason = RejectReason::VenueUnknownOrder;
    r.push(rej);
    const bool fits = std::string_view(btc) == "0.002";
    const auto sent = news_after(r.transport, 1);
    CHECK(sent.size() == (fits ? 1U : 0U));
    if (fits && !sent.empty()) CHECK(sent[0]->price == px("50200"));
    CHECK(r.engine->quote_manager().stats().kept_balance == (fits ? 0U : 1U));
    CHECK(r.engine->runner_stats().balance_withheld == (fits ? 0U : 1U));  // status, metrics
    CHECK(r.engine->stats().risk_rejects_by_reason[RejectReason::BalanceShort] == 0);
    CHECK(r.bal(kSpotVenue, "BTC").free == (fits ? nt("0.001") : nt("0.00009")));
  }
}

// Binance answers a cancel with the order's cumulative quantity, and the trade that made it can
// reach the engine just after (another connection): the cum_qty is booked as a synthetic fill
// first, and the execution then names it. The assets move once, at the execution's price and fee,
// like the position; counting the execution again over-stated the base until the next report.
TEST_CASE("core.balance: an execution that names a synthetic fill moves the assets once") {
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  r.balance(report(kSpotVenue, "BTC", "0", "0", 100));
  auto b1 = r.send(kSpot, Side::Buy, "50000", "0.01");
  REQUIRE(b1.has_value());
  r.ack(kSpot, *b1, 110);
  REQUIRE(r.engine->cancel_order(*b1).has_value());
  r.cancel_ack(kSpot, *b1, 121, "0.004");
  CHECK(r.engine->stats().synthetic_fills == 1);
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.004"));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("800"));  // at the order's price, no fee
  r.fill(kSpot, *b1, Side::Buy, "49990", "0.004", "0.004", "0", "0.02", FeeAsset::Quote, 120);
  CHECK(r.engine->stats().corrected_fills == 1);
  CHECK(r.engine->position(kSpot).qty == qt("0.004"));
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.004"));
  const Balance usdt = r.bal(kSpotVenue, "USDT");
  CHECK(usdt.locked.is_zero());
  CHECK(usdt.total == nt("800.02"));  // 1000 - 199.96 - 0.02
  CHECK(usdt.free == nt("800.02"));
}

// The same over a longer user-stream outage: 80 orders end on cancel acks that report a partial
// fill the stream never delivered, and the replay at the reconnect names all 80 executions. The OMS
// used to remember only the last 64 estimates, so the replay booked the first 16 again: the
// position, the base asset and the realized PnL counted 0.0016 BTC that was never bought.
TEST_CASE("core.balance: an execution replay after a long outage books each estimate once") {
  constexpr int kOrders = 80;
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  r.balance(report(kSpotVenue, "BTC", "0", "0", 100));
  std::vector<ClientOrderId> ids;
  for (int i = 0; i < kOrders; ++i) {
    auto id = r.send(kSpot, Side::Buy, "50000", "0.0002");
    REQUIRE(id.has_value());
    r.ack(kSpot, *id, 110);
    REQUIRE(r.engine->cancel_order(*id).has_value());
    r.cancel_ack(kSpot, *id, 120, "0.0001");
    ids.push_back(*id);
  }
  CHECK(r.engine->stats().synthetic_fills == kOrders);
  CHECK(r.engine->position(kSpot).qty == qt("0.008"));
  CHECK(r.engine->runner_stats().estimated_fills == kOrders);  // status, metrics
  CHECK(r.engine->runner_stats().estimates_pending == kOrders);
  for (int i = 0; i < kOrders; ++i) {
    OrderFillMsg m{};
    init_header(m, EventType::OrderFill, kSpot, kSpotVenue);
    m.cl_ord_id = ids[static_cast<std::size_t>(i)];
    m.side = Side::Buy;
    m.price = px("49990");
    m.qty = qt("0.0001");
    m.fee = nt("0.001");
    m.fee_asset = FeeAsset::Quote;
    m.exec_id.assign("t" + std::to_string(i));
    m.flags = OrderFillMsg::kReplayed;
    m.hdr.exch_ts = Timestamp{115'000'000};
    r.push(m);
  }
  CHECK(r.engine->stats().replayed_fills == kOrders);
  CHECK(r.engine->stats().corrected_fills == kOrders);
  CHECK(r.engine->oms().stats().synthetic_forgotten == 0);
  CHECK(r.engine->position(kSpot).qty == qt("0.008"));
  CHECK(r.engine->position(kSpot).fees == nt("0.08"));
  CHECK(r.engine->position(kSpot).realized == nt("0.08"));  // each bought 10 below its estimate
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.008"));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("600.0"));  // 1000 - 80 * (4.999 + 0.001)
  CHECK(r.engine->runner_stats().estimates_pending == 0);
  CHECK(r.engine->runner_stats().estimates_forgotten == 0);
}

// Where the OMS still loses an estimate - its order's terminal record ages out, kRecentlyTerminal
// ended orders later, with no execution having named it - the engine says so: a WARN, and the
// counter the status file and the metrics export show.
TEST_CASE("core.balance: an estimate whose order the OMS forgets is counted") {
  Rig r;
  auto id = r.send(kSpot, Side::Buy, "50000", "0.0002");
  REQUIRE(id.has_value());
  r.ack(kSpot, *id, 110);
  REQUIRE(r.engine->cancel_order(*id).has_value());
  r.cancel_ack(kSpot, *id, 120, "0.0001");
  CHECK(r.engine->runner_stats().estimates_pending == 1);
  for (std::size_t i = 0; i < kRecentlyTerminal; ++i) {
    auto other = r.send(kSpot, Side::Buy, "49000", "0.0001");
    REQUIRE(other.has_value());
    OrderRejectMsg m{};
    init_header(m, EventType::OrderReject, kSpot, kSpotVenue);
    m.cl_ord_id = *other;
    m.reason = RejectReason::VenueReject;
    r.push(m);
  }
  const RunnerStats rs = r.engine->runner_stats();
  CHECK(rs.estimated_fills == 1);
  CHECK(rs.estimates_pending == 0);
  CHECK(rs.estimates_forgotten == 1);
  CHECK(r.engine->position(kSpot).qty == qt("0.0001"));  // the estimate itself stays booked
}

// Found live (Binance spot, account pool): the WS API acks an order 1-5 ms before the user stream
// pushes the account, so a push the venue made before the order (after the cancel of the one it
// replaces) can come after its ack. The push replaced the estimate and dropped the new order's
// hold: the strategy saw the base free twice and its next sell was refused (-2010). The ack,
// stamped after the push, keeps its hold on top of it until a push at or after the ack.
TEST_CASE("core.balance: a report older than an order's ack does not drop its hold") {
  Rig r;
  r.balance(report(kSpotVenue, "BTC", "0.0049", "0", 100));
  auto a = r.send(kSpot, Side::Sell, "51000", "0.0049");
  REQUIRE(a.has_value());
  r.ack(kSpot, *a, 101);
  r.balance(report(kSpotVenue, "BTC", "0", "0.0049", 101));
  REQUIRE(r.engine->cancel_order(*a).has_value());
  r.cancel_ack(kSpot, *a, 110);
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.0049"));
  auto b = r.send(kSpot, Side::Sell, "51100", "0.0049");
  REQUIRE(b.has_value());
  r.ack(kSpot, *b, 112);
  // The push of the cancel (venue time 111), after B's ack.
  r.balance(report(kSpotVenue, "BTC", "0.0049", "0", 111));
  CHECK(r.bal(kSpotVenue, "BTC").free.is_zero());
  CHECK(r.bal(kSpotVenue, "BTC").locked == nt("0.0049"));
  CHECK(r.engine->context().balance_room(kSpot, Side::Sell, px("51200")).is_zero());
  // B's own push covers it: as reported, held once.
  r.balance(report(kSpotVenue, "BTC", "0", "0.0049", 112));
  CHECK(r.bal(kSpotVenue, "BTC").free.is_zero());
  CHECK(r.bal(kSpotVenue, "BTC").locked == nt("0.0049"));
  r.balance(report(kSpotVenue, "BTC", "0", "0.0049", 113));
  CHECK(r.bal(kSpotVenue, "BTC").locked == nt("0.0049"));
}

// The same race on a cancel: the venue's push from before the cancel still holds the order.
TEST_CASE("core.balance: a report older than a cancel's ack does not hold the order again") {
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  auto a = r.send(kSpot, Side::Buy, "50000", "0.01");  // holds 500.5
  REQUIRE(a.has_value());
  r.ack(kSpot, *a, 101);
  r.balance(report(kSpotVenue, "USDT", "499.5", "500.5", 101));
  REQUIRE(r.engine->cancel_order(*a).has_value());
  r.cancel_ack(kSpot, *a, 110);
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("1000"));
  r.balance(report(kSpotVenue, "USDT", "499.5", "500.5", 105));  // made before the cancel
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("1000"));
  CHECK(r.bal(kSpotVenue, "USDT").locked.is_zero());
  CHECK(r.bal(kSpotVenue, "USDT").total == nt("1000"));
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 110));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("1000"));
  CHECK(r.bal(kSpotVenue, "USDT").locked.is_zero());
}

// In order (each push after the event it reports), the pushes replace the estimate as before:
// nothing is counted twice.
TEST_CASE("core.balance: reports in order of the acks they follow replace the estimate") {
  Rig r;
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  r.balance(report(kSpotVenue, "BTC", "0", "0", 100));
  auto a = r.send(kSpot, Side::Buy, "50000", "0.01");
  REQUIRE(a.has_value());
  r.ack(kSpot, *a, 110);
  r.balance(report(kSpotVenue, "USDT", "499.5", "500.5", 110));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("499.5"));
  CHECK(r.bal(kSpotVenue, "USDT").locked == nt("500.5"));
  r.fill(kSpot, *a, Side::Buy, "50000", "0.004", "0.004", "0.006", "0.2", FeeAsset::Quote, 115);
  r.balance(report(kSpotVenue, "BTC", "0.004", "0", 115));
  r.balance(report(kSpotVenue, "USDT", "499.5", "300.3", 115));
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.004"));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("499.5"));
  CHECK(r.bal(kSpotVenue, "USDT").locked == nt("300.3"));
  REQUIRE(r.engine->cancel_order(*a).has_value());
  r.cancel_ack(kSpot, *a, 120, "0.004");
  r.balance(report(kSpotVenue, "USDT", "799.8", "0", 120));
  CHECK(r.bal(kSpotVenue, "USDT").free == nt("799.8"));
  CHECK(r.bal(kSpotVenue, "USDT").locked.is_zero());
  CHECK(r.bal(kSpotVenue, "BTC").free == nt("0.004"));
}

// Each account of a pool has its own rows: a late report of one account brings back only that
// account's stamped moves.
TEST_CASE("core.balance: the accounts of a pool keep their late moves apart") {
  const InstrumentTable t = make_table();
  constexpr VenueId kMember{2};
  PoolPlan plan;
  REQUIRE(plan.add(kMember, kSpotVenue));
  BalanceBook b;
  b.build(t, FeeTable::from_bps(2, 10), {}, &plan);
  const Instrument& inst = t.get(kSpot);
  const std::int64_t h = b.hold(kSpot, inst, Side::Sell, px("51000"), qt("0.005"), false);
  REQUIRE(h == qt("0.005").raw);
  // Primary: an acknowledged sell, then its cancel (110). Member: a new sell acknowledged at 110.
  b.on_report(report(kSpotVenue, "BTC", "0.005", "0.005", 100));
  b.on_report(report(kMember, "BTC", "0.01", "0", 100));
  b.move_hold(kSpot, Side::Sell, h, 0, Timestamp{110'000'000}, false, kSpotVenue);
  b.move_hold(kSpot, Side::Sell, 0, h, Timestamp{}, true, kMember);
  b.acknowledge(kSpot, Side::Sell, h, Timestamp{110'000'000}, kMember);
  CHECK(b.balance(kSpotVenue, "BTC").free == nt("0.01"));
  CHECK(b.balance(kMember, "BTC").free == nt("0.005"));
  // Both accounts' pushes from 105 come late.
  b.on_report(report(kSpotVenue, "BTC", "0.005", "0.005", 105));
  b.on_report(report(kMember, "BTC", "0.01", "0", 105));
  CHECK(b.balance(kSpotVenue, "BTC").free == nt("0.01"));
  CHECK(b.balance(kSpotVenue, "BTC").locked.is_zero());
  CHECK(b.balance(kMember, "BTC").free == nt("0.005"));
  CHECK(b.balance(kMember, "BTC").locked == nt("0.005"));
  // The member's push at 110 covers its ack; the primary's late move stays until its own.
  b.on_report(report(kMember, "BTC", "0.005", "0.005", 110));
  CHECK(b.balance(kMember, "BTC").free == nt("0.005"));
  b.on_report(report(kSpotVenue, "BTC", "0.005", "0.005", 106));
  CHECK(b.balance(kSpotVenue, "BTC").free == nt("0.01"));
  b.on_report(report(kSpotVenue, "BTC", "0.01", "0", 110));
  CHECK(b.balance(kSpotVenue, "BTC").free == nt("0.01"));
  CHECK(b.balance(kSpotVenue, "BTC").locked.is_zero());
}

TEST_CASE("core.balance: a unified account's venues keep one row per asset") {
  const InstrumentTable t = make_table();
  CollateralPlan col;
  REQUIRE(col.share(kPerpVenue, kSpotVenue));
  BalanceBook b;
  b.build(t, FeeTable::from_bps(0, 10), {}, nullptr, &col);
  // BTC, USDT, ETH and the account row, all under the spot venue: the perpetual's USDT is the
  // spot venue's.
  CHECK(b.size() == 4);
  CHECK(b.on_report(report(kPerpVenue, "USDT", "1000", "0", 5)));
  CHECK(b.balance(kSpotVenue, "USDT").free == nt("1000"));
  CHECK(b.balance(kPerpVenue, "USDT").free == nt("1000"));
  CHECK(b.row(1).venue == kSpotVenue);
  // A snapshot of the spot venue clears what it reports, not what only the perpetual's venue does.
  REQUIRE(b.on_report(report(kPerpVenue, "USD", "20000", "0", 6, BalanceMsg::kAccount)));
  b.on_report(report(kSpotVenue, "BTC", "0.5", "0", 9, BalanceMsg::kSnapshot));
  b.on_report(
      report(kSpotVenue, "", "0", "0", 9, BalanceMsg::kSnapshot | BalanceMsg::kSnapshotEnd));
  CHECK(b.balance(kSpotVenue, "BTC").free == nt("0.5"));
  CHECK(b.balance(kSpotVenue, "USDT").free == nt("1000"));
  CHECK(b.margin(kSpotVenue).available == nt("20000"));
  CHECK(b.balance(kSpotVenue, "ETH").known);  // never reported, a spot instrument's: nothing
  CHECK(b.balance(kSpotVenue, "ETH").free.is_zero());
  // Once the spot venue reports USDT, its snapshot that leaves USDT out clears it.
  b.on_report(report(kSpotVenue, "USDT", "900", "0", 10));
  b.on_report(report(kSpotVenue, "BTC", "0.5", "0", 11, BalanceMsg::kSnapshot));
  b.on_report(
      report(kSpotVenue, "", "0", "0", 11, BalanceMsg::kSnapshot | BalanceMsg::kSnapshotEnd));
  CHECK(b.balance(kPerpVenue, "USDT").free.is_zero());
}

TEST_CASE("core.balance: a spot buy and a perpetual's margin draw on a unified account's USDT") {
  EngineConfig cfg = make_config();
  REQUIRE(cfg.collateral.share(kPerpVenue, kSpotVenue));
  Rig r(cfg);
  r.balance(report(kSpotVenue, "USDT", "1000", "0", 100));
  // 0.01 BTC at 50000: 500 and the 0.5 taker fee, out of the USDT the perpetual's margin uses.
  auto spot = r.send(kSpot, Side::Buy, "50000", "0.01");
  REQUIRE(spot.has_value());
  CHECK(r.engine->context().balance(kPerpVenue, "USDT").free == nt("499.5"));
  CHECK(r.engine->context().margin(kPerpVenue).available == nt("499.5"));
  // 0.1 at 50000 needs 500 of margin; 0.09 needs 450.
  CHECK(r.send(kPerp, Side::Buy, "50000", "0.1").error() == RejectReason::BalanceShort);
  auto perp = r.send(kPerp, Side::Buy, "50000", "0.09");
  REQUIRE(perp.has_value());
  CHECK(r.engine->context().balance(kSpotVenue, "USDT").free == nt("49.5"));
  // Spot is short of the rest now.
  CHECK(r.send(kSpot, Side::Buy, "50000", "0.001").error() == RejectReason::BalanceShort);
  // The spot order's end gives its hold back to both.
  r.ack(kSpot, *spot, 110);
  r.cancel_ack(kSpot, *spot, 120);
  CHECK(r.engine->context().margin(kPerpVenue).available == nt("550"));
}

TEST_CASE("core.balance: separate venues of one account keep their own rows") {
  const InstrumentTable t = make_table();
  BalanceBook b;
  b.build(t, FeeTable::from_bps(0, 10));
  CHECK(b.on_report(report(kPerpVenue, "USDT", "1000", "0", 5)));
  CHECK_FALSE(b.balance(kSpotVenue, "USDT").known);
}
