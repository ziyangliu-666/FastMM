// Engine wiring test: BasicMM against a fake transport that plays venue (acks, fills).
#include "fastmm/core/engine.hpp"

#include "test_support.hpp"

#include "fastmm/strategies/basic_mm.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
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

// BTCUSDT; with `eth`, ETHUSDT on the same venue as instrument 1.
InstrumentTable make_table(bool eth = false) {
  InstrumentTable t;
  Instrument i{};
  i.symbol = "BTCUSDT";
  i.venue = VenueId{0};
  i.flags = Instrument::kEnabled;
  i.tick = px("0.01");
  i.lot = qt("0.001");
  i.min_qty = qt("0.001");
  i.min_notional = Notional::from_decimal("0.5").value();
  REQUIRE(t.add(i));
  if (eth) {
    i.symbol = "ETHUSDT";
    REQUIRE(t.add(i));
  }
  return t;
}

// Records every outbound message; a tiny "venue" that the test drives explicitly.
struct FakeTransport {
  std::vector<std::vector<std::byte>> out;
  bool replace = false;
  std::uint64_t replace_venues = 0;  // bit v: venue v amends in place (or `replace`: every venue)
  bool full = false;
  // Called on every send (a venue that reacts on the engine's thread, run-to-completion).
  void (*on_send)(void* ctx) noexcept = nullptr;
  void* on_send_ctx = nullptr;
  bool send(const EventHeader& m) noexcept {
    if (full) return false;
    const auto* b = reinterpret_cast<const std::byte*>(&m);
    out.emplace_back(b, b + m.len);
    if (on_send != nullptr) on_send(on_send_ctx);
    return true;
  }
  std::size_t send(std::span<const EventHeader* const> batch) noexcept {
    std::size_t n = 0;
    for (const EventHeader* m : batch) n += send(*m) ? 1U : 0U;
    return n;
  }
  bool supports_replace(VenueId v) const noexcept {
    return replace || ((replace_venues >> v.value) & 1U) != 0;
  }
  template <class M>
  const M& at(std::size_t i) const {
    return *reinterpret_cast<const M*>(out[i].data());
  }
  std::size_t count(EventType t) const {
    std::size_t n = 0;
    for (const auto& m : out)
      n += reinterpret_cast<const EventHeader*>(m.data())->type == t ? 1U : 0U;
    return n;
  }
};
static_assert(TransportLike<FakeTransport>);

using TestEngine = Engine<BasicMM, SimClock, FakeTransport, InlineFeed>;

struct Fixture {
  InstrumentTable table = make_table();
  SimClock clock{Timestamp{seconds(1000).ns}};
  FakeTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal_ring{1 << 20};
  BasicMM strategy;
  std::unique_ptr<TestEngine> engine;

  explicit Fixture(bool with_journal = true,
                   void (*tweak)(EngineConfig&) = nullptr,
                   bool eth = false,
                   bool replace = false) {
    if (eth) table = make_table(true);
    transport.replace = replace;
    REQUIRE_FALSE(strategy.configure({{"half_spread_bps", "10"},
                                      {"quote_qty", "0.01"},
                                      {"max_inventory", "0.05"},
                                      {"skew_bps_per_unit", "2"},
                                      {"requote_threshold_ticks", "1"},
                                      {"pull_on_stale_ms", "500"}}));
    EngineConfig cfg;
    cfg.risk.max_order_qty = qt("1");
    cfg.risk.max_position = qt("1");
    cfg.risk.max_open_orders = 8;
    cfg.risk.stale_md = seconds(5);
    cfg.risk.price_collar_bps = 500;
    cfg.quotes.min_requote_interval = Duration{};
    cfg.quotes.min_requote_ticks = 1;
    cfg.quotes.supports_replace = replace;
    if (tweak != nullptr) tweak(cfg);
    engine = std::make_unique<TestEngine>(
        cfg, table, clock, transport, feed, strategy, with_journal ? &journal_ring : nullptr);
    engine->warm_up();
    engine->start();
  }

  void push_book(const char* bid,
                 const char* ask,
                 std::uint64_t seq,
                 bool snapshot = false,
                 Duration recv_offset = {},
                 InstrumentId id = InstrumentId{0}) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d,
                snapshot ? EventType::BookSnapshot : EventType::BookDelta,
                id,
                VenueId{0},
                BookDeltaMsg::size_for(1, 1));
    if (snapshot) d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now() + recv_offset;
    d->hdr.exch_ts = clock.now();
    d->hdr.t0_cycles = clock.cycles();
    d->hdr.t1_delta = 500;
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  }
  template <class M>
  void push(M& m) {
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  }
  void ack_all_new() {
    for (std::size_t i = 0; i < transport.out.size(); ++i) {
      const auto* h = reinterpret_cast<const EventHeader*>(transport.out[i].data());
      if (h->type != EventType::OutNewOrder) continue;
      const auto& n = transport.at<OutNewOrderMsg>(i);
      if (engine->oms().find(n.cl_ord_id).valid() &&
          engine->oms().get(engine->oms().find(n.cl_ord_id)).state == OrderState::PendingNew) {
        OrderAckMsg a{};
        init_header(a, EventType::OrderAck, InstrumentId{0}, VenueId{0});
        a.cl_ord_id = n.cl_ord_id;
        a.venue_order_id = "V";
        push(a);
      }
    }
  }
  void cancel_ack_all() {
    for (std::size_t i = 0; i < transport.out.size(); ++i) {
      const auto* h = reinterpret_cast<const EventHeader*>(transport.out[i].data());
      if (h->type != EventType::OutCancel) continue;
      const auto& c = transport.at<OutCancelMsg>(i);
      const Handle<Order> oh = engine->oms().find(c.cl_ord_id);
      if (oh.valid() && engine->oms().get(oh).state == OrderState::PendingCancel) {
        OrderCancelAckMsg a{};
        init_header(a, EventType::OrderCancelAck, InstrumentId{0}, VenueId{0});
        a.cl_ord_id = c.cl_ord_id;
        push(a);
      }
    }
  }
  void fill(ClientOrderId id, Side side, const char* p, const char* q, const char* exec) {
    OrderFillMsg f{};
    init_header(f, EventType::OrderFill, InstrumentId{0}, VenueId{0});
    f.cl_ord_id = id;
    f.side = side;
    f.price = px(p);
    f.qty = qt(q);
    f.cum_qty = qt(q);
    f.exec_id = exec;
    f.liquidity = Liquidity::Maker;
    push(f);
  }
  OrderState state(ClientOrderId id) const {
    const Handle<Order> h = engine->oms().find(id);
    REQUIRE(h.valid());
    return engine->oms().get(h).state;
  }
  std::vector<OutNewOrderMsg> news() const {
    std::vector<OutNewOrderMsg> v;
    for (std::size_t i = 0; i < transport.out.size(); ++i) {
      if (reinterpret_cast<const EventHeader*>(transport.out[i].data())->type ==
          EventType::OutNewOrder)
        v.push_back(transport.at<OutNewOrderMsg>(i));
    }
    return v;
  }
  void reconcile(ReconcileMsg::Kind kind,
                 ClientOrderId id = ClientOrderId{},
                 std::optional<ClientOrderId> sent_watermark = std::nullopt,
                 Qty cum = Qty{}) {
    ReconcileMsg m{};
    init_header(m, EventType::Reconcile, InstrumentId{0}, VenueId{0});
    m.kind = kind;
    m.cl_ord_id = id;
    m.cum_qty = cum;
    m.venue_order_id = "V";
    if (sent_watermark) {
      m.sent_watermark = *sent_watermark;
      m.flags = ReconcileMsg::kSentWatermark;
    }
    push(m);
  }
  std::size_t drain() {
    std::size_t total = 0;
    for (;;) {
      const std::size_t n = engine->step();
      if (n == 0) break;
      total += n;
    }
    return total;
  }
};
}  // namespace

TEST_CASE("core.engine: book -> quotes -> ack -> fill -> requote, journal and stats") {
  Fixture f;
  f.push_book("100.00", "100.02", 1, true);
  CHECK(f.drain() == 1);
  // BasicMM: mid 100.01, half spread 10 bps = 0.10001 -> bid 99.90, ask 100.12
  REQUIRE(f.transport.count(EventType::OutNewOrder) == 2);
  const auto& bid = f.transport.at<OutNewOrderMsg>(0);
  const auto& ask = f.transport.at<OutNewOrderMsg>(1);
  CHECK(bid.side == Side::Buy);
  CHECK(bid.price == px("99.90"));
  CHECK(bid.qty == qt("0.01"));
  CHECK(bid.type == OrderType::PostOnly);
  CHECK(ask.side == Side::Sell);
  CHECK(ask.price == px("100.12"));
  CHECK(f.engine->oms().open_count() == 2);
  CHECK(f.engine->stats().orders_sent == 2);
  CHECK(f.engine->stats().book_updates == 1);
  CHECK(f.engine->book(InstrumentId{0}).is_valid());
  // journal: the absolute engine clock + 1 inbound event (a clock delta) + 2 outbound + the first
  // LatencySample publish
  CHECK(f.engine->journal().recorded() == 5);

  // small mid move below threshold: no requote
  f.push_book("100.00", "100.02", 2);
  f.drain();
  CHECK(f.transport.count(EventType::OutNewOrder) == 2);

  f.ack_all_new();
  f.drain();
  CHECK(f.engine->oms().get(f.engine->oms().find(bid.cl_ord_id)).state == OrderState::Live);

  // fill the bid: position +0.01 -> skew -> requote both sides via cancel-then-new
  f.fill(bid.cl_ord_id, Side::Buy, "99.90", "0.01", "e1");
  f.drain();
  CHECK(f.engine->position(InstrumentId{0}).qty == qt("0.01"));
  CHECK(f.engine->stats().fills == 1);
  CHECK(f.engine->oms().open_count() ==
        2);  // ask pending cancel + the re-quoted bid; old bid filled
  // ask was cancelled (skew moved it), bid slot is free: a new bid goes out immediately
  CHECK(f.transport.count(EventType::OutCancel) == 1);
  CHECK(f.transport.count(EventType::OutNewOrder) == 3);
  const auto& bid2 = f.transport.at<OutNewOrderMsg>(f.transport.out.size() - 1);
  CHECK(bid2.side == Side::Buy);
  CHECK(bid2.price < px("99.90"));  // skewed down by inventory
  f.cancel_ack_all();
  f.drain();
  CHECK(f.transport.count(EventType::OutNewOrder) == 4);  // replacement ask after cancel ack
  CHECK(f.engine->oms().open_count() == 2);
  // latency tracker saw the hops
  CHECK(f.engine->latency().histogram(LatencyInterval::TickToTrade).count() >= 1);
  CHECK(f.engine->latency().histogram(LatencyInterval::Decode).count() >= 1);
  const RunnerStats rs = f.engine->runner_stats();
  CHECK(rs.orders_sent == 4);
  CHECK(rs.fills == 1);
  CHECK(format_runner_stats(rs).find("orders=4") != std::string::npos);
}

TEST_CASE("core.engine: kill switch cancels everything and blocks new orders, reset resumes") {
  Fixture f;
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  ControlMsg c{};
  init_header(c, EventType::Control);
  c.command = ControlCommand::TripKill;
  f.push(c);
  f.drain();
  CHECK(f.engine->risk().killed());
  CHECK(f.transport.count(EventType::OutCancel) == 2);
  CHECK_FALSE(f.engine->quoting_enabled());
  f.cancel_ack_all();
  f.drain();
  CHECK(f.engine->oms().open_count() == 0);
  // market moves (fresh snapshot so the book does not cross): no new quotes while killed
  f.push_book("101.00", "101.02", 2, true);
  f.drain();
  CHECK(f.transport.count(EventType::OutNewOrder) == 2);
  NewOrderRequest r{};
  r.instrument = InstrumentId{0};
  r.side = Side::Buy;
  r.price = px("100");
  r.qty = qt("0.01");
  CHECK(f.engine->context().send(r).error() == RejectReason::KillSwitch);
  c.command = ControlCommand::ResetKill;
  f.push(c);
  f.push_book("101.10", "101.12", 3, true);
  f.drain();
  CHECK(f.engine->quoting_enabled());
  CHECK(f.transport.count(EventType::OutNewOrder) == 4);
}

TEST_CASE(
    "core.engine: stale timer pulls quotes; connection loss clears book; unknown ack cancelled") {
  Fixture f;
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  CHECK(f.engine->oms().open_count() == 2);
  // BasicMM pull_on_stale_ms = 500: advance 1 s with no book updates
  f.clock.advance(seconds(1));
  f.drain();
  CHECK(f.engine->stats().timers_fired >= 1);
  CHECK(f.transport.count(EventType::OutCancel) == 2);
  f.cancel_ack_all();
  f.drain();
  // fresh book: quotes again
  f.push_book("100.00", "100.02", 2);
  f.drain();
  CHECK(f.transport.count(EventType::OutNewOrder) == 4);
  f.ack_all_new();
  f.drain();
  // md disconnect: book cleared, quotes pulled
  ConnectionStateMsg cs{};
  init_header(cs, EventType::ConnectionState, InstrumentId{}, VenueId{0});
  cs.state = ConnState::Disconnected;
  cs.channel = 0;
  f.push(cs);
  f.drain();
  CHECK_FALSE(f.engine->book(InstrumentId{0}).has_snapshot());
  CHECK(f.transport.count(EventType::OutCancel) == 4);
  // ack for an id we never issued -> cancel it
  OrderAckMsg a{};
  init_header(a, EventType::OrderAck, InstrumentId{0}, VenueId{0});
  a.cl_ord_id = ClientOrderId{0xBEEF};
  a.venue_order_id = "ghost";
  f.push(a);
  f.drain();
  CHECK(f.transport.count(EventType::OutCancel) == 5);
  const auto& c = f.transport.at<OutCancelMsg>(f.transport.out.size() - 1);
  CHECK(c.cl_ord_id == ClientOrderId{0xBEEF});
  CHECK(c.venue_order_id == "ghost");
  CHECK(f.engine->stats().unknown_order_cancels == 1);
}

// Binance's depth sync resyncs one symbol: ConnectionState{Resyncing, channel 0} naming it, then
// that symbol's snapshot. The engine cleared every book of the venue, and the other symbols stayed
// empty (a demo soak: ETHUSDT never quoted after a BTCUSDT sequence gap on the same venue).
TEST_CASE("core.engine: a resync naming one instrument clears that book only") {
  Fixture f(true, nullptr, true);
  f.push_book("100.00", "100.02", 1, true);
  f.push_book("50.00", "50.02", 1, true, {}, InstrumentId{1});
  f.drain();
  REQUIRE(f.engine->book(InstrumentId{0}).is_valid());
  REQUIRE(f.engine->book(InstrumentId{1}).is_valid());
  f.ack_all_new();
  f.drain();
  REQUIRE(f.transport.count(EventType::OutCancel) == 0);
  ConnectionStateMsg cs{};
  init_header(cs, EventType::ConnectionState, InstrumentId{0}, VenueId{0});
  cs.state = ConnState::Resyncing;
  cs.channel = 0;
  f.push(cs);
  f.drain();
  CHECK_FALSE(f.engine->book(InstrumentId{0}).has_snapshot());
  CHECK(f.engine->book(InstrumentId{1}).is_valid());
  // BTCUSDT's quotes are pulled, ETHUSDT's stay.
  REQUIRE(f.transport.count(EventType::OutCancel) >= 1);
  for (std::size_t i = 0; i < f.transport.out.size(); ++i) {
    const auto& h = f.transport.at<EventHeader>(i);
    if (h.type == EventType::OutCancel) CHECK(h.instrument == InstrumentId{0});
  }
  // A venue-wide state still clears both.
  init_header(cs, EventType::ConnectionState, InstrumentId{}, VenueId{0});
  cs.state = ConnState::Disconnected;
  cs.channel = 0;
  f.push(cs);
  f.drain();
  CHECK_FALSE(f.engine->book(InstrumentId{1}).has_snapshot());
}

TEST_CASE("core.engine: direct order API, risk rejects, transport full trips the kill switch") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  auto& ctx = f.engine->context();
  NewOrderRequest r{};
  r.instrument = InstrumentId{0};
  r.side = Side::Buy;
  r.price = px("99.995");  // off tick
  r.qty = qt("0.01");
  CHECK(ctx.send(r).error() == RejectReason::InvalidTick);
  r.price = px("50");  // outside the 5 % collar
  CHECK(ctx.send(r).error() == RejectReason::PriceCollar);
  CHECK(f.engine->stats().risk_rejects == 2);
  r.price = px("99.50");
  auto id = ctx.send(r);
  REQUIRE(id);
  CHECK(f.transport.count(EventType::OutNewOrder) == 3);
  CHECK(ctx.replace(*id, px("99.60"), qt("0.01")).error() ==
        RejectReason::InvalidState);  // pending new
  f.ack_all_new();
  f.drain();
  CHECK(ctx.replace(*id, px("99.60"), qt("0.01")).error() ==
        RejectReason::VenueReject);  // no replace support
  f.transport.replace = true;
  CHECK(ctx.replace(*id, px("99.60"), qt("0.01")));
  CHECK(f.transport.count(EventType::OutReplace) == 1);
  CHECK(ctx.cancel(ClientOrderId{123}).error() == RejectReason::UnknownOrder);
  // transport full -> fatal: kill switch (requote attempt cannot be delivered)
  f.transport.full = true;
  f.push_book("100.50", "100.52", 2, true);
  f.drain();
  CHECK(f.engine->risk().killed());
  CHECK(f.engine->stats().transport_full >= 1);
  ctx.request_stop();
  CHECK(f.engine->stopped());
}

TEST_CASE("core.engine: risk and venue rejects are counted per reason") {
  // Quoting off: only the test's orders take rate-limit tokens.
  Fixture f(false, [](EngineConfig& cfg) {
    cfg.quoting_enabled = false;
    cfg.risk.orders_per_sec = 4;
    cfg.risk.burst = 4;
  });
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  auto& ctx = f.engine->context();
  NewOrderRequest r{};
  r.instrument = InstrumentId{0};
  r.side = Side::Buy;
  r.price = px("50");  // outside the 5 % collar
  r.qty = qt("0.01");
  CHECK(ctx.send(r).error() == RejectReason::PriceCollar);
  r.price = px("99.50");
  r.qty = qt("2");  // max_order_qty 1
  CHECK(ctx.send(r).error() == RejectReason::MaxOrderQty);
  r.qty = qt("0.6");
  const auto big = ctx.send(r);  // token 1
  REQUIRE(big);
  CHECK(ctx.send(r).error() == RejectReason::MaxPosition);  // 0.6 open + 0.6 > max_position 1
  // The replace path counts too.
  f.ack_all_new();
  f.drain();
  f.transport.replace = true;
  CHECK(ctx.replace(*big, px("99.60"), qt("2")).error() == RejectReason::MaxOrderQty);
  // A venue reject, delivered twice: the duplicate does not change the order and is not counted.
  r.qty = qt("0.01");
  const auto crossed = ctx.send(r);  // token 2
  REQUIRE(crossed);
  for (int i = 0; i < 2; ++i) {
    OrderRejectMsg rej{};
    init_header(rej, EventType::OrderReject, InstrumentId{0}, VenueId{0});
    rej.cl_ord_id = *crossed;
    rej.reason = RejectReason::PostOnlyWouldCross;
    rej.venue_code = -2010;
    f.push(rej);
    f.drain();
  }
  REQUIRE(ctx.send(r));  // token 3
  REQUIRE(ctx.send(r));  // token 4
  CHECK(ctx.send(r).error() == RejectReason::RateLimit);

  const EngineStats& es = f.engine->stats();
  CHECK(es.risk_rejects == 5);
  CHECK(es.risk_rejects_by_reason[RejectReason::PriceCollar] == 1);
  CHECK(es.risk_rejects_by_reason[RejectReason::MaxOrderQty] == 2);
  CHECK(es.risk_rejects_by_reason[RejectReason::MaxPosition] == 1);
  CHECK(es.risk_rejects_by_reason[RejectReason::RateLimit] == 1);
  CHECK(es.risk_rejects_by_reason.total() == es.risk_rejects);
  CHECK(es.venue_rejects == 1);
  CHECK(es.venue_rejects_by_reason[RejectReason::PostOnlyWouldCross] == 1);
  CHECK(es.venue_rejects_by_reason.total() == 1);
  const RunnerStats rs = f.engine->runner_stats();
  CHECK(rs.venue_rejects == 1);
  CHECK(format_reject_counts(rs.risk_rejects_by_reason) ==
        "MaxOrderQty 2, PriceCollar 1, MaxPosition 1, RateLimit 1");
  CHECK(format_reject_counts(rs.venue_rejects_by_reason) == "PostOnlyWouldCross 1");
}

namespace {
std::string read_from(std::FILE* f, long offset) {
  std::fflush(f);
  std::fseek(f, offset, SEEK_SET);
  std::string s;
  char buf[4096];
  std::size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
  return s;
}
std::size_t occurrences(const std::string& s, std::string_view what) {
  std::size_t n = 0;
  for (std::size_t pos = s.find(what); pos != std::string::npos; pos = s.find(what, pos + 1)) ++n;
  return n;
}
}  // namespace

TEST_CASE(
    "core.engine: risk rejects are logged once per reason per interval with a suppressed count") {
  Fixture f(false, [](EngineConfig& cfg) {
    cfg.quoting_enabled = false;
    cfg.reject_log_interval = seconds(10);
  });
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  std::FILE* out = std::tmpfile();
  REQUIRE(out != nullptr);
  Logger& lg = Logger::instance();
  const LogLevel prev_level = lg.level();
  lg.set_level(LogLevel::Info);
  lg.start(out, LogLevel::Off);
  lg.flush();  // records left by earlier tests on this thread
  const long mark = std::ftell(out);

  auto& ctx = f.engine->context();
  NewOrderRequest r{};
  r.instrument = InstrumentId{0};
  r.side = Side::Buy;
  r.price = px("99.50");
  r.qty = qt("2");
  for (int i = 0; i < 3; ++i) CHECK(ctx.send(r).error() == RejectReason::MaxOrderQty);
  r.price = px("50");
  r.qty = qt("0.01");
  CHECK(ctx.send(r).error() == RejectReason::PriceCollar);  // another reason: logged at once
  // Past the interval (with a fresh book, or the reject would be StaleMarketData).
  f.clock.advance(seconds(11));
  f.push_book("100.00", "100.02", 2, true);
  f.drain();
  r.price = px("99.50");
  r.qty = qt("2");
  CHECK(ctx.send(r).error() == RejectReason::MaxOrderQty);
  lg.flush();
  const std::string log = read_from(out, mark);
  INFO(log);
  CHECK(occurrences(log, "risk reject MaxOrderQty on new order: venue 0:BTCUSDT Buy 2 @ 99.5") ==
        2);
  CHECK(occurrences(log, "risk reject PriceCollar on new order: venue 0:BTCUSDT Buy 0.01 @ 50") ==
        1);
  CHECK(occurrences(log, "(2 more suppressed)") == 1);
  CHECK(occurrences(log, "WARN") == 3);
  // Every reject is counted, logged or not.
  CHECK(f.engine->stats().risk_rejects_by_reason[RejectReason::MaxOrderQty] == 4);
  lg.stop();
  lg.set_level(prev_level);
  std::fclose(out);
}

TEST_CASE("core.engine: reconcile marks unseen orders cancelled, holds the rest until End") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const auto& bid = f.transport.at<OutNewOrderMsg>(0);
  ReconcileMsg m{};
  init_header(m, EventType::Reconcile, InstrumentId{0}, VenueId{0});
  m.kind = ReconcileMsg::Kind::Begin;
  f.push(m);
  f.drain();
  CHECK(f.engine->reconciling());
  CHECK_FALSE(f.engine->quoting_enabled());
  CHECK(f.transport.count(EventType::OutCancel) == 0);  // the quotes hold where they rest
  m.kind = ReconcileMsg::Kind::OpenOrder;
  m.cl_ord_id = bid.cl_ord_id;
  m.venue_order_id = "VB";
  f.push(m);
  m.kind = ReconcileMsg::Kind::Position;
  m.position_qty = qt("0.003");
  m.avg_px = px("99");
  f.push(m);
  m.kind = ReconcileMsg::Kind::End;
  f.push(m);
  f.drain();
  CHECK_FALSE(f.engine->reconciling());
  CHECK(f.engine->position(InstrumentId{0}).qty == qt("0.003"));
  const std::vector<OutNewOrderMsg> sent = f.news();
  // The ask (unseen) was marked cancelled. The venue still has the bid, which is what the quotes
  // still ask for: it rests on, neither cancelled nor sent again.
  CHECK(f.engine->oms().classify(sent[1].cl_ord_id) == OrderClass::RecentlyTerminal);
  CHECK(f.state(bid.cl_ord_id) == OrderState::Live);
  CHECK(f.transport.count(EventType::OutCancel) == 0);
  // Quoting resumes at End: the ask level the snapshot freed is placed again.
  REQUIRE(sent.size() == 3);
  CHECK(sent[2].side == Side::Sell);
  CHECK(sent[2].price == px("100.12"));
  CHECK(f.engine->oms().open_count() == 2);
}

TEST_CASE("core.engine: serialize latency starts at the decision of the same event") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();  // BasicMM quotes: a strategy decision followed by a send in the same event
  const auto& serialize = f.engine->latency().histogram(LatencyInterval::Serialize);
  CHECK(serialize.count() >= 1);
  f.ack_all_new();  // working orders, so the stale pull below cancels them
  f.drain();
  const std::uint64_t after_book = serialize.count();
  const std::size_t sent_before = f.transport.count(EventType::OutCancel);
  f.clock.advance(seconds(1));  // no book updates: the stale timer pulls the quotes
  f.drain();
  REQUIRE(f.transport.count(EventType::OutCancel) > sent_before);
  // BasicMM's stale timer pulls the quotes itself: a decision of its own, measured from that timer
  // event. Before T3 was stamped at the decision, these cancels were measured from the book
  // event's T3 and read as the whole second.
  CHECK(serialize.count() > after_book);
  CHECK(serialize.percentile(1.0) < 500'000'000ULL);
}

TEST_CASE("core.engine: market data age is taken on the engine clock, not the receive stamp") {
  Fixture f(false, [](EngineConfig& cfg) { cfg.risk.stale_md = milliseconds(100); });
  auto& ctx = f.engine->context();
  NewOrderRequest r{};
  r.instrument = InstrumentId{0};
  r.side = Side::Buy;
  r.price = px("99.50");
  r.qty = qt("0.01");
  const auto stale = [&] {
    return f.engine->stats().risk_rejects_by_reason[RejectReason::StaleMarketData];
  };
  // recv_ts is the network thread's wall clock. A host clock step back (WSL2 steps 30-760 ms)
  // must not make a book the engine just consumed stale.
  f.push_book("100.00", "100.02", 1, true, Duration{} - seconds(30));
  f.drain();
  CHECK(stale() == 0);
  CHECK_FALSE(f.news().empty());  // BasicMM quoted
  CHECK(ctx.send(r).has_value());
  // A step forward must not keep a book fresh: it is stale stale_md after it was consumed.
  f.push_book("100.00", "100.02", 2, false, seconds(30));
  f.drain();
  f.clock.advance(milliseconds(150));
  const auto late = ctx.send(r);
  REQUIRE_FALSE(late.has_value());
  CHECK(late.error() == RejectReason::StaleMarketData);
  CHECK(stale() == 1);
}

TEST_CASE("core.engine: sends from a timer carry no T0 and record no tick-to-trade sample") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  f.push_book("100.00", "100.02", 2);  // same prices: no requote, the last event carries a T0
  f.drain();
  const auto& t2t = f.engine->latency().histogram(LatencyInterval::TickToTrade);
  const std::uint64_t samples = t2t.count();
  const std::size_t before = f.transport.out.size();
  f.clock.advance(seconds(1));  // the stale timer pulls the quotes
  f.drain();
  REQUIRE(f.transport.out.size() > before);
  for (std::size_t i = before; i < f.transport.out.size(); ++i) {
    const auto* h = reinterpret_cast<const EventHeader*>(f.transport.out[i].data());
    CHECK(h->type == EventType::OutCancel);
    CHECK(h->t0_cycles.v == 0);  // was the quiet book event's T0
  }
  CHECK(t2t.count() == samples);  // was a one-second tick-to-trade sample
}

TEST_CASE(
    "core.engine: commission in the base asset adjusts the position and is valued at the fill") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const auto& bid = f.transport.at<OutNewOrderMsg>(0);
  REQUIRE(bid.side == Side::Buy);
  const auto push_fill = [&](ClientOrderId id,
                             Side side,
                             const char* p,
                             const char* q,
                             const char* fee,
                             FeeAsset asset,
                             const char* exec) {
    OrderFillMsg m{};
    init_header(m, EventType::OrderFill, InstrumentId{0}, VenueId{0});
    m.cl_ord_id = id;
    m.side = side;
    m.price = px(p);
    m.qty = qt(q);
    m.cum_qty = qt(q);
    m.exec_id = exec;
    m.liquidity = Liquidity::Maker;
    m.fee = Notional::from_decimal(fee).value();
    m.fee_asset = asset;
    f.push(m);
    f.drain();
  };
  // Buy 0.01 at 99.90 paying 0.00001 base: we hold 0.00999, and the fee is 0.00001 * 99.90.
  push_fill(bid.cl_ord_id, Side::Buy, "99.90", "0.01", "0.00001", FeeAsset::Base, "b1");
  const Position& pos = f.engine->position(InstrumentId{0});
  CHECK(pos.qty == qt("0.00999"));
  CHECK(pos.fees == Notional::from_decimal("0.000999").value());
  // A quote-asset fee is booked as is and does not change the quantity.
  push_fill(ClientOrderId{0x1234}, Side::Sell, "100.10", "0.004", "0.0004", FeeAsset::Quote, "s1");
  CHECK(pos.qty == qt("0.00599"));
  CHECK(pos.fees == Notional::from_decimal("0.001399").value());
  // A fee in another asset (BNB) is counted, not booked.
  push_fill(ClientOrderId{0x1235}, Side::Sell, "100.10", "0.001", "0.00002", FeeAsset::Other, "s2");
  CHECK(pos.qty == qt("0.00499"));
  CHECK(pos.fees == Notional::from_decimal("0.001399").value());
  CHECK(f.engine->stats().unconverted_fees == 1);
  // A fee_asset outside the enum (a venue parser that left the field unset) must not decide the
  // booking: it is counted and treated as a quote amount.
  push_fill(ClientOrderId{0x1236},
            Side::Sell,
            "100.10",
            "0.001",
            "0.0001",
            static_cast<FeeAsset>(0xFF),
            "s3");
  CHECK(pos.qty == qt("0.00399"));  // the quantity is booked as reported, not rewritten
  CHECK(pos.fees == Notional::from_decimal("0.001499").value());
  CHECK(f.engine->stats().invalid_fee_assets == 1);
}

TEST_CASE("core.engine: quotes held through a reconciliation stay after End, mid unchanged") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const std::vector<OutNewOrderMsg> quoted = f.news();
  REQUIRE(quoted.size() == 2);
  f.reconcile(ReconcileMsg::Kind::Begin, ClientOrderId{}, quoted[1].cl_ord_id);
  f.drain();
  CHECK(f.transport.count(EventType::OutCancel) == 0);  // held, not pulled
  f.reconcile(ReconcileMsg::Kind::OpenOrder, quoted[0].cl_ord_id);
  f.reconcile(ReconcileMsg::Kind::OpenOrder, quoted[1].cl_ord_id);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  CHECK_FALSE(f.engine->reconciling());
  CHECK(f.engine->quoting_enabled());
  // The book has not moved and the venue has both quotes: they rest on, nothing is sent. (A pull
  // at Begin cancelled them and sent both again, identically, once the cancels were in.)
  CHECK(f.state(quoted[0].cl_ord_id) == OrderState::Live);
  CHECK(f.state(quoted[1].cl_ord_id) == OrderState::Live);
  CHECK(f.transport.count(EventType::OutCancel) == 0);
  CHECK(f.transport.count(EventType::OutNewOrder) == 2);
  CHECK(f.engine->oms().open_count() == 2);
  // The strategy's next quotes move them as usual.
  f.push_book("100.10", "100.12", 2, true);
  f.drain();
  CHECK(f.transport.count(EventType::OutCancel) == 2);
}

TEST_CASE(
    "core.engine: a fill between a reconciliation's Begin and End is booked, its level placed at "
    "End") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const std::vector<OutNewOrderMsg> quoted = f.news();
  REQUIRE(quoted.size() == 2);
  REQUIRE(quoted[0].side == Side::Buy);
  f.reconcile(ReconcileMsg::Kind::Begin, ClientOrderId{}, quoted[1].cl_ord_id);
  f.drain();
  // The bid fills while the snapshot is read in: booked at once, its level waits for End.
  f.fill(quoted[0].cl_ord_id, Side::Buy, "99.90", "0.01", "e1");
  f.drain();
  CHECK(f.engine->position(InstrumentId{0}).qty == qt("0.01"));
  CHECK(f.transport.count(EventType::OutNewOrder) == 2);
  f.reconcile(ReconcileMsg::Kind::OpenOrder, quoted[1].cl_ord_id);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  // End placed the bid's level again; the ask rested through the reconciliation (BasicMM's
  // requote after End, skewed by the new position, is what moves it: one cancel, its New waiting
  // for the ack).
  const std::vector<OutNewOrderMsg> sent = f.news();
  REQUIRE(sent.size() == 3);
  CHECK(sent[2].side == Side::Buy);
  CHECK(f.transport.count(EventType::OutCancel) == 1);
  CHECK(f.transport.at<OutCancelMsg>(f.transport.out.size() - 1).cl_ord_id == quoted[1].cl_ord_id);
}

TEST_CASE("core.engine: a reconciliation whose End does not come pulls the held quotes") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const std::vector<OutNewOrderMsg> quoted = f.news();
  REQUIRE(quoted.size() == 2);
  f.reconcile(ReconcileMsg::Kind::Begin, ClientOrderId{}, quoted[1].cl_ord_id);
  f.drain();
  f.clock.advance(milliseconds(100));
  f.push_book("100.00", "100.02", 2, true);
  f.drain();
  CHECK(f.transport.count(EventType::OutCancel) == 0);  // held
  // No End 250 ms after the Begin: the quotes the strategy cannot move come off.
  f.clock.advance(milliseconds(200));
  f.push_book("100.00", "100.02", 3, true);
  f.drain();
  CHECK(f.transport.count(EventType::OutCancel) == 2);
  CHECK(f.engine->reconciling());
  f.cancel_ack_all();
  f.drain();
  CHECK(f.transport.count(EventType::OutNewOrder) == 2);
  // The End places them again.
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  CHECK_FALSE(f.engine->reconciling());
  CHECK(f.transport.count(EventType::OutNewOrder) == 4);
}

namespace {
void push_link(Fixture& f, ConnState state, std::uint8_t link, std::uint8_t flags = 0) {
  ConnectionStateMsg cs{};
  init_header(cs, EventType::ConnectionState, InstrumentId{}, VenueId{0});
  cs.state = state;
  cs.channel = 1;
  cs.link = link;
  cs.flags = flags;
  f.push(cs);
  f.drain();
}
NewOrderRequest hedge_order() {
  NewOrderRequest r{};
  r.instrument = InstrumentId{0};
  r.side = Side::Buy;
  r.price = px("99.50");
  r.qty = qt("0.01");
  return r;
}
}  // namespace

// 12-15: a USD-M user stream died (its listenKey expired and was never renewed) while the order
// connection stayed up; the session went on for hours without seeing a fill. A venue whose user or
// order stream is down takes no new order and keeps no quote, and coming back is not enough: the
// fills it missed are known once it has reconciled.
TEST_CASE("core.engine: a venue whose user stream is down takes no order until it reconciled") {
  Fixture f(false);
  auto& ctx = f.engine->context();
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  REQUIRE(f.transport.count(EventType::OutNewOrder) == 2);
  const auto resting = ctx.send(hedge_order());
  REQUIRE(resting);
  f.ack_all_new();
  f.drain();
  // The user stream (link 0) drops: the quotes are pulled and stay pulled.
  push_link(f, ConnState::Disconnected, 0);
  CHECK(f.transport.count(EventType::OutCancel) == 2);
  f.cancel_ack_all();
  f.drain();
  f.push_book("101.00", "101.02", 2, true);
  f.drain();
  CHECK(f.transport.count(EventType::OutNewOrder) == 3);
  CHECK(ctx.send(hedge_order()).error() == RejectReason::NotReconciled);
  f.transport.replace = true;
  CHECK(ctx.replace(*resting, px("99.40"), qt("0.01")).error() == RejectReason::NotReconciled);
  f.transport.replace = false;
  CHECK_FALSE(ctx.account_usable(VenueId{0}));
  // The order connection (link 1) reconnecting does not hide the user stream still down.
  push_link(f, ConnState::Disconnected, 1);
  push_link(f, ConnState::Live, 1, ConnectionStateMsg::kReconcileFollows);
  CHECK_FALSE(ctx.account_usable(VenueId{0}));
  f.push_book("101.10", "101.12", 3, true);
  f.drain();
  CHECK(f.transport.count(EventType::OutNewOrder) == 3);
  // Both back; the reconciliation they announced has not run yet.
  push_link(f, ConnState::Live, 0, ConnectionStateMsg::kReconcileFollows);
  CHECK_FALSE(ctx.account_usable(VenueId{0}));
  CHECK(ctx.send(hedge_order()).error() == RejectReason::NotReconciled);
  f.push_book("101.20", "101.22", 4, true);
  f.drain();
  CHECK(f.transport.count(EventType::OutNewOrder) == 3);
  // Its End: orders go out again.
  f.reconcile(ReconcileMsg::Kind::Begin);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  f.push_book("101.30", "101.32", 5, true);
  f.drain();
  CHECK(f.transport.count(EventType::OutNewOrder) == 5);
  CHECK(ctx.account_usable(VenueId{0}));
  CHECK(ctx.send(hedge_order()).has_value());
}

TEST_CASE("core.engine: the End of a reconciliation begun before the return does not end it") {
  Fixture f(false);
  auto& ctx = f.engine->context();
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  push_link(f, ConnState::Disconnected, 0);
  f.reconcile(ReconcileMsg::Kind::Begin);  // asked for before the stream came back
  f.drain();
  push_link(f, ConnState::Live, 0, ConnectionStateMsg::kReconcileFollows);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  CHECK(ctx.send(hedge_order()).error() == RejectReason::NotReconciled);
  f.reconcile(ReconcileMsg::Kind::Begin);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  CHECK(ctx.send(hedge_order()).has_value());
}

// The user stream is back and its reconciliation is due when the order connection comes up for the
// first time. That announces no reconciliation of its own, and it does not cancel the one due.
TEST_CASE("core.engine: a connection's first Live does not end another's wait to reconcile") {
  Fixture f(false);
  auto& ctx = f.engine->context();
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  push_link(f, ConnState::Live, 0, ConnectionStateMsg::kReconcileFollows);
  push_link(f, ConnState::Disconnected, 0);
  push_link(f, ConnState::Live, 0, ConnectionStateMsg::kReconcileFollows);
  SUBCASE("before its Begin") {
    push_link(f, ConnState::Live, 1);
    CHECK(ctx.send(hedge_order()).error() == RejectReason::NotReconciled);
    f.reconcile(ReconcileMsg::Kind::Begin);
  }
  SUBCASE("between its Begin and its End") {
    f.reconcile(ReconcileMsg::Kind::Begin);
    f.drain();
    push_link(f, ConnState::Live, 1);
  }
  f.drain();
  CHECK(ctx.send(hedge_order()).error() == RejectReason::NotReconciled);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  CHECK(ctx.send(hedge_order()).has_value());
}

TEST_CASE("core.engine: a Live that announces no reconciliation ends the blindness at once") {
  Fixture f(false);
  auto& ctx = f.engine->context();
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  push_link(f, ConnState::Disconnected, 0);
  CHECK(ctx.send(hedge_order()).error() == RejectReason::NotReconciled);
  push_link(f, ConnState::Live, 0);
  CHECK(ctx.send(hedge_order()).has_value());
}

// An order still in flight when its venue stops cannot be cancelled then; the quote manager looks
// after its own, nothing else looks after an order the strategy sent.
TEST_CASE("core.engine: an order in flight when trading stops is cancelled once it is acked") {
  Fixture f(false);
  auto& ctx = f.engine->context();
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const auto acked = [&](ClientOrderId id) {
    OrderAckMsg a{};
    init_header(a, EventType::OrderAck, InstrumentId{0}, VenueId{0});
    a.cl_ord_id = id;
    a.venue_order_id = "V";
    f.push(a);
    f.drain();
  };
  const auto stop = [&](ControlCommand cmd, std::uint64_t arg = 0) {
    ControlMsg c{};
    init_header(c, EventType::Control, InstrumentId{}, VenueId{0});
    c.command = cmd;
    c.arg = arg;
    f.push(c);
    f.drain();
  };
  NewOrderRequest req = hedge_order();
  SUBCASE("kill switch") {
    const auto id = ctx.send(req);
    REQUIRE(id.has_value());
    stop(ControlCommand::TripKill);
    CHECK(f.state(*id) == OrderState::PendingNew);
    acked(*id);
    CHECK(f.state(*id) == OrderState::PendingCancel);
  }
  SUBCASE("venue kill") {
    const auto id = ctx.send(req);
    REQUIRE(id.has_value());
    stop(ControlCommand::TripVenueKill, static_cast<std::uint64_t>(KillReason::VenueFatal));
    acked(*id);
    CHECK(f.state(*id) == OrderState::PendingCancel);
  }
  SUBCASE("lease lost") {
    const auto id = ctx.send(req);
    REQUIRE(id.has_value());
    stop(ControlCommand::Lease, 0);
    acked(*id);
    CHECK(f.state(*id) == OrderState::PendingCancel);
  }
  SUBCASE("a replace in flight, refused after the kill") {
    const auto id = ctx.send(req);
    REQUIRE(id.has_value());
    acked(*id);
    f.transport.replace = true;
    REQUIRE(ctx.replace(*id, px("99.40"), qt("0.01")).has_value());
    REQUIRE(f.state(*id) == OrderState::PendingReplace);
    stop(ControlCommand::TripKill);
    OrderRejectMsg rej{};
    init_header(rej, EventType::OrderReject, InstrumentId{0}, VenueId{0});
    rej.cl_ord_id = f.engine->oms().get(f.engine->oms().find(*id)).pending_cl_ord_id;
    rej.reason = RejectReason::VenueReject;
    f.push(rej);
    f.drain();
    CHECK(f.state(*id) == OrderState::PendingCancel);
  }
  SUBCASE("an IOC ends by itself: no cancel") {
    req.tif = TimeInForce::Ioc;
    const auto id = ctx.send(req);
    REQUIRE(id.has_value());
    stop(ControlCommand::TripKill);
    const std::size_t cancels = f.transport.count(EventType::OutCancel);
    acked(*id);
    CHECK(f.transport.count(EventType::OutCancel) == cancels);
  }
}

// A cancel ack that names a fill books its whole quantity at the order's price; the execution then
// says the commission was paid in the base asset, so part of it never arrived.
TEST_CASE("core.engine: an execution's base-asset commission comes off the estimate it names") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const OutNewOrderMsg bid = f.news().at(0);
  REQUIRE(bid.side == Side::Buy);
  OrderCancelAckMsg gone{};
  init_header(gone, EventType::OrderCancelAck, InstrumentId{0}, VenueId{0});
  gone.cl_ord_id = bid.cl_ord_id;
  gone.cum_qty = qt("0.01");
  f.push(gone);
  f.drain();
  const Position& pos = f.engine->position(InstrumentId{0});
  REQUIRE(pos.qty == qt("0.01"));
  OrderFillMsg m{};
  init_header(m, EventType::OrderFill, InstrumentId{0}, VenueId{0});
  m.cl_ord_id = bid.cl_ord_id;
  m.side = Side::Buy;
  m.price = px("99.90");
  m.qty = qt("0.01");
  m.cum_qty = qt("0.01");
  m.exec_id = "b1";
  m.liquidity = Liquidity::Maker;
  m.fee = Notional::from_decimal("0.00001").value();
  m.fee_asset = FeeAsset::Base;
  f.push(m);
  f.drain();
  // As when the execution comes first ("fee in base" above).
  CHECK(pos.qty == qt("0.00999"));
  CHECK(pos.fees == Notional::from_decimal("0.000999").value());
  CHECK(pos.realized.is_zero());
}

// 12-15: the venue kill's cancels went out on the WS API connection, which the venue closed a few
// milliseconds later; their answers never came, and 104 orders rested for nine hours.
TEST_CASE("core.engine: a cancel the reconciliation finds still open is sent again") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const std::vector<OutNewOrderMsg> placed = f.news();
  REQUIRE(placed.size() == 2);
  push_link(f, ConnState::Disconnected, 1);  // the cancels below are lost with it
  REQUIRE(f.transport.count(EventType::OutCancel) == 2);
  CHECK(f.state(placed[0].cl_ord_id) == OrderState::PendingCancel);
  push_link(f, ConnState::Live, 1, ConnectionStateMsg::kReconcileFollows);
  f.reconcile(ReconcileMsg::Kind::Begin);
  f.reconcile(ReconcileMsg::Kind::OpenOrder, placed[0].cl_ord_id);
  f.reconcile(ReconcileMsg::Kind::OpenOrder, placed[1].cl_ord_id);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  REQUIRE(f.transport.count(EventType::OutCancel) == 4);
  const bool resent =
      f.transport.at<OutCancelMsg>(f.transport.out.size() - 2).cl_ord_id == placed[0].cl_ord_id ||
      f.transport.at<OutCancelMsg>(f.transport.out.size() - 1).cl_ord_id == placed[0].cl_ord_id;
  CHECK(resent);
  f.cancel_ack_all();
  f.drain();
  CHECK_FALSE(f.engine->oms().find(placed[0].cl_ord_id).valid());
  CHECK_FALSE(f.engine->oms().find(placed[1].cl_ord_id).valid());
  // A reconciliation that finds them gone sends nothing more.
  f.reconcile(ReconcileMsg::Kind::Begin);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  CHECK(f.transport.count(EventType::OutCancel) == 4);
}

TEST_CASE("core.engine: orders sent after the open-orders request stay tracked through End") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const ClientOrderId last_sent = f.news()[1].cl_ord_id;
  // The order channel drops: the engine pulls the quotes and the venue cancels them.
  ConnectionStateMsg cs{};
  init_header(cs, EventType::ConnectionState, InstrumentId{}, VenueId{0});
  cs.state = ConnState::Disconnected;
  cs.channel = 1;
  f.push(cs);
  f.drain();
  REQUIRE(f.transport.count(EventType::OutCancel) == 2);
  f.cancel_ack_all();
  f.drain();
  REQUIRE(f.engine->oms().open_count() == 0);
  // Back: the venue reports Live, then requests its open orders. The strategy requotes on Live;
  // those orders leave after the request, so the snapshot cannot show them.
  cs.state = ConnState::Live;
  f.push(cs);
  f.drain();
  const std::vector<OutNewOrderMsg> requoted = f.news();
  REQUIRE(requoted.size() == 4);
  f.reconcile(ReconcileMsg::Kind::Begin, ClientOrderId{}, last_sent);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  CHECK(f.engine->oms().open_count() == 2);
  CHECK(f.state(requoted[2].cl_ord_id) == OrderState::PendingNew);
  CHECK(f.state(requoted[3].cl_ord_id) == OrderState::PendingNew);
  CHECK(f.transport.count(EventType::OutNewOrder) == 4);  // nothing re-placed on top of them
  // Their acks are applied: both quotes are tracked and working, nothing is left untracked.
  f.ack_all_new();
  f.drain();
  CHECK(f.state(requoted[2].cl_ord_id) == OrderState::Live);
  CHECK(f.state(requoted[3].cl_ord_id) == OrderState::Live);
  CHECK(f.engine->stats().unknown_order_cancels == 0);
  CHECK(f.transport.count(EventType::OutCancel) == 2);
  CHECK(f.transport.count(EventType::OutNewOrder) == 4);
}

TEST_CASE("core.engine: late and unknown fills update position, fees and PnL") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const OutNewOrderMsg bid = f.news()[0];
  REQUIRE(bid.side == Side::Buy);
  ControlMsg c{};
  init_header(c, EventType::Control);
  c.command = ControlCommand::PullQuotes;  // quotes cancelled, no requote to muddy the position
  f.push(c);
  f.drain();
  f.cancel_ack_all();
  f.drain();
  REQUIRE(f.engine->oms().open_count() == 0);
  const auto push_fill = [&](ClientOrderId id,
                             Side side,
                             const char* p,
                             const char* q,
                             const char* fee,
                             FeeAsset asset,
                             const char* exec) {
    OrderFillMsg m{};
    init_header(m, EventType::OrderFill, InstrumentId{0}, VenueId{0});
    m.cl_ord_id = id;
    m.side = side;
    m.price = px(p);
    m.qty = qt(q);
    m.cum_qty = qt(q);
    m.exec_id = exec;
    m.liquidity = Liquidity::Maker;
    m.fee = Notional::from_decimal(fee).value();
    m.fee_asset = asset;
    f.push(m);
    f.drain();
  };
  // The bid filled at the venue before the cancel took effect; the fill arrives after the cancel
  // ack. Commission in the base asset: we hold 0.00999 and pay 0.00001 * 99.90.
  push_fill(bid.cl_ord_id, Side::Buy, "99.90", "0.01", "0.00001", FeeAsset::Base, "late1");
  CHECK(f.engine->oms().stats().late_fills == 1);
  const Position& pos = f.engine->position(InstrumentId{0});
  CHECK(pos.qty == qt("0.00999"));
  CHECK(pos.fees == Notional::from_decimal("0.000999").value());
  CHECK(f.engine->stats().fills == 1);
  CHECK(f.engine->runner_stats().fees_raw == pos.fees.raw);
  // A fill for an id we never issued, on an instrument we trade, is booked too.
  push_fill(ClientOrderId{0xABCD}, Side::Sell, "100.10", "0.004", "0.0004", FeeAsset::Quote, "u1");
  CHECK(pos.qty == qt("0.00599"));
  CHECK(pos.fees == Notional::from_decimal("0.001399").value());
  CHECK(f.engine->oms().stats().unknown_ids >= 1);
  // Realized PnL: 0.004 sold at 100.10 against an average cost of 99.90.
  CHECK(pos.realized.is_positive());
}

TEST_CASE("core.engine: End frees the quote manager's slots of orders the venue no longer has") {
  Fixture f(false);
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const QuoteManager& qm = f.engine->quote_manager();
  REQUIRE(qm.slot_handle(InstrumentId{0}, Side::Buy, 0).valid());
  REQUIRE(qm.slot_handle(InstrumentId{0}, Side::Sell, 0).valid());
  f.reconcile(ReconcileMsg::Kind::Begin);
  ControlMsg c{};
  init_header(c, EventType::Control);
  c.command = ControlCommand::PullQuotes;  // the operator stops quoting meanwhile: nothing resumes
  f.push(c);
  f.reconcile(ReconcileMsg::Kind::End);  // the snapshot shows neither quote
  f.drain();
  CHECK(f.engine->oms().open_count() == 0);
  CHECK_FALSE(qm.slot_handle(InstrumentId{0}, Side::Buy, 0).valid());
  CHECK_FALSE(qm.slot_handle(InstrumentId{0}, Side::Sell, 0).valid());
  CHECK(f.transport.count(EventType::OutNewOrder) == 2);
}

TEST_CASE("core.engine: drain() takes every ready event, and does nothing from inside the engine") {
  Fixture f;
  struct Reentry {
    TestEngine* engine;
    std::size_t calls = 0;
    std::size_t processed = 0;
  } re{f.engine.get()};
  // What the venue does when it refuses an order the engine is sending: its event goes to the
  // ring and the drain hook runs while the engine is still inside the event that sent the order.
  f.transport.on_send = [](void* ctx) noexcept {
    auto* r = static_cast<Reentry*>(ctx);
    ++r->calls;
    r->processed += r->engine->drain();
  };
  f.transport.on_send_ctx = &re;
  f.push_book("100.00", "100.10", 1, true);
  f.push_book("100.01", "100.11", 2);
  const std::uint64_t steps = f.engine->stats().steps;
  CHECK(f.engine->drain() == 2);
  CHECK(f.engine->stats().events == 2);
  CHECK(f.engine->stats().steps == steps);  // no step, no timers
  CHECK_FALSE(f.news().empty());
  CHECK(re.calls > 0);
  CHECK(re.processed == 0);
  CHECK(f.engine->drain() == 0);
}

TEST_CASE("core.engine: LiveTransport::set_direct hands batches to one function, no ring") {
  struct Sink {
    std::size_t messages = 0;
    std::size_t take = 64;
  } sink;
  LiveTransport t;
  MsgRing ring(1U << 16);
  REQUIRE(t.set_venue(VenueId{0}, &ring, true));
  t.set_direct(
      [](void* ctx, std::span<const EventHeader* const> batch) noexcept {
        auto* s = static_cast<Sink*>(ctx);
        const std::size_t n = std::min(batch.size(), s->take);
        s->messages += n;
        return n;
      },
      &sink);
  OutCancelMsg m{};
  init_header(m, EventType::OutCancel, InstrumentId{0}, VenueId{0});
  const EventHeader* batch[3] = {&m.hdr, &m.hdr, &m.hdr};
  CHECK(t.send(m.hdr));
  CHECK(t.send(std::span<const EventHeader* const>(batch, 3)) == 3);
  sink.take = 1;
  CHECK(t.send(std::span<const EventHeader* const>(batch, 3)) == 1);
  CHECK(sink.messages == 5);
  CHECK(t.sent() == 5);
  CHECK(t.dropped_full() == 2);
  CHECK(ring.empty_approx());
  CHECK(t.supports_replace(VenueId{0}));
}

// A max-loss trip used to re-arm the whole budget on every restart: the engine measures the limit
// against the session's PnL plus the loss carried over in the durable kill state.
TEST_CASE("core.engine: max_loss counts the pnl carried over from earlier sessions") {
  const auto run = [](bool with_carry) {
    static bool s_carry = false;
    s_carry = with_carry;
    Fixture f(true, [](EngineConfig& cfg) {
      cfg.risk.max_loss = Notional::from_decimal("0.01").value();
      if (s_carry) cfg.pnl_carry = Notional::from_decimal("-0.009").value();
    });
    f.push_book("100.00", "100.02", 1, true);
    f.drain();
    f.ack_all_new();
    f.drain();
    const auto orders = f.news();
    REQUIRE(orders.size() == 2);
    f.fill(orders[0].cl_ord_id, Side::Buy, "99.90", "0.01", "e1");  // long 0.01 at 99.90
    f.drain();
    CHECK(f.engine->position(InstrumentId{0}).qty == qt("0.01"));
    f.push_book("99.70", "99.72", 2, /*snapshot=*/true);  // mid 99.71: 0.0019 of loss
    f.drain();
    return f.engine->kill_reason();
  };
  CHECK(run(false) == KillReason::None);    // 0.0019 of 0.01 spent
  CHECK(run(true) == KillReason::MaxLoss);  // 0.009 was already gone
}

// A venue's execution replay books old fills one by one at today's marks. A position opened and
// closed while the session was down shows a loss between the two that nobody has: max_loss judges
// the replay once the reconciliation it runs ahead of has ended.
TEST_CASE("core.engine: max_loss judges an execution replay when its reconciliation ends") {
  bool awaiting = false;
  SUBCASE("before the first reconciliation") {
    awaiting = true;
  }
  SUBCASE("after a reconnect") {}
  static bool s_awaiting = false;
  s_awaiting = awaiting;
  Fixture f(false, [](EngineConfig& cfg) {
    cfg.risk.max_loss = Notional::from_decimal("0.05").value();
    if (s_awaiting) cfg.await_reconcile = 1;
  });
  f.push_book("90.00", "90.02", 1, true);
  f.drain();
  const auto replay = [&](Side side, const char* p, const char* exec) {
    OrderFillMsg m{};
    init_header(m, EventType::OrderFill, InstrumentId{0}, VenueId{0});
    m.side = side;
    m.price = px(p);
    m.qty = qt("0.01");
    m.exec_id = exec;
    m.flags = OrderFillMsg::kReplayed;
    f.push(m);
    f.drain();
  };
  replay(Side::Buy, "100.00", "r1");  // 0.0999 under water at today's mid
  CHECK_FALSE(f.engine->risk().killed());
  f.push_book("90.01", "90.03", 2, true);  // nor does a book in between judge it
  f.drain();
  CHECK_FALSE(f.engine->risk().killed());
  SUBCASE("closed by the replay") {
    replay(Side::Sell, "99.90", "r2");  // 0.001 lost for real
    f.reconcile(ReconcileMsg::Kind::Begin);
    f.reconcile(ReconcileMsg::Kind::End);
    f.drain();
    CHECK(f.engine->position(InstrumentId{0}).qty.is_zero());
    CHECK_FALSE(f.engine->risk().killed());
    // The limit is back: the same loss on a position that is held trips it.
    f.fill(ClientOrderId{0x77}, Side::Buy, "100.00", "0.01", "live");
    f.drain();
    CHECK(f.engine->kill_reason() == KillReason::MaxLoss);
  }
  SUBCASE("a loss still there at the end trips") {
    f.reconcile(ReconcileMsg::Kind::Begin);
    f.drain();
    CHECK_FALSE(f.engine->risk().killed());
    f.reconcile(ReconcileMsg::Kind::End);
    f.drain();
    CHECK(f.engine->kill_reason() == KillReason::MaxLoss);
  }
  SUBCASE("an End that does not come: judged after 10 s, unless no order can go out") {
    f.clock.advance(seconds(11));
    f.push_book("90.00", "90.02", 3, true);
    f.drain();
    CHECK(f.engine->risk().killed() == !awaiting);
  }
}

// The position a store restored is judged after the replay too: the fill that closed it may be in
// there, and a book can arrive first.
TEST_CASE("core.engine: max_loss judges a restored position once its venue has reconciled") {
  Fixture f(false, [](EngineConfig& cfg) {
    cfg.risk.max_loss = Notional::from_decimal("0.05").value();
    cfg.await_reconcile = 1;
  });
  PositionUpdateMsg p{};
  init_header(p, EventType::PositionUpdate, InstrumentId{0}, VenueId{0});
  p.qty = qt("0.01");
  p.avg_px = px("100.00");
  f.push(p);
  f.push_book("90.00", "90.02", 1, true);  // 0.0999 under water
  f.drain();
  REQUIRE(f.engine->position(InstrumentId{0}).qty == qt("0.01"));
  CHECK_FALSE(f.engine->risk().killed());
  bool closed = false;
  SUBCASE("closed while the session was down") {
    closed = true;
    OrderFillMsg m{};
    init_header(m, EventType::OrderFill, InstrumentId{0}, VenueId{0});
    m.side = Side::Sell;
    m.price = px("99.90");
    m.qty = qt("0.01");
    m.exec_id = "r1";
    m.flags = OrderFillMsg::kReplayed;
    f.push(m);
  }
  SUBCASE("still held") {}
  f.reconcile(ReconcileMsg::Kind::Begin);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
  CHECK(f.engine->risk().killed() == !closed);
}

// The fills behind a cum_qty the venue reports but never sent used to vanish: the OMS counters
// moved and the position did not.
TEST_CASE("core.engine: a reconciliation cum_qty jump is booked as a synthetic fill") {
  Fixture f;
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const auto orders = f.news();
  REQUIRE(orders.size() == 2);
  CHECK(f.engine->position(InstrumentId{0}).flat());
  f.reconcile(ReconcileMsg::Kind::Begin);
  f.drain();
  // The venue says the bid is half filled; we never saw the fill.
  f.reconcile(ReconcileMsg::Kind::OpenOrder, orders[0].cl_ord_id, std::nullopt, qt("0.005"));
  f.drain();
  CHECK(f.engine->stats().synthetic_fills == 1);
  CHECK(f.engine->position(InstrumentId{0}).qty == qt("0.005"));
  CHECK(f.engine->position(InstrumentId{0}).avg_px == orders[0].price);
  f.reconcile(ReconcileMsg::Kind::End);
  f.drain();
}

// An order whose cancel the venue keeps refusing is one the two sides disagree about: after the
// fourth refusal the engine asks that venue for a reconciliation instead of only logging it.
TEST_CASE("core.engine: repeated cancel rejects ask the venue to reconcile") {
  Fixture f;
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  f.ack_all_new();
  f.drain();
  const ClientOrderId id = f.news()[0].cl_ord_id;
  for (int i = 0; i < 4; ++i) {
    ControlMsg pull{};
    init_header(pull, EventType::Control);
    pull.command = ControlCommand::PullQuotes;
    f.push(pull);
    f.drain();
    REQUIRE(f.state(id) == OrderState::PendingCancel);
    CHECK(f.transport.count(EventType::Control) == 0);
    OrderCancelRejectMsg r{};
    init_header(r, EventType::OrderCancelReject, InstrumentId{0}, VenueId{0});
    r.cl_ord_id = id;
    r.reason = RejectReason::VenueReject;
    f.push(r);
    f.drain();
  }
  REQUIRE(f.transport.count(EventType::Control) == 1);
  CHECK(f.engine->stats().reconcile_requests == 1);
  for (std::size_t i = 0; i < f.transport.out.size(); ++i) {
    if (f.transport.at<EventHeader>(i).type != EventType::Control) continue;
    const auto& m = f.transport.at<ControlMsg>(i);
    CHECK(m.command == ControlCommand::Reconcile);
    CHECK(m.hdr.venue == VenueId{0});
  }
}

// A restart restores the position before any market data arrives. The position limit and, once
// the first book marks it, the exposure caps count it: a restart is no way around either.
TEST_CASE("core.engine: a restored position counts against the limits from the first order") {
  Fixture f(true, [](EngineConfig& cfg) {
    cfg.risk.max_gross_notional = Notional::from_decimal("150").value();
  });
  ReconcileMsg p{};
  init_header(p, EventType::Reconcile, InstrumentId{0}, VenueId{0});
  p.kind = ReconcileMsg::Kind::Position;
  p.position_qty = qt("1");  // max_position 1
  p.avg_px = px("100");
  f.push(p);
  f.drain();
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  CHECK(f.engine->position(InstrumentId{0}).qty == qt("1"));
  auto& ctx = f.engine->context();
  NewOrderRequest r{};
  r.instrument = InstrumentId{0};
  r.side = Side::Buy;
  r.price = px("99.50");
  r.qty = qt("0.1");
  const auto buy = ctx.send(r);
  REQUIRE_FALSE(buy.has_value());
  CHECK(buy.error() == RejectReason::MaxPosition);
  // The gross cap sees the restored 100 of exposure too: 0.6 more at 99.5 would pass 150.
  f.engine->risk().set_limits(
      [&] {
        RiskLimits l = f.engine->risk().limits();
        l.max_position = qt("10");
        return l;
      }(),
      Timestamp{seconds(1000).ns});
  r.qty = qt("0.6");
  const auto gross = ctx.send(r);
  REQUIRE_FALSE(gross.has_value());
  CHECK(gross.error() == RejectReason::MaxGrossNotional);
  // Reducing it is always allowed.
  r.side = Side::Sell;
  r.price = px("100.50");
  r.qty = qt("0.5");
  CHECK(ctx.send(r).has_value());
}

// Order::created was never read: a request whose ack was lost held its pool slot, its
// max_open_orders slot and its open quantity for the rest of the session.
TEST_CASE("core.engine: an order without an ack is cancelled after ack_timeout") {
  Fixture f(true, [](EngineConfig& cfg) { cfg.ack_timeout = milliseconds(500); });
  f.push_book("100.00", "100.02", 1, true);
  f.drain();
  REQUIRE(f.transport.count(EventType::OutNewOrder) == 2);
  CHECK(f.transport.count(EventType::OutCancel) == 0);
  f.clock.advance(milliseconds(200));
  f.drain();
  CHECK(f.transport.count(EventType::OutCancel) == 0);  // not old enough yet
  f.clock.advance(seconds(1));
  f.drain();
  CHECK(f.engine->stats().ack_timeouts == 2);
  CHECK(f.transport.count(EventType::OutCancel) == 2);
  CHECK(f.state(f.news()[0].cl_ord_id) == OrderState::PendingCancel);
  // The venue never had them: the cancel rejects free the slots and the open quantity.
  for (const auto& n : f.news()) {
    OrderCancelRejectMsg r{};
    init_header(r, EventType::OrderCancelReject, InstrumentId{0}, VenueId{0});
    r.cl_ord_id = n.cl_ord_id;
    r.reason = RejectReason::VenueUnknownOrder;
    f.push(r);
  }
  f.drain();
  CHECK(f.engine->oms().open_qty(InstrumentId{0}, Side::Buy) == Qty{});
}

// Replace is per venue: one venue that cannot amend in place used to turn replace off for every
// instrument the engine quoted.
TEST_CASE(
    "core.engine: quotes are replaced on a venue that supports it, cancel and new elsewhere") {
  struct Run {
    std::size_t replaces[2] = {0, 0};
    std::size_t cancels[2] = {0, 0};
  };
  const auto run = [](bool engine_replace, bool all_venues) {
    InstrumentTable table;
    for (std::uint8_t v = 0; v < 2; ++v) {
      Instrument i{};
      i.symbol = v == 0 ? "AAA" : "BBB";
      i.venue = VenueId{v};
      i.flags = Instrument::kEnabled;
      i.tick = px("0.01");
      i.lot = qt("0.001");
      i.min_qty = qt("0.001");
      i.min_notional = Notional::from_decimal("0.5").value();
      REQUIRE(table.add(i));
    }
    SimClock clock{Timestamp{seconds(1000).ns}};
    FakeTransport transport;
    transport.replace_venues = 0b01;  // venue 0 amends in place, venue 1 does not
    InlineFeed feed{1 << 20};
    BasicMM strategy;
    REQUIRE_FALSE(strategy.configure({{"half_spread_bps", "10"},
                                      {"quote_qty", "0.01"},
                                      {"max_inventory", "0.05"},
                                      {"requote_threshold_ticks", "1"},
                                      {"pull_on_stale_ms", "0"}}));
    EngineConfig cfg;
    cfg.risk.max_order_qty = qt("1");
    cfg.risk.max_position = qt("1");
    cfg.risk.max_open_orders = 16;
    cfg.risk.stale_md = seconds(5);
    cfg.risk.price_collar_bps = 500;
    cfg.quotes.min_requote_interval = Duration{};
    cfg.quotes.min_requote_ticks = 1;
    cfg.quotes.supports_replace = engine_replace;
    cfg.quotes.replace_all_venues = all_venues;
    TestEngine engine(cfg, table, clock, transport, feed, strategy);
    engine.warm_up();
    engine.start();
    const auto book = [&](std::uint32_t inst, const char* bid, const char* ask, std::uint64_t seq) {
      std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
      REQUIRE(p != nullptr);
      auto* d = reinterpret_cast<BookDeltaMsg*>(p);
      init_header(*d,
                  EventType::BookSnapshot,
                  InstrumentId{inst},
                  VenueId{static_cast<std::uint8_t>(inst)},
                  BookDeltaMsg::size_for(1, 1));
      d->hdr.flags |= EventHeader::kSnapshot;
      d->hdr.recv_ts = d->hdr.exch_ts = clock.now();
      d->bid_count = d->ask_count = 1;
      d->last_update_id = seq;
      d->levels()[0] = Level{px(bid), qt("5")};
      d->levels()[1] = Level{px(ask), qt("5")};
      feed.commit();
    };
    const auto drain = [&] {
      while (engine.step() > 0) {
      }
    };
    book(0, "100.00", "100.02", 1);
    book(1, "200.00", "200.02", 1);
    drain();
    REQUIRE(transport.count(EventType::OutNewOrder) == 4);
    for (const auto& m : transport.out) {
      if (reinterpret_cast<const EventHeader*>(m.data())->type != EventType::OutNewOrder) continue;
      const auto& n = *reinterpret_cast<const OutNewOrderMsg*>(m.data());
      OrderAckMsg a{};
      init_header(a, EventType::OrderAck, n.hdr.instrument, n.hdr.venue);
      a.cl_ord_id = n.cl_ord_id;
      a.venue_order_id = "V";
      a.hdr.recv_ts = clock.now();
      REQUIRE(feed.push(a.hdr));
    }
    drain();
    transport.out.clear();
    book(0, "100.03", "100.05", 2);  // both mids move 3 ticks
    book(1, "200.03", "200.05", 2);
    drain();
    Run r;
    for (const auto& m : transport.out) {
      const auto* h = reinterpret_cast<const EventHeader*>(m.data());
      REQUIRE(h->instrument.value < 2);
      CHECK(h->venue.value == h->instrument.value);
      if (h->type == EventType::OutReplace) ++r.replaces[h->instrument.value];
      if (h->type == EventType::OutCancel) ++r.cancels[h->instrument.value];
    }
    CHECK(engine.quote_manager().replaces(InstrumentId{0}) == (engine_replace && !all_venues));
    CHECK_FALSE(engine.quote_manager().replaces(InstrumentId{1}));
    return r;
  };
  const Run per_venue = run(true, false);
  CHECK(per_venue.replaces[0] == 2);
  CHECK(per_venue.cancels[0] == 0);
  CHECK(per_venue.replaces[1] == 0);
  CHECK(per_venue.cancels[1] == 2);  // the News follow the cancel acks
  // [engine] supports_replace = false still turns it off everywhere.
  const Run off = run(false, false);
  CHECK(off.replaces[0] + off.replaces[1] == 0);
  CHECK(off.cancels[0] == 2);
  CHECK(off.cancels[1] == 2);
  // The engine before replace was per venue (a replay of its journals).
  const Run old = run(true, true);
  CHECK(old.replaces[0] + old.replaces[1] == 0);
  CHECK(old.cancels[0] == 2);
}

// A venue that refuses an order priced outside a band around a reference that lags the market, as
// Binance's PERCENT_PRICE does around its average price: during a fast move the quotes leave the
// band and every requote is refused for its price until the reference catches up. The side backs
// off instead of resending on every book update, and quotes again once the price is back inside.
TEST_CASE("core.engine: a side the venue refuses for its price band backs off, then quotes again") {
  for (const bool replace : {false, true}) {
    CAPTURE(replace);
    Fixture f(false, nullptr, false, replace);
    double ref = 100.0;             // the venue's reference price
    constexpr double kBand = 0.01;  // 1 %
    std::size_t seen = 0;           // outbound messages the venue has answered
    std::size_t attempts = 0;       // News and Replaces the venue saw
    std::size_t refused = 0;
    const auto outside = [&](Price p) {
      const double x = static_cast<double>(p.raw) / static_cast<double>(px("1").raw);
      return x > ref * (1 + kBand) || x < ref * (1 - kBand);
    };
    const auto venue = [&] {
      for (; seen < f.transport.out.size(); ++seen) {
        const auto* h = reinterpret_cast<const EventHeader*>(f.transport.out[seen].data());
        ClientOrderId id{};
        Price price{};
        if (h->type == EventType::OutNewOrder) {
          id = f.transport.at<OutNewOrderMsg>(seen).cl_ord_id;
          price = f.transport.at<OutNewOrderMsg>(seen).price;
        } else if (h->type == EventType::OutReplace) {
          id = f.transport.at<OutReplaceMsg>(seen).cl_ord_id;
          price = f.transport.at<OutReplaceMsg>(seen).price;
        } else if (h->type == EventType::OutCancel) {
          OrderCancelAckMsg a{};
          init_header(a, EventType::OrderCancelAck, InstrumentId{0}, VenueId{0});
          a.cl_ord_id = f.transport.at<OutCancelMsg>(seen).cl_ord_id;
          f.push(a);
          continue;
        } else {
          continue;
        }
        ++attempts;
        if (outside(price)) {
          ++refused;
          OrderRejectMsg r{};
          init_header(r, EventType::OrderReject, InstrumentId{0}, VenueId{0});
          r.cl_ord_id = id;
          r.reason = RejectReason::PriceCollar;
          r.venue_code = -1013;
          f.push(r);
        } else {
          OrderAckMsg a{};
          init_header(a, EventType::OrderAck, InstrumentId{0}, VenueId{0});
          a.cl_ord_id = id;
          a.venue_order_id = "V";
          f.push(a);
        }
      }
    };
    std::uint64_t seq = 1;
    const auto tick = [&](double mid) {
      char bid[32];
      char ask[32];
      std::snprintf(bid, sizeof bid, "%.2f", mid - 0.01);
      std::snprintf(ask, sizeof ask, "%.2f", mid + 0.01);
      f.push_book(bid, ask, seq, true);
      ++seq;
      // The venue answers within the millisecond.
      for (int i = 0; i < 4; ++i) {
        f.drain();
        venue();
      }
      f.clock.advance(milliseconds(1));
    };
    tick(100.0);
    REQUIRE(refused == 0);
    REQUIRE(f.engine->oms().open_count() == 2);

    // 1.4 s of a move from 100 to 114, a tick a millisecond; the reference stays behind.
    double mid = 100.0;
    for (int ms = 0; ms < 1400; ++ms) tick(mid += 0.01);
    // Both sides leave the band about 100 ms in. Resent on every requote, that was some 1300
    // refusals a side; backing off 1 s, then 2 s, it is two.
    CHECK(refused >= 2);
    CHECK(refused <= 4);
    CHECK(attempts > 100);  // the requotes before the band was left went out
    if (replace) CHECK(f.transport.count(EventType::OutReplace) > 0);

    // The move is over and the reference catches up: the first attempt after the backoff is taken.
    ref = mid;
    for (int ms = 0; ms < 3000; ++ms) tick(mid);
    CHECK(refused <= 4);
    std::size_t working = 0;
    f.engine->oms().for_each_open_order([&](Handle<Order>, const Order& o) {
      working += o.is_working() && !outside(o.price) ? 1U : 0U;
    });
    CHECK(working == 2);
    CHECK(f.engine->quote_manager().stats().reject_backoffs == refused);
  }
}

namespace {
// Quotes 5 ticks either side of a fair value the test sets (a leading venue's price, say), on a
// book update after the fair value moved; never otherwise.
struct LeadQuoter {
  Price fair = px("100.00");
  Price quoted{};
  template <class Ctx, class Book>
  void on_book(Ctx& ctx, InstrumentId id, const Book&) noexcept {
    if (fair == quoted) return;
    quoted = fair;
    DesiredQuotes q;
    static_cast<void>(q.bid(fair - px("0.05"), qt("0.01")));
    static_cast<void>(q.ask(fair + px("0.05"), qt("0.01")));
    static_cast<void>(ctx.set_quotes(id, q));
  }
};
}  // namespace

// The live case: the fair value runs ahead of the instrument's own book during a fast move, so the
// engine's price collar ([risk] price_collar_bps, from the book's mid) refuses every requote. The
// side backs off instead of asking again on every book update, and quotes again once the book has
// caught up, though the strategy asks for nothing new.
TEST_CASE("core.engine: a side the price collar refuses backs off, then quotes again") {
  for (const bool replace : {false, true}) {
    CAPTURE(replace);
    InstrumentTable table = make_table();
    SimClock clock{Timestamp{seconds(1000).ns}};
    FakeTransport transport;
    transport.replace = replace;
    InlineFeed feed{1 << 20};
    LeadQuoter strategy;
    EngineConfig cfg;
    cfg.risk.max_order_qty = qt("1");
    cfg.risk.max_position = qt("1");
    cfg.risk.max_open_orders = 8;
    cfg.risk.stale_md = seconds(5);
    cfg.risk.price_collar_bps = 50;
    cfg.quotes.min_requote_interval = Duration{};
    cfg.quotes.min_requote_ticks = 1;
    cfg.quotes.supports_replace = replace;
    Engine<LeadQuoter, SimClock, FakeTransport, InlineFeed> engine(
        cfg, table, clock, transport, feed, strategy);
    engine.warm_up();
    engine.start();

    std::size_t seen = 0;
    const auto venue = [&] {  // takes every order, replace and cancel
      for (; seen < transport.out.size(); ++seen) {
        const auto* h = reinterpret_cast<const EventHeader*>(transport.out[seen].data());
        if (h->type == EventType::OutCancel) {
          OrderCancelAckMsg a{};
          init_header(a, EventType::OrderCancelAck, InstrumentId{0}, VenueId{0});
          a.cl_ord_id = transport.at<OutCancelMsg>(seen).cl_ord_id;
          a.hdr.recv_ts = clock.now();
          REQUIRE(feed.push(a.hdr));
          continue;
        }
        if (h->type != EventType::OutNewOrder && h->type != EventType::OutReplace) continue;
        OrderAckMsg a{};
        init_header(a, EventType::OrderAck, InstrumentId{0}, VenueId{0});
        a.cl_ord_id = h->type == EventType::OutNewOrder
                          ? transport.at<OutNewOrderMsg>(seen).cl_ord_id
                          : transport.at<OutReplaceMsg>(seen).cl_ord_id;
        a.venue_order_id = "V";
        a.hdr.recv_ts = clock.now();
        REQUIRE(feed.push(a.hdr));
      }
    };
    std::uint64_t seq = 1;
    const auto tick = [&](double mid) {
      char bid[32];
      char ask[32];
      std::snprintf(bid, sizeof bid, "%.2f", mid - 0.01);
      std::snprintf(ask, sizeof ask, "%.2f", mid + 0.01);
      std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
      REQUIRE(p != nullptr);
      auto* d = reinterpret_cast<BookDeltaMsg*>(p);
      init_header(
          *d, EventType::BookSnapshot, InstrumentId{0}, VenueId{0}, BookDeltaMsg::size_for(1, 1));
      d->hdr.flags |= EventHeader::kSnapshot;
      d->hdr.recv_ts = d->hdr.exch_ts = clock.now();
      d->bid_count = d->ask_count = 1;
      d->last_update_id = seq++;
      d->levels()[0] = Level{px(bid), qt("5")};
      d->levels()[1] = Level{px(ask), qt("5")};
      feed.commit();
      for (int i = 0; i < 4; ++i) {
        while (engine.step() > 0) {
        }
        venue();
      }
      clock.advance(milliseconds(1));
    };
    const auto collar_rejects = [&] {
      return engine.stats().risk_rejects_by_reason[RejectReason::PriceCollar];
    };
    tick(100.0);
    REQUIRE(engine.oms().open_count() == 2);

    // 1.4 s: the fair value climbs from 100 to 114, a tick a millisecond; the book stays at 100.
    for (int ms = 0; ms < 1400; ++ms) {
      strategy.fair = strategy.fair + px("0.01");
      tick(100.0);
    }
    // Both sides leave the 50 bps collar about 55 ms in. Asked for again on every book update, that
    // was some 2700 refusals; backing off 1 s, then 2 s, it is one or two a side.
    CHECK(collar_rejects() >= 1);
    CHECK(collar_rejects() <= 4);
    if (replace) CHECK(transport.count(EventType::OutReplace) > 0);

    // The book catches up and stays; the strategy asks for nothing new, its quotes go out once the
    // backoff ends.
    for (int ms = 0; ms < 3000; ++ms) tick(114.0);
    CHECK(collar_rejects() <= 4);
    std::size_t working = 0;
    engine.oms().for_each_open_order([&](Handle<Order>, const Order& o) {
      working += o.is_working() && (o.price == px("113.95") || o.price == px("114.05")) ? 1U : 0U;
    });
    CHECK(working == 2);
  }
}
