// Proves the hot paths do not allocate after construction/warm-up (5.2). This binary is the
// only one linking the counting operator new (tests/support/alloc_counter.cpp).
#include "alloc_counter.hpp"
#include "test_support.hpp"

#include "fastmm/core/book/l2_book.hpp"
#include "fastmm/core/book/l3_book.hpp"
#include "fastmm/core/engine.hpp"
#include "fastmm/core/journal.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/oms.hpp"
#include "fastmm/core/own_quantity.hpp"
#include "fastmm/core/quote_manager.hpp"
#include "fastmm/core/risk.hpp"
#include "fastmm/strategies/basic_mm.hpp"
#include "fastmm/strategies/param_publisher.hpp"
#include "fastmm/strategies/state_codec.hpp"

#include <array>
#include <charconv>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

using namespace fastmm;
using fastmm::test::NoAllocScope;

namespace {
template <class T>
void benchmark_sink(const T& v) {
  asm volatile("" : : "g"(&v) : "memory");
}
Price px(const char* s) {
  return Price::from_decimal(s).value();
}
Qty qt(const char* s) {
  return Qty::from_decimal(s).value();
}
Instrument make_inst() {
  Instrument i{};
  i.id = InstrumentId{0};
  i.symbol = "BTCUSDT";
  i.flags = Instrument::kEnabled;
  i.tick = px("0.01");
  i.lot = qt("0.001");
  i.min_qty = qt("0.001");
  i.min_notional = Notional::from_decimal("0.5").value();
  return i;
}

struct NullTransport {
  std::size_t sent = 0;
  bool send(const EventHeader&) noexcept {
    ++sent;
    return true;
  }
  std::size_t send(std::span<const EventHeader* const> b) noexcept {
    sent += b.size();
    return b.size();
  }
  bool supports_replace(VenueId) const noexcept { return false; }
};
}  // namespace

TEST_CASE("hotpath.noalloc: L2 apply_level / apply_delta") {
  auto book = std::make_unique<L2Book<256>>();
  std::vector<std::byte> buf(BookDeltaMsg::size_for(20, 20));
  auto* d = reinterpret_cast<BookDeltaMsg*>(buf.data());
  init_header(*d,
              EventType::BookDelta,
              InstrumentId{0},
              VenueId{0},
              static_cast<std::uint32_t>(buf.size()));
  d->bid_count = d->ask_count = 20;
  for (std::uint32_t i = 0; i < 20; ++i) {
    d->levels()[i] = Level{Price::from_raw(px("100").raw - i * px("0.01").raw), qt("1")};
    d->levels()[20 + i] = Level{Price::from_raw(px("100.01").raw + i * px("0.01").raw), qt("1")};
  }
  {
    NoAllocScope guard(true);
    book->apply_delta(*d);
    for (int i = 0; i < 1000; ++i) book->apply_level(Side::Buy, px("99.995"), Qty::from_int(i % 3));
    benchmark_sink(book->price_for_qty(Side::Buy, qt("5")));
  }
}

TEST_CASE("hotpath.noalloc: L3 add/execute/cancel/replace") {
  auto book = std::make_unique<L3Book>(
      px("0.01"), L3BookConfig{.price_window_ticks = 1U << 12, .max_orders = 1U << 12});
  {
    NoAllocScope guard(true);
    for (std::uint64_t i = 1; i <= 1000; ++i)
      book->add(i, (i & 1) ? Side::Buy : Side::Sell, px((i & 1) ? "100" : "101"), qt("1"));
    for (std::uint64_t i = 1; i <= 500; ++i) book->execute(i, qt("1"));
    for (std::uint64_t i = 501; i <= 800; ++i) book->cancel(i);
    for (std::uint64_t i = 801; i <= 1000; ++i) book->replace(i, i + 10000, px("102"), qt("2"));
    benchmark_sink(book->best_bid());
    // Overflow levels, a touch that jumps out of the window and trades there (recentres), and
    // clear().
    for (std::uint64_t i = 1; i <= 200; ++i) {
      book->add(20000 + i, Side::Buy, px(i % 2 == 0 ? "1" : "500"), qt("1"));
      book->cancel(20000 + i);
    }
    book->add(30000, Side::Sell, px("90"), qt("1"));
    book->clear();
    book->add(30001, Side::Buy, px("7"), qt("1"));
    for (std::uint64_t i = 1; i <= 10; ++i) book->add(30001 + i, Side::Buy, px("500"), qt("1"));
    benchmark_sink(book->best_bid());
  }
  CHECK(book->recentre_count() > 0);
}

TEST_CASE("hotpath.noalloc: risk check, OMS lifecycle, quote manager, journal, log") {
  const Instrument inst = make_inst();
  RiskLimits l;
  l.max_order_qty = qt("10");
  l.max_position = qt("100");
  l.max_open_orders = 64;
  l.price_collar_bps = 100;
  l.stale_md = seconds(1);
  l.orders_per_sec = 1'000'000;
  const Timestamp now{seconds(1).ns};
  auto risk = std::make_unique<RiskEngine>(l, now);
  risk->on_book(inst.id, px("100"), now);
  auto oms = std::make_unique<Oms>();
  oms->warm_up();
  QuoteParams qp;
  qp.min_requote_interval = Duration{};
  auto qm = std::make_unique<QuoteManager>(qp);
  MsgRing ring(1 << 20);
  JournalWriter journal(&ring);
  Logger::instance().set_level(LogLevel::Info);
  Logger::instance().attach_current_thread();
  Position pos{};
  {
    NoAllocScope guard(true);
    // risk
    OrderIntent oi{inst.id, VenueId{0}, Side::Buy, OrderType::Limit, px("99.5"), qt("0.01")};
    RiskInputs in{now, &pos, Notional{}, Notional{}, Qty{}, 0, Price{}};
    CHECK(risk->check_new(oi, inst, in) == RejectReason::None);
    // OMS submit -> ack -> partial fill -> cancel -> cancel ack
    NewOrderRequest r{};
    r.instrument = inst.id;
    r.side = Side::Buy;
    r.price = px("99.5");
    r.qty = qt("0.01");
    const ClientOrderId id = oms->next_cl_ord_id();
    auto h = oms->submit(r, id, now);
    CHECK(h);
    OrderAckMsg a{};
    init_header(a, EventType::OrderAck);
    a.cl_ord_id = id;
    a.venue_order_id = "V1";
    CHECK(oms->on_ack(a).changed);
    OrderFillMsg f{};
    init_header(f, EventType::OrderFill);
    f.cl_ord_id = id;
    f.qty = qt("0.004");
    f.cum_qty = qt("0.004");
    f.exec_id = "e1";
    CHECK(oms->on_fill(f).changed);
    CHECK(oms->request_cancel(*h));
    OrderCancelAckMsg c{};
    init_header(c, EventType::OrderCancelAck);
    c.cl_ord_id = id;
    CHECK(oms->on_cancel_ack(c).terminal);
    // quote manager reconcile with a placer that submits to the OMS
    DesiredQuotes dq;
    dq.bids.push_back({px("99.9"), qt("0.01")});
    dq.asks.push_back({px("100.1"), qt("0.01")});
    auto place = [&](QuoteAction& act) noexcept {
      if (act.kind == QuoteActionKind::New) {
        NewOrderRequest nr{};
        nr.instrument = act.instrument;
        nr.side = act.side;
        nr.price = act.price;
        nr.qty = act.qty;
        nr.user_tag = QuoteManager::make_tag(act.side, act.level);
        act.cl_ord_id = oms->next_cl_ord_id();
        auto hh = oms->submit(nr, act.cl_ord_id, now);
        if (!hh) return false;
        act.handle = *hh;
        return true;
      }
      return oms->request_cancel(act.handle).has_value();
    };
    CHECK(qm->reconcile(inst, dq, *oms, now, place) == 2);
    CHECK(qm->reconcile(inst, dq, *oms, now, place) == 0);
    // journal enqueue
    CHECK(journal.record(a.hdr));
    CHECK(journal.record(f.hdr));
    // log emit (formatting happens on the sink thread, not here)
    FASTMM_LOG_INFO("noalloc {} {} {}", id.value, px("1.5"), Side::Buy);
    FASTMM_LOG_WARN("noalloc warn {}", std::string_view("sv"));
  }
  const std::byte* p = ring.try_peek();
  CHECK(p != nullptr);
}

// OwnQuantity follows every order event of a venue whose feed shows our orders. An instrument
// requoted for longer than the retention holds thousands of orders' quantity, the oldest forgotten
// as it goes, all without allocating.
TEST_CASE("hotpath.noalloc: OwnQuantity follows a busy instrument's orders") {
  auto own = std::make_unique<OwnQuantity>();
  own->warm_up();
  const Timestamp t0{seconds(1000).ns};
  const auto at = [&](std::uint64_t ms, std::int64_t us) {
    return t0 + Duration{(static_cast<std::int64_t>(ms) * 1'000'000) + (us * 1'000)};
  };
  Qty shown;
  {
    NoAllocScope guard(true);
    for (std::uint64_t i = 1; i <= 12'000; ++i) {
      const Side side = (i % 2) == 0 ? Side::Buy : Side::Sell;
      const Price price = px(side == Side::Buy ? "99.90" : "100.10");
      OutNewOrderMsg n{};
      init_header(n, EventType::OutNewOrder, InstrumentId{0}, VenueId{0});
      n.cl_ord_id = ClientOrderId{i};
      n.side = side;
      n.price = price;
      n.qty = qt("0.01");
      n.type = OrderType::Limit;
      n.tif = TimeInForce::Gtc;
      own->on_outbound(n.hdr);
      OrderAckMsg a{};
      init_header(a, EventType::OrderAck, InstrumentId{0}, VenueId{0});
      a.cl_ord_id = n.cl_ord_id;
      a.hdr.exch_ts = a.hdr.recv_ts = at(i, 0);
      own->on_inbound(a.hdr);
      OrderFillMsg f{};
      init_header(f, EventType::OrderFill, InstrumentId{0}, VenueId{0});
      f.cl_ord_id = n.cl_ord_id;
      std::array<char, 24> id{};
      const auto [end, ec] = std::to_chars(id.data(), id.data() + id.size(), i);
      f.exec_id.assign(std::string_view(id.data(), static_cast<std::size_t>(end - id.data())));
      f.qty = qt("0.004");
      f.cum_qty = qt("0.004");
      f.leaves_qty = qt("0.006");
      f.hdr.exch_ts = f.hdr.recv_ts = at(i, 200);
      own->on_inbound(f.hdr);
      OrderCancelAckMsg c{};
      init_header(c, EventType::OrderCancelAck, InstrumentId{0}, VenueId{0});
      c.cl_ord_id = n.cl_ord_id;
      c.hdr.exch_ts = c.hdr.recv_ts = at(i, 1'500);  // rests past the next order's ack
      own->on_inbound(c.hdr);
      shown = own->own_at(InstrumentId{0}, side, price, at(i, 300));
    }
  }
  CHECK(shown == qt("0.006"));
  CHECK(own->own_at(InstrumentId{0}, Side::Buy, px("99.90"), at(11'998, 100)) == qt("0.01"));
  CHECK(own->own_at(InstrumentId{0}, Side::Buy, px("99.90"), at(1'000, 100)).is_zero());
}

// A transport whose venue's feed shows our orders and that acknowledges each order and cancel it
// is sent, once the test hands them back (respond()).
struct EchoTransport {
  static constexpr std::size_t kMax = 32;
  std::array<std::array<std::byte, 256>, kMax> out{};
  std::size_t n = 0;
  std::size_t sent = 0;
  bool send(const EventHeader& m) noexcept {
    if (n < kMax && m.len <= out[n].size()) std::memcpy(out[n++].data(), &m, m.len);
    ++sent;
    return true;
  }
  std::size_t send(std::span<const EventHeader* const> b) noexcept {
    for (const EventHeader* m : b) static_cast<void>(send(*m));
    return b.size();
  }
  bool supports_replace(VenueId) const noexcept { return false; }
  bool own_in_feed(VenueId) const noexcept { return true; }
  // Acks for what was sent, at venue time `t`, into `feed`.
  void respond(InlineFeed& feed, Timestamp t) noexcept {
    for (std::size_t i = 0; i < n; ++i) {
      const auto* h = reinterpret_cast<const EventHeader*>(out[i].data());
      if (h->type == EventType::OutNewOrder) {
        OrderAckMsg a{};
        init_header(a, EventType::OrderAck, h->instrument, h->venue);
        a.cl_ord_id = reinterpret_cast<const OutNewOrderMsg*>(h)->cl_ord_id;
        a.venue_order_id = "1";
        a.hdr.exch_ts = a.hdr.recv_ts = t;
        static_cast<void>(feed.push(a.hdr));
      } else if (h->type == EventType::OutCancel) {
        OrderCancelAckMsg c{};
        init_header(c, EventType::OrderCancelAck, h->instrument, h->venue);
        c.cl_ord_id = reinterpret_cast<const OutCancelMsg*>(h)->cl_ord_id;
        c.hdr.exch_ts = c.hdr.recv_ts = t;
        static_cast<void>(feed.push(c.hdr));
      }
    }
    n = 0;
  }
};

// The order path of a live venue: every requote's cancels and new orders acknowledged, the engine
// following our quantity in the venue's feed (OwnQuantity) for hundreds of orders.
TEST_CASE("hotpath.noalloc: engine requotes on a venue whose feed shows our orders") {
  InstrumentTable table;
  Instrument inst = make_inst();
  inst.venue = VenueId{0};
  REQUIRE(table.add(inst));
  SimClock clock{Timestamp{seconds(1000).ns}};
  EchoTransport transport;
  InlineFeed feed{1 << 20};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_position = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.risk.orders_per_sec = 1'000'000;
  cfg.quotes.min_requote_interval = Duration{};
  using E = Engine<BasicMM, SimClock, EchoTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy);
  engine->warm_up();
  engine->start();
  REQUIRE(engine->own_quantity() != nullptr);
  // A snapshot each time: the touch moves without the book crossing.
  auto push_book = [&](const char* bid, const char* ask) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(
        *d, EventType::BookSnapshot, InstrumentId{0}, VenueId{0}, BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.exch_ts = d->hdr.recv_ts = clock.now();
    d->bid_count = d->ask_count = 1;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  push_book("100.00", "100.02");
  while (engine->step() > 0) {
  }
  {
    NoAllocScope guard(true);
    for (int round = 0; round < 400; ++round) {
      clock.advance(milliseconds(1));
      push_book(round % 2 == 0 ? "100.10" : "100.00", round % 2 == 0 ? "100.12" : "100.02");
      while (engine->step() > 0) {
      }
      // The cancels' acks send the new orders; their acks leave both quotes working.
      for (int pass = 0; pass < 3 && transport.n > 0; ++pass) {
        transport.respond(feed, clock.now());
        while (engine->step() > 0) {
        }
      }
    }
  }
  CHECK(transport.sent > 1'000);
  CHECK(engine->stats().risk_rejects == 0);
  CHECK(engine->oms().open_count() == 2);
}

TEST_CASE("hotpath.noalloc: engine step on BookDelta with BasicMM") {
  InstrumentTable table;
  REQUIRE(table.add(make_inst()));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 20};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_position = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.quotes.min_requote_interval = Duration{};
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  auto push_book = [&](const char* bid, const char* ask, std::uint64_t seq, bool snap) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d,
                snap ? EventType::BookSnapshot : EventType::BookDelta,
                InstrumentId{0},
                VenueId{0},
                BookDeltaMsg::size_for(1, 1));
    if (snap) d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->hdr.t0_cycles = clock.cycles();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  push_book("100.00", "100.02", 1, true);
  push_book("100.10", "100.12", 2, false);
  push_book("100.20", "100.22", 3, false);
  {
    NoAllocScope guard(true);
    std::size_t n = 0;
    while (engine->step() > 0) ++n;
    clock.advance(seconds(2));  // fire the stale timer
    engine->step();
    CHECK(n > 0);
  }
  CHECK(engine->stats().book_updates == 3);
  CHECK(transport.sent >= 2);
  CHECK(engine->stats().timers_fired >= 1);
}

// The tables are sized at start-up: a session past the 256 instruments of earlier builds, with more
// order slots than the 4096 default, quotes its last instrument and cancels everything without
// allocating.
TEST_CASE("hotpath.noalloc: engine with 600 instruments and 8192 order slots") {
  const ScopedInstrumentCapacity restore(max_instruments());
  InstrumentTable table;
  for (int k = 0; k < 600; ++k) {
    Instrument i = make_inst();
    i.symbol = ("S" + std::to_string(k)).c_str();
    REQUIRE(table.add(i));
  }
  REQUIRE(max_instruments() >= 600);
  const InstrumentId last{599};
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 20};
  BasicMM strategy;  // after the table: its per-instrument state is sized to it
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_position = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.quotes.min_requote_interval = Duration{};
  cfg.order_slots = 8192;
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  CHECK(engine->oms().order_slots() == 8192);
  engine->warm_up();
  engine->start();
  auto push_book = [&](const char* bid, const char* ask, std::uint64_t seq, bool snap) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d,
                snap ? EventType::BookSnapshot : EventType::BookDelta,
                last,
                VenueId{0},
                BookDeltaMsg::size_for(1, 1));
    if (snap) d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->hdr.t0_cycles = clock.cycles();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  push_book("100.00", "100.02", 1, true);
  push_book("100.10", "100.12", 2, false);
  {
    NoAllocScope guard(true);
    while (engine->step() > 0) {
    }
    CHECK(engine->oms().open_qty(last, Side::Buy) > Qty{});
    engine->mass_cancel();
  }
  CHECK(engine->stats().book_updates == 2);
  CHECK(engine->stats().orders_sent >= 2);
  CHECK(transport.sent >= 2);  // the quotes (unacked: their cancels wait for the acks)
}

// [risk.underlying]: the check gathers positions and open orders over the underlying's instruments
// (one of them inverse, at its mark) on every order, without allocating.
TEST_CASE("hotpath.noalloc: engine step with a net limit per underlying") {
  InstrumentTable table;
  Instrument btc = make_inst();
  btc.base = "BTC";
  REQUIRE(table.add(btc));
  Instrument inv = make_inst();
  inv.symbol = "BTCUSD";
  inv.base = "BTC";
  inv.flags = Instrument::kInverse;  // not quoted: it counts towards BTC all the same
  inv.lot = qt("1");
  inv.min_qty = qt("1");
  inv.min_notional = Notional{};
  inv.contract_multiplier = qt("100");
  REQUIRE(table.add(inv));
  UnderlyingSpec spec;
  spec.max_net["BTC"] = "1";
  auto plan = build_factor_plan(table, FactorsSpec{}, spec);
  REQUIRE(plan.has_value());
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 20};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.quotes.min_requote_interval = Duration{};
  cfg.factors = *plan;
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  auto push_book = [&](InstrumentId id, const char* bid, const char* ask, std::uint64_t seq) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d, EventType::BookSnapshot, id, VenueId{0}, BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->hdr.t0_cycles = clock.cycles();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  push_book(InstrumentId{1}, "100.00", "100.02", 1);
  push_book(InstrumentId{0}, "100.00", "100.02", 1);
  push_book(InstrumentId{0}, "100.10", "100.12", 2);
  push_book(InstrumentId{1}, "100.10", "100.12", 2);
  {
    NoAllocScope guard(true);
    std::size_t n = 0;
    while (engine->step() > 0) ++n;
    CHECK(n > 0);
  }
  CHECK(engine->risk().factors_on());
  CHECK(engine->stats().orders_sent >= 2);
  CHECK(engine->stats().risk_rejects == 0);
}

// Balances: the venue's reports (a snapshot and single updates), the holds BasicMM's quotes take,
// fills moving the assets and the balance check on every order, without allocating.
TEST_CASE("hotpath.noalloc: engine step with balances, holds and the balance check") {
  InstrumentTable table;
  Instrument btc = make_inst();
  btc.base = "BTC";
  btc.quote = "USDT";
  REQUIRE(table.add(btc));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 20};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure({{"half_spread_bps", "10"},
                                    {"quote_qty", "0.01"},
                                    {"max_inventory", "0.05"},
                                    {"levels", "2"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.quotes.min_requote_interval = Duration{};
  cfg.fees = FeeTable::from_bps(0, 10);
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  std::int64_t venue_ms = 1'789'000'000'000;
  auto push_balance = [&](const char* asset, const char* free, std::uint8_t flags) {
    BalanceMsg m{};
    init_header(m, EventType::Balance, InstrumentId::invalid(), VenueId{0});
    m.asset.assign(asset);
    m.free = Notional::from_decimal(free).value();
    m.total = m.free;
    m.equity = m.free;
    m.flags = flags;
    m.hdr.exch_ts = Timestamp{++venue_ms * 1'000'000};
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  auto push_book = [&](const char* bid, const char* ask, std::uint64_t seq) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d,
                seq == 1 ? EventType::BookSnapshot : EventType::BookDelta,
                InstrumentId{0},
                VenueId{0},
                BookDeltaMsg::size_for(1, 1));
    if (seq == 1) d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->hdr.t0_cycles = clock.cycles();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  auto push_fill = [&](std::uint64_t n) {
    OrderFillMsg f{};
    init_header(f, EventType::OrderFill, InstrumentId{0}, VenueId{0});
    f.cl_ord_id = ClientOrderId{0xBEEF};
    f.exec_id.assign("x");
    f.exec_id.push_back(static_cast<char>('a' + n % 26));
    f.side = n % 2 == 0 ? Side::Buy : Side::Sell;
    f.price = px("100.00");
    f.qty = qt("0.001");
    f.fee = Notional::from_decimal("0.0001").value();
    f.fee_asset = FeeAsset::Quote;
    f.hdr.exch_ts = Timestamp{++venue_ms * 1'000'000};
    f.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(f.hdr));
  };
  push_balance("USDT", "1.5", BalanceMsg::kSnapshot);
  push_balance("BTC", "0.015", BalanceMsg::kSnapshot | BalanceMsg::kSnapshotEnd);
  push_book("100.00", "100.02", 1);
  {
    NoAllocScope guard(true);
    std::size_t n = 0;
    while (engine->step() > 0) ++n;
    for (std::uint64_t i = 0; i < 20; ++i) {
      push_book(i % 2 == 0 ? "100.10" : "100.00", i % 2 == 0 ? "100.12" : "100.02", 2 + i);
      push_fill(i);
      push_balance(i % 2 == 0 ? "USDT" : "BTC", i % 2 == 0 ? "1.5" : "0.015", 0);
      while (engine->step() > 0) ++n;
    }
    CHECK(n > 0);
  }
  CHECK(engine->balances().live());
  CHECK(engine->balances().stats().reports == 22);
  CHECK(engine->stats().orders_sent >= 2);
  // 1.5 USDT covers one 0.01 bid, 0.015 BTC one 0.01 ask: the second levels are cut.
  CHECK(engine->stats().risk_rejects == 0);
}

namespace {
// BasicMM that requotes when its parameters change.
struct ParamsMM : BasicMM {
  int params_calls = 0;
  template <class Ctx>
  void on_params(Ctx& ctx) noexcept {
    ++params_calls;
    for (const Instrument& inst : ctx.instruments()) static_cast<void>(ctx.book(inst.id));
  }
};
}  // namespace

TEST_CASE(
    "hotpath.noalloc: engine applies ParamUpdates, runs on_params and the max_param_age timer") {
  InstrumentTable table;
  REQUIRE(table.add(make_inst()));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 20};
  ParamsMM strategy;
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_position = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.quotes.min_requote_interval = Duration{};
  cfg.max_param_age = milliseconds(100);
  using E = Engine<ParamsMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  const ParamPublisher pub(ParamSink{}, strategy.params());
  ParamUpdateMsg first{};
  ParamUpdateMsg second{};
  REQUIRE_FALSE(pub.build({{"half_spread_bps", "12"}}, ParamPublisher::kAllInstruments, first));
  REQUIRE_FALSE(pub.build(
      {{"half_spread_bps", "8"}, {"quote_qty", "0.02"}}, ParamPublisher::kAllInstruments, second));
  std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
  REQUIRE(p != nullptr);
  auto* d = reinterpret_cast<BookDeltaMsg*>(p);
  init_header(
      *d, EventType::BookSnapshot, InstrumentId{0}, VenueId{0}, BookDeltaMsg::size_for(1, 1));
  d->hdr.flags |= EventHeader::kSnapshot;
  d->hdr.recv_ts = clock.now();
  d->bid_count = d->ask_count = 1;
  d->levels()[0] = Level{px("100.00"), qt("5")};
  d->levels()[1] = Level{px("100.02"), qt("5")};
  feed.commit();
  bool pushed = true;
  {
    NoAllocScope guard(true);
    while (engine->step() > 0) {
    }
    pushed = pushed && feed.push(first.hdr);
    while (engine->step() > 0) {
    }
    clock.advance(milliseconds(150));  // the engine's max_param_age timer fires
    engine->step();
    pushed = pushed && feed.push(second.hdr);
    while (engine->step() > 0) {
    }
  }
  CHECK(pushed);
  CHECK(strategy.params_calls == 2);
  CHECK(strategy.params().quote_qty == qt("0.02"));
  CHECK(engine->stats().param_updates == 2);
  CHECK(engine->stats().param_expiries == 1);
  CHECK_FALSE(engine->params_stale());
}

// [ab]: an arm's update for one instrument, its parameters in that instrument's set, and the orders
// and records that carry the arm.
TEST_CASE("hotpath.noalloc: engine applies an [ab] arm to one instrument's parameters") {
  InstrumentTable table;
  REQUIRE(table.add(make_inst()));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 20};
  MsgRing record_ring{1 << 20};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_position = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.quotes.min_requote_interval = Duration{};
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(
      cfg, table, clock, transport, feed, strategy, &journal_ring, &record_ring);
  engine->warm_up();
  engine->start();
  const ParamPublisher pub(ParamSink{}, strategy.params(), table.size());
  ParamUpdateMsg wide{};
  ParamUpdateMsg back{};
  REQUIRE_FALSE(pub.build({{"half_spread_bps", "20"}}, InstrumentId{0}, wide));
  REQUIRE_FALSE(pub.build({{"half_spread_bps", "10"}}, InstrumentId{0}, back));
  wide.origin = back.origin = ParamUpdateMsg::Origin::Experiment;
  wide.arm = 2;
  back.arm = ParamUpdateMsg::kArmNone;
  const auto book = [&](const char* bid, const char* ask) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(
        *d, EventType::BookSnapshot, InstrumentId{0}, VenueId{0}, BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->bid_count = d->ask_count = 1;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  book("100.00", "100.02");
  bool pushed = true;
  {
    NoAllocScope guard(true);
    while (engine->step() > 0) {
    }
    pushed = pushed && feed.push(wide.hdr);
    while (engine->step() > 0) {
    }
    clock.advance(milliseconds(10));
    pushed = pushed && feed.push(back.hdr);
    while (engine->step() > 0) {
    }
  }
  CHECK(pushed);
  CHECK(strategy.params(InstrumentId{0}).half_spread_bps == Ratio::from_bps(10));
  CHECK(engine->stats().param_updates == 2);
  CHECK(engine->stats().orders_sent > 0);
}

namespace {
// BasicMM that reads the perp table in its hook.
struct PerpMM : BasicMM {
  std::uint64_t seen = 0;
  template <class Ctx>
  void on_perp_state(Ctx& ctx, InstrumentId id, const PerpStateMsg&) noexcept {
    const RefPrice m = ctx.mark(id);
    const FundingView f = ctx.funding(id);
    if (m.usable() || f.usable()) ++seen;
  }
};
}  // namespace

// Perpetuals: the venue's marks (valuing the position), indices and funding, their staleness
// (the position falls back to the mid), the hook and the published table, without allocating.
TEST_CASE("hotpath.noalloc: engine step with venue marks and funding") {
  InstrumentTable table;
  Instrument perp = make_inst();
  perp.asset_class = AssetClass::Perpetual;
  REQUIRE(table.add(perp));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 22};
  PerpMM strategy;
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.risk.max_loss = Notional::from_int(1000);
  cfg.quotes.min_requote_interval = Duration{};
  cfg.perp.stale_mark = seconds(1);
  using E = Engine<PerpMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  std::int64_t venue_ms = 1'789'000'000'000;
  auto push_perp = [&](const char* mark, bool funding) {
    PerpStateMsg m{};
    init_header(m, EventType::PerpState, InstrumentId{0}, VenueId{0});
    m.mark_price = px(mark);
    m.index_price = px(mark);
    m.fields = PerpStateMsg::kMark | PerpStateMsg::kIndex;
    if (funding) {
      m.funding_rate = 0.0001;
      m.funding_interval = seconds(std::int64_t{8} * 3600);
      m.fields |= PerpStateMsg::kFunding;
    }
    m.hdr.exch_ts = Timestamp{++venue_ms * 1'000'000};
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  auto push_book = [&](const char* bid, const char* ask, std::uint64_t seq) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d,
                EventType::BookSnapshot,  // each one whole: the book stays valid
                InstrumentId{0},
                VenueId{0},
                BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->hdr.t0_cycles = clock.cycles();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  auto push_fill = [&](std::uint64_t n) {
    OrderFillMsg f{};
    init_header(f, EventType::OrderFill, InstrumentId{0}, VenueId{0});
    f.cl_ord_id = ClientOrderId{0xBEEF};
    f.exec_id.assign("p");
    f.exec_id.push_back(static_cast<char>('a' + n % 26));
    f.side = Side::Buy;
    f.price = px("100.00");
    f.qty = qt("0.001");
    f.hdr.exch_ts = Timestamp{++venue_ms * 1'000'000};
    f.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(f.hdr));
  };
  push_book("100.00", "100.02", 1);
  push_perp("100.05", true);
  {
    NoAllocScope guard(true);
    std::size_t n = 0;
    while (engine->step() > 0) ++n;
    for (std::uint64_t i = 0; i < 20; ++i) {
      push_book(i % 2 == 0 ? "100.10" : "100.00", i % 2 == 0 ? "100.12" : "100.02", 2 + i);
      push_fill(i);
      push_perp(i % 2 == 0 ? "100.07" : "100.03", i % 4 == 0);
      while (engine->step() > 0) ++n;
      // Every fifth round the mark goes stale before the next book update.
      clock.advance(i % 5 == 4 ? milliseconds(1500) : milliseconds(100));
    }
    engine->step();  // the latency publication, which copies the perp table
    CHECK(n > 0);
  }
  CHECK(engine->perps().stats().reports == 21);
  CHECK(engine->perps().stats().mark_fallbacks >= 3);
  CHECK(strategy.seen == 21);
  std::vector<LivePerp> perps;
  engine->live_perps(perps);
  CHECK(perps.size() == 1);
}

// [engine] checkpoint_s: the timer writes the strategy's state, the positions and the open orders
// into the journal from the buffers start() made.
TEST_CASE("hotpath.noalloc: engine writes a checkpoint") {
  InstrumentTable table;
  REQUIRE(table.add(make_inst()));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 22};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_position = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.quotes.min_requote_interval = Duration{};
  cfg.checkpoint_interval = seconds(1);
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
  REQUIRE(p != nullptr);
  auto* d = reinterpret_cast<BookDeltaMsg*>(p);
  init_header(
      *d, EventType::BookSnapshot, InstrumentId{0}, VenueId{0}, BookDeltaMsg::size_for(1, 1));
  d->hdr.flags |= EventHeader::kSnapshot;
  d->hdr.recv_ts = clock.now();
  d->bid_count = d->ask_count = 1;
  d->levels()[0] = Level{px("100.00"), qt("5")};
  d->levels()[1] = Level{px("100.02"), qt("5")};
  feed.commit();
  while (engine->step() > 0) {
  }
  REQUIRE(transport.sent >= 2);  // quotes open: the checkpoint lists them
  std::size_t states = 0;
  {
    NoAllocScope guard(true);
    for (int i = 0; i < 3; ++i) {
      clock.advance(seconds(1));
      engine->step();
    }
  }
  while (const std::byte* r = journal_ring.try_peek()) {
    const auto* h = reinterpret_cast<const EventHeader*>(r);
    if (h->type == EventType::StrategyState &&
        reinterpret_cast<const StrategyStateMsg*>(h)->part == StrategyStateMsg::kOrdersPart) {
      ++states;
      CHECK(reinterpret_cast<const StrategyStateMsg*>(h)->bytes >= 2 * sizeof(StateOrder));
    }
    journal_ring.release();
  }
  CHECK(states == 3);
}

namespace {
struct QuietStrategy {
  static std::string_view name() noexcept { return "quiet"; }
};
// A connector's published budget, the same for every account.
struct BudgetTransport : NullTransport {
  OrderBudget budget;
  bool venue_budget(VenueId, OrderBudget& out) const noexcept {
    out = budget;
    return budget.venue_known;
  }
};
}  // namespace

// An order refused for a full window, retried every second for minutes: the budget's wait, the
// fold's backoff and its records, and the window read empty once its end has passed.
TEST_CASE("hotpath.noalloc: engine refuses retries into a full window and folds their records") {
  InstrumentTable table;
  REQUIRE(table.add(make_inst()));
  SimClock clock{Timestamp{seconds(1000).ns}};
  BudgetTransport transport;
  transport.budget.venue_known = true;
  transport.budget.orders_10s = RateWindow{10'000, 90, 100, 90, clock.now().ns + seconds(600).ns};
  InlineFeed feed{1 << 20};
  MsgRing records{1 << 20};
  QuietStrategy strategy;
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_open_orders = 8;
  REQUIRE(cfg.pools.add(VenueId{1}, VenueId{0}));
  using E = Engine<QuietStrategy, SimClock, BudgetTransport, InlineFeed>;
  auto engine =
      std::make_unique<E>(cfg, table, clock, transport, feed, strategy, nullptr, &records);
  engine->warm_up();
  engine->start();
  auto& ctx = engine->context();
  const auto order = NewOrderRequest::limit(InstrumentId{0}, Side::Buy, px("99.50"), qt("0.01"))
                         .account(VenueId{0});
  int waited = 0;
  int refused = 0;
  bool sent = false;
  {
    NoAllocScope guard(true);
    for (int k = 0; k < 300; ++k) {
      waited += ctx.order_budget(VenueId{0}).wait_ns > 0 ? 1 : 0;
      refused += ctx.send(order) ? 0 : 1;
      clock.advance(seconds(1));
      static_cast<void>(engine->step());
      while (records.try_peek() != nullptr) records.release();
    }
    clock.advance(seconds(301));
    sent = ctx.send(order).has_value();
  }
  CHECK(waited == 300);
  CHECK(refused == 300);
  CHECK(sent);
  CHECK(transport.sent == 1);
}

// Reduce-only mode: switching it (which cancels the adding side), the check on every order
// BasicMM sends while it holds, and switching it off, without allocating.
TEST_CASE("hotpath.noalloc: engine step with reduce-only mode switched on and off") {
  InstrumentTable table;
  REQUIRE(table.add(make_inst()));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 20};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_position = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.quotes.min_requote_interval = Duration{};
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  auto push_book = [&](const char* bid, const char* ask, std::uint64_t seq, bool snap) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d,
                snap ? EventType::BookSnapshot : EventType::BookDelta,
                InstrumentId{0},
                VenueId{0},
                BookDeltaMsg::size_for(1, 1));
    if (snap) d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->hdr.t0_cycles = clock.cycles();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  auto push_control = [&](bool on) {
    ControlMsg m{};
    init_header(m, EventType::Control);
    m.command = ControlCommand::ReduceOnly;
    m.arg = on ? 1 : 0;
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  // Flat: both of BasicMM's sides add and are refused until the mode is off again.
  push_control(true);
  push_book("100.00", "100.02", 1, true);
  while (engine->step() > 0) {
  }
  push_book("100.10", "100.12", 2, true);
  push_book("100.20", "100.22", 3, true);
  push_control(false);
  push_book("100.30", "100.32", 4, true);
  push_control(true);
  push_book("100.40", "100.42", 5, true);
  {
    NoAllocScope guard(true);
    std::size_t n = 0;
    while (engine->step() > 0) ++n;
    CHECK(n > 0);
  }
  CHECK(engine->stats().reduce_only_switches == 3);
  CHECK(engine->stats().risk_rejects_by_reason[RejectReason::ReduceOnly] >= 4);
  CHECK(engine->stats().orders_sent >= 2);
  CHECK(engine->reduce_only(InstrumentId{0}));
}

// [[windows]]: a pull window and a reduce_only window open and close (looking up the zone's
// offsets, cancelling, re-arming the timer) while the engine steps, without allocating.
TEST_CASE("hotpath.noalloc: engine opens and closes scheduled windows") {
  constexpr std::int64_t kOpen = 1773014400;  // Sunday 2026-03-08 20:00 New York (EDT)
  InstrumentTable table;
  REQUIRE(table.add(make_inst()));
  SimClock clock{Timestamp{(kOpen - 30) * 1'000'000'000}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 20};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_position = qt("1");
  cfg.risk.max_open_orders = 8;
  cfg.quotes.min_requote_interval = Duration{};
  std::string why;
  WindowRule pull;
  pull.name = "reopen";
  pull.zone = *TimeZone::find("America/New_York", &why);
  pull.weekdays = 0x7F;
  pull.start_s = 20 * 3600;
  pull.duration_s = 20;
  WindowRule hold = pull;
  hold.name = "after";
  hold.start_s = 20 * 3600 + 20;
  hold.action = WindowAction::ReduceOnly;
  cfg.windows.rules = {pull, hold};
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  std::uint64_t seq = 0;
  auto push_book = [&](const char* bid, const char* ask) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(
        *d, EventType::BookSnapshot, InstrumentId{0}, VenueId{0}, BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->hdr.t0_cycles = clock.cycles();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = ++seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  push_book("100.00", "100.02");
  while (engine->step() > 0) {
  }
  {
    NoAllocScope guard(true);
    for (int k = 0; k < 8; ++k) {
      clock.advance(seconds(10));
      push_book(k % 2 == 0 ? "100.10" : "100.00", k % 2 == 0 ? "100.12" : "100.02");
      while (engine->step() > 0) {
      }
    }
  }
  CHECK(engine->stats().window_switches == 3);  // pull opens, hands over to hold, hold closes
  CHECK(engine->windows_open() == 0);
}

TEST_CASE("hotpath.noalloc: engine step with home placement on an account pool") {
  InstrumentTable table;
  Instrument btc = make_inst();
  btc.base = "BTC";
  btc.quote = "USDT";
  btc.venue = VenueId{0};  // the pool's primary
  REQUIRE(table.add(btc));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 20};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure({{"half_spread_bps", "10"},
                                    {"quote_qty", "0.01"},
                                    {"max_inventory", "0.05"},
                                    {"levels", "2"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_open_orders = 16;
  cfg.quotes.min_requote_interval = Duration{};
  REQUIRE(cfg.pools.add(VenueId{1}, VenueId{0}));
  REQUIRE(cfg.pools.add(VenueId{2}, VenueId{0}));
  cfg.homes.pool[0].configured = true;
  cfg.homes.pool[0].placement = Placement::Home;
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  std::int64_t venue_ms = 1'789'000'000'000;
  auto push_balance = [&](VenueId v, const char* asset, const char* free, std::uint8_t flags) {
    BalanceMsg m{};
    init_header(m, EventType::Balance, InstrumentId::invalid(), v);
    m.asset.assign(asset);
    m.free = Notional::from_decimal(free).value();
    m.total = m.free;
    m.equity = m.free;
    m.flags = flags;
    m.hdr.exch_ts = Timestamp{++venue_ms * 1'000'000};
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  auto push_book = [&](const char* bid, const char* ask, std::uint64_t seq) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d,
                seq == 1 ? EventType::BookSnapshot : EventType::BookDelta,
                InstrumentId{0},
                VenueId{0},
                BookDeltaMsg::size_for(1, 1));
    if (seq == 1) d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->hdr.t0_cycles = clock.cycles();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  auto push_fill = [&](VenueId v, std::uint64_t n) {
    OrderFillMsg f{};
    init_header(f, EventType::OrderFill, InstrumentId{0}, v);
    f.cl_ord_id = ClientOrderId{0xBEEF};
    f.exec_id.assign("x");
    f.exec_id.push_back(static_cast<char>('a' + n % 26));
    f.side = n % 2 == 0 ? Side::Buy : Side::Sell;
    f.price = px("100.00");
    f.qty = qt("0.001");
    f.fee_asset = FeeAsset::Quote;
    f.hdr.exch_ts = Timestamp{++venue_ms * 1'000'000};
    f.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(f.hdr));
  };
  auto push_home = [&](VenueId to) {
    ControlMsg m{};
    init_header(m, EventType::Control, InstrumentId{0}, VenueId{0});
    m.command = ControlCommand::PoolHome;
    m.arg = pool_home_arg(to, HomeSource::Planner);
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  // A piece on account 1, the rest on account 2: the reconciliation makes 2 the home.
  for (std::uint8_t v = 0; v < 3; ++v) {
    push_balance(VenueId{v}, "USDT", "50", BalanceMsg::kSnapshot);
    push_balance(VenueId{v},
                 "BTC",
                 v == 0 ? "0" : (v == 1 ? "0.01" : "0.03"),
                 BalanceMsg::kSnapshot | BalanceMsg::kSnapshotEnd);
  }
  push_book("100.00", "100.02", 1);
  PoolLoad load;  // the planner's, made once and reused (core/pool_homes.hpp)
  {
    NoAllocScope guard(true);
    std::size_t n = 0;
    while (engine->step() > 0) ++n;
    for (std::uint64_t i = 0; i < 20; ++i) {
      push_book(i % 2 == 0 ? "100.10" : "100.00", i % 2 == 0 ? "100.12" : "100.02", 2 + i);
      push_fill(VenueId{static_cast<std::uint8_t>(1 + i % 2)}, i);
      if (i == 10) push_home(VenueId{0});
      while (engine->step() > 0) ++n;
      static_cast<void>(engine->context().holding(InstrumentId{0}, VenueId{1}));
      static_cast<void>(engine->context().pieces(InstrumentId{0}));
    }
    engine->pool_load(VenueId{0}, load);
    CHECK(load.count == 1);
    CHECK(n > 0);
  }
  CHECK(engine->stats().home_changes == 2);  // the reconciliation's, then the planner's
  CHECK(engine->context().home(InstrumentId{0}) == VenueId{0});
  CHECK(engine->stats().orders_sent >= 2);

  // A demand treasury's inputs: the strategy's funding need, the engine's view of the pool's, and
  // a payout held, sent and done (ControlTransferMsg with kHeld).
  auto push_transfer = [&](TreasuryEventKind k, std::uint64_t seq) {
    ControlTransferMsg m{};
    init_header(m, EventType::Control, InstrumentId::invalid(), VenueId{0});
    m.command = ControlCommand::Transfer;
    m.event = static_cast<std::uint8_t>(k);
    m.flags = ControlTransferMsg::kHeld;
    m.seq = seq;
    m.from = VenueId{1};
    m.to = VenueId{0};
    m.arg = static_cast<std::uint64_t>(Notional::from_decimal("20").value().raw);
    m.asset.assign("USDT");
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  {
    NoAllocScope guard(true);
    PoolFunding funding;
    for (std::uint64_t i = 0; i < 20; ++i) {
      engine->context().set_funding_need(InstrumentId{0},
                                         Notional::from_raw(static_cast<std::int64_t>(i + 1)));
      push_book(i % 2 == 0 ? "100.10" : "100.00", i % 2 == 0 ? "100.12" : "100.02", 30 + i);
      push_transfer(i % 3 == 0   ? TreasuryEventKind::Reserve
                    : i % 3 == 1 ? TreasuryEventKind::Sent
                                 : TreasuryEventKind::Done,
                    1 + i / 3);
      while (engine->step() > 0) {
      }
      engine->pool_funding(VenueId{0}, "USDT", funding);
    }
    CHECK(funding.declared);
    CHECK(funding.need_of(VenueId{0}) == Notional::from_raw(20));
  }
}

TEST_CASE("hotpath.noalloc: engine sweeps a pool's pieces through its transfer lane") {
  InstrumentTable table;
  Instrument btc = make_inst();
  btc.base = "BTC";
  btc.quote = "USDT";
  btc.venue = VenueId{0};
  REQUIRE(table.add(btc));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 22};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure({{"half_spread_bps", "10"},
                                    {"quote_qty", "0.01"},
                                    {"max_inventory", "0.05"},
                                    {"levels", "1"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_open_orders = 16;
  cfg.quotes.min_requote_interval = Duration{};
  REQUIRE(cfg.pools.add(VenueId{1}, VenueId{0}));
  REQUIRE(cfg.pools.add(VenueId{2}, VenueId{0}));
  cfg.homes.pool[0].configured = true;
  cfg.homes.pool[0].placement = Placement::Home;
  cfg.homes.pin[0] = VenueId{0};
  cfg.homes.lane[0].sweep = SweepMode::On;
  cfg.homes.lane[0].sweep_delay = milliseconds(500);
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  std::int64_t venue_ms = 1'789'000'000'000;
  auto push_balance = [&](VenueId v, const char* asset, const char* free, std::uint8_t flags) {
    BalanceMsg m{};
    init_header(m, EventType::Balance, InstrumentId::invalid(), v);
    m.asset.assign(asset);
    m.free = Notional::from_decimal(free).value();
    m.total = m.free;
    m.equity = m.free;
    m.flags = flags;
    m.hdr.exch_ts = Timestamp{++venue_ms * 1'000'000};
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  auto push_book = [&](const char* bid, const char* ask, std::uint64_t seq) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d,
                seq == 1 ? EventType::BookSnapshot : EventType::BookDelta,
                InstrumentId{0},
                VenueId{0},
                BookDeltaMsg::size_for(1, 1));
    if (seq == 1) d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };
  auto push_flow = [&](VenueId v, std::int64_t amount) {
    AccountFlowMsg f{};
    init_header(f, EventType::AccountFlow, InstrumentId::invalid(), v);
    f.asset.assign("BTC");
    f.amount = Notional::from_raw(amount);
    f.hdr.exch_ts = Timestamp{++venue_ms * 1'000'000};
    f.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(f.hdr));
  };
  auto push_answer = [&](TreasuryEventKind k, std::uint64_t seq, TransferState st) {
    ControlTransferMsg m{};
    init_header(m, EventType::Control, InstrumentId::invalid(), VenueId{0});
    m.command = ControlCommand::Transfer;
    m.event = static_cast<std::uint8_t>(k);
    m.state = static_cast<std::uint8_t>(st);
    m.flags = ControlTransferMsg::kLane | ControlTransferMsg::kHeld;
    m.seq = seq;
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  for (std::uint8_t v = 0; v < 3; ++v) {
    push_balance(VenueId{v}, "USDT", "500", BalanceMsg::kSnapshot);
    push_balance(VenueId{v},
                 "BTC",
                 v == 0 ? "0.02" : "0.01",
                 BalanceMsg::kSnapshot | BalanceMsg::kSnapshotEnd);
  }
  push_book("100.00", "100.02", 1);
  while (engine->step() > 0) {
  }
  std::uint64_t done = 0;
  {
    NoAllocScope guard(true);
    LaneIntent in;
    for (std::uint64_t i = 0; i < 40; ++i) {
      clock.advance(milliseconds(250));
      push_book(i % 2 == 0 ? "100.10" : "100.00", i % 2 == 0 ? "100.12" : "100.02", 2 + i);
      while (engine->step() > 0) {
      }
      while (engine->pop_transfer_intent(in)) {
        if (in.kind != LaneIntent::Kind::Send) continue;
        push_answer(TreasuryEventKind::Sent, in.seq, TransferState::Pending);
        push_flow(in.from, -in.amount);
        push_flow(in.to, in.amount);
        while (engine->step() > 0) {
        }
        ++done;
      }
      // A piece again, from a report.
      if (i % 10 == 5) {
        push_balance(VenueId{1}, "BTC", "0.01", 0);
        while (engine->step() > 0) {
        }
      }
    }
  }
  CHECK(done >= 2);
  CHECK(engine->lane(VenueId{0})->stats().done_by_flows == done);
}

TEST_CASE("hotpath.noalloc: engine finds and books a pool's base flows") {
  InstrumentTable table;
  Instrument btc = make_inst();
  btc.base = "BTC";
  btc.quote = "USDT";
  btc.venue = VenueId{0};
  REQUIRE(table.add(btc));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 22};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure({{"half_spread_bps", "10"},
                                    {"quote_qty", "0.01"},
                                    {"max_inventory", "0.05"},
                                    {"levels", "1"}}));
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_open_orders = 16;
  REQUIRE(cfg.pools.add(VenueId{1}, VenueId{0}));
  cfg.base_flows = BaseFlows::Adjust;
  cfg.base_flows_settle = seconds(1);
  cfg.base_flows_from_zero = true;
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  std::int64_t btc_raw = qt("0.02").raw;
  auto push_balance = [&](VenueId v, const char* asset, std::int64_t raw) {
    BalanceMsg m{};
    init_header(m, EventType::Balance, InstrumentId::invalid(), v);
    m.asset.assign(asset);
    m.free = Notional::from_raw(raw);
    m.total = m.free;
    m.equity = m.free;
    m.hdr.exch_ts = clock.now();
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  push_balance(VenueId{0}, "USDT", Notional::from_decimal("500").value().raw);
  push_balance(VenueId{0}, "BTC", 0);
  push_balance(VenueId{1}, "BTC", btc_raw);
  while (engine->step() > 0) {
  }
  {
    NoAllocScope guard(true);
    for (std::uint64_t i = 0; i < 60; ++i) {
      clock.advance(milliseconds(250));
      if (i % 10 == 5) {
        btc_raw += 1753;  // a credit no fill made
        push_balance(VenueId{1}, "BTC", btc_raw);
      }
      while (engine->step() > 0) {
      }
    }
  }
  CHECK(engine->stats().base_flows_booked >= 5);
  CHECK(engine->position(InstrumentId{0}).qty.raw == btc_raw);
}

namespace {
// Asks for a checkpoint at every book, with 64 KiB of state from StateWriter.
class Checkpointing : public StrategyBase<BasicMMParams> {
 public:
  static constexpr std::string_view name() noexcept { return "checkpointing"; }
  static constexpr std::uint32_t state_version = 3;
  template <class Ctx, class Book>
  void on_book(Ctx& ctx, InstrumentId, const Book&) noexcept {
    ++books_;
    ctx.request_checkpoint();
  }
  std::string_view state() noexcept {
    StateWriter w(buf_);
    w.put(books_);
    w.put_array(std::span<const std::byte>(model_));
    return w.view();
  }
  bool restore(std::string_view) noexcept { return true; }

 private:
  std::uint64_t books_ = 0;
  std::vector<std::byte> model_ = std::vector<std::byte>(64 << 10, std::byte{1});
  std::vector<std::byte> buf_ = std::vector<std::byte>((64 << 10) + 64);
};
}  // namespace

TEST_CASE("hotpath.noalloc: checkpoints with the strategy's state, asked for and on the timer") {
  InstrumentTable table;
  REQUIRE(table.add(make_inst()));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 22};
  Checkpointing strategy;
  EngineConfig cfg;
  cfg.checkpoint_interval = seconds(1);
  using E = Engine<Checkpointing, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal_ring);
  engine->warm_up();
  engine->start();
  for (std::uint64_t seq = 1; seq <= 3; ++seq) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d,
                seq == 1 ? EventType::BookSnapshot : EventType::BookDelta,
                InstrumentId{0},
                VenueId{0},
                BookDeltaMsg::size_for(1, 1));
    if (seq == 1) d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px("100.00"), qt("5")};
    d->levels()[1] = Level{px("100.02"), qt("5")};
    feed.commit();
  }
  {
    NoAllocScope guard(true);
    while (engine->step() > 0) {
    }
    clock.advance(seconds(2));  // the checkpoint timer
    engine->step();
  }
  CHECK(engine->stats().checkpoints >= 2);
  CHECK(engine->stats().checkpoint_bytes >= 64U << 10);
  CHECK(engine->stats().journal_overflows == 0);
}

// [capacity] enforced for minutes: levels priced in and out as the window fills and rolls over,
// moves bought and refused, first fills crediting the window, the minute tick and its records.
TEST_CASE("hotpath.noalloc: engine prices quotes and orders against the capacity price") {
  InstrumentTable table;
  Instrument inst = make_inst();
  inst.venue = VenueId{0};
  REQUIRE(table.add(inst));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing records{1 << 20};
  QuietStrategy strategy;
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_open_orders = 64;
  cfg.risk.max_order_notional = Notional::from_decimal("100").value();
  cfg.quotes.min_requote_interval = Duration{};
  cfg.capacity.mode = CapacityMode::Enforce;
  cfg.capacity.value = CapacityValue::Learned;
  cfg.capacity.orders_10s = 20;
  cfg.capacity.fill_credit = true;
  cfg.capacity.orders_1d = 5000;
  cfg.capacity.orders_per_day = 5000;
  cfg.capacity.weight_1m = 200;
  using E = Engine<QuietStrategy, SimClock, NullTransport, InlineFeed>;
  auto engine =
      std::make_unique<E>(cfg, table, clock, transport, feed, strategy, nullptr, &records);
  engine->warm_up();
  engine->start();
  auto& ctx = engine->context();
  const double floor = ctx.capacity(VenueId{0}).floor;
  REQUIRE(floor > 0.0);
  std::uint64_t exec = 0;
  const auto tick = px("0.01").raw;
  {
    NoAllocScope guard(true);
    for (int k = 0; k < 600; ++k) {
      DesiredQuotes q;
      const std::int64_t step = k % 7;
      // A large level the learned value prices, a small one, and an ask that states its value.
      static_cast<void>(q.bid(Price::from_raw(px("99.00").raw + (step * tick)), qt("0.5")));
      static_cast<void>(q.bid(px("98.00"), qt("0.01")));
      static_cast<void>(q.ask(Price::from_raw(px("101.00").raw - (step * tick)),
                              qt("0.5"),
                              static_cast<float>(40.0 * floor),
                              static_cast<float>(10.0 * floor)));
      static_cast<void>(ctx.set_quotes(InstrumentId{0}, q));
      static_cast<void>(
          ctx.send(NewOrderRequest::limit(InstrumentId{0}, Side::Buy, px("90"), qt("0.01"))
                       .value(static_cast<float>(0.5 * floor))));
      // Ack the bid and fill it now and then: the window's credit and the learned yield.
      if (const Order* o = ctx.working_quote(InstrumentId{0}, Side::Buy); o != nullptr) {
        if (o->state == OrderState::PendingNew) {
          OrderAckMsg a{};
          init_header(a, EventType::OrderAck, InstrumentId{0}, VenueId{0});
          a.hdr.recv_ts = clock.now();
          a.cl_ord_id = o->cl_ord_id;
          a.venue_order_id = "V";
          REQUIRE(feed.push(a.hdr));
        } else if (k % 11 == 0 && o->is_working()) {
          OrderFillMsg f{};
          init_header(f, EventType::OrderFill, InstrumentId{0}, VenueId{0});
          f.hdr.recv_ts = clock.now();
          f.cl_ord_id = o->cl_ord_id;
          f.side = Side::Buy;
          f.price = o->price;
          f.qty = qt("0.1");
          f.cum_qty = qt("0.1");
          char buf[24];
          const auto r = std::to_chars(buf, buf + sizeof buf, ++exec);
          f.exec_id.assign(std::string_view(buf, static_cast<std::size_t>(r.ptr - buf)));
          f.liquidity = Liquidity::Maker;
          REQUIRE(feed.push(f.hdr));
        }
      }
      while (engine->step() > 0) {
      }
      clock.advance(milliseconds(500));
      while (records.try_peek() != nullptr) records.release();
    }
  }
  CHECK(engine->stats().priced_out > 0);
  CHECK(engine->stats().orders_sent > 0);
}
