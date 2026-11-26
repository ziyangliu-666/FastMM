// An instrument's life in the table: the strategy's ctx.admit and ctx.retire, the operator's
// SetTier and Retire, the venue's halts, and [engine] expiry_pull_s. A retire holds the instrument
// reduce-only and cancels what adds; once nothing is left to trade it is Known and the strategy
// hears Retired; an expiring instrument retires by itself and is Gone past its expiry. A replay of
// the journal goes through the same steps.
#include "test_support.hpp"

#include "fastmm/core/engine.hpp"
#include "fastmm/core/journal.hpp"
#include "fastmm/sim/journal_feed.hpp"
#include "fastmm/sim/replay_transport.hpp"
#include "fastmm/sim/sim_driver.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace fastmm;
using fastmm::test::tmp_dir;

namespace {

Price px(const char* s) {
  return Price::from_decimal(s).value();
}
Qty qt(const char* s) {
  return Qty::from_decimal(s).value();
}

constexpr VenueId kVenue{0};
constexpr InstrumentId kBtc{0};
constexpr InstrumentId kOpt{1};
constexpr Timestamp kStart{1'700'000'000'000'000'000LL};
constexpr std::int64_t kExpiry = kStart.ns + seconds(600).ns;

InstrumentTable make_table() {
  InstrumentTable t;
  Instrument i{};
  i.symbol = "BTCUSDT";
  i.base = "BTC";
  i.quote = "USDT";
  i.venue = kVenue;
  i.asset_class = AssetClass::Spot;
  i.flags = Instrument::kEnabled;
  i.tick = px("0.01");
  i.lot = qt("0.001");
  i.min_qty = qt("0.001");
  REQUIRE(t.add(i));
  i.symbol = "BTC-FUT";
  i.asset_class = AssetClass::Future;
  i.expiry_ns = kExpiry;
  REQUIRE(t.add(i));
  return t;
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
  [[nodiscard]] bool supports_replace(VenueId) const noexcept { return false; }
  template <class M>
  [[nodiscard]] std::vector<M> all(EventType t) const {
    std::vector<M> v;
    for (const auto& m : out) {
      const auto* h = reinterpret_cast<const EventHeader*>(m.data());
      if (h->type == t) v.push_back(*reinterpret_cast<const M*>(h));
    }
    return v;
  }
};

// Quotes both sides on every book it may quote; records what on_instrument told it.
struct Retirer {
  std::vector<std::pair<InstrumentId, InstrumentEvent>> events;
  static std::string_view name() noexcept { return "retirer"; }
  template <class Ctx, class Book>
  void on_book(Ctx& ctx, InstrumentId id, const Book& b) noexcept {
    if (!b.is_valid()) return;
    DesiredQuotes q;
    q.bid(b.best_bid().price, qt("0.010"));
    q.ask(b.best_ask().price, qt("0.010"));
    static_cast<void>(ctx.set_quotes(id, q));
  }
  template <class Ctx>
  void on_instrument(Ctx& ctx, InstrumentId id, const InstrumentEvent& e) noexcept {
    events.emplace_back(id, e);
    // An expiring instrument cannot be admitted again.
    if (e.kind == InstrumentEvent::Kind::Expiring) CHECK_FALSE(ctx.admit(id, Tier::Quoted));
  }
  [[nodiscard]] std::vector<InstrumentEvent::Kind> kinds() const {
    std::vector<InstrumentEvent::Kind> v;
    for (const auto& [id, e] : events) v.push_back(e.kind);
    return v;
  }
};

EngineConfig make_config(Duration expiry_pull = {}) {
  EngineConfig cfg;
  cfg.fees = FeeTable::from_bps(0, 0);
  cfg.risk.max_open_orders = 100;
  cfg.quotes.min_requote_interval = Duration{};
  cfg.session_epoch = 1;
  cfg.expiry_pull = expiry_pull;
  return cfg;
}

// Inputs, for the rig and the journaled session alike.
template <class Push>
void book(Push&& push, InstrumentId id, const char* bid, const char* ask) {
  alignas(64) std::byte buf[BookDeltaMsg::size_for(1, 1)] = {};
  auto* d = reinterpret_cast<BookDeltaMsg*>(buf);
  init_header(*d, EventType::BookSnapshot, id, kVenue, BookDeltaMsg::size_for(1, 1));
  d->hdr.flags |= EventHeader::kSnapshot;
  d->bid_count = d->ask_count = 1;
  d->last_update_id = 1;
  d->levels()[0] = Level{px(bid), qt("5")};
  d->levels()[1] = Level{px(ask), qt("5")};
  push(d->hdr);
}
template <class Push>
void control(Push&& push, ControlCommand c, InstrumentId id, std::uint64_t arg = 0) {
  ControlMsg m{};
  init_header(m, EventType::Control, id, kVenue);
  m.command = c;
  m.arg = arg;
  push(m.hdr);
}
template <class Push>
void ack(Push&& push, InstrumentId id, ClientOrderId cl) {
  OrderAckMsg a{};
  init_header(a, EventType::OrderAck, id, kVenue);
  a.cl_ord_id = cl;
  a.venue_order_id = FixedString<40>(std::to_string(cl.value).c_str());
  push(a.hdr);
}
template <class Push>
void cancel_ack(Push&& push, InstrumentId id, ClientOrderId cl) {
  OrderCancelAckMsg c{};
  init_header(c, EventType::OrderCancelAck, id, kVenue);
  c.cl_ord_id = cl;
  push(c.hdr);
}
template <class Push>
void fill(Push&& push,
          InstrumentId id,
          ClientOrderId cl,
          Side side,
          const char* price,
          const char* qty,
          std::uint32_t exec) {
  OrderFillMsg m{};
  init_header(m, EventType::OrderFill, id, kVenue);
  m.cl_ord_id = cl;
  m.side = side;
  m.price = px(price);
  m.qty = qt(qty);
  m.exec_id = FixedString<40>(std::to_string(exec).c_str());
  push(m.hdr);
}
template <class Push>
void status(Push&& push, InstrumentId id, TradingStatus s) {
  InstrumentRulesMsg m{};
  init_header(m, EventType::InstrumentRules, id, kVenue);
  m.status = s;
  m.changed = InstrumentRulesMsg::kStatus;
  push(m.hdr);
}

struct Rig {
  using E = Engine<Retirer, SimClock, Transport, InlineFeed>;
  InstrumentTable table = make_table();
  SimClock clock{kStart};
  Transport transport;
  InlineFeed feed{1 << 20};
  Retirer strategy;
  std::unique_ptr<E> engine;
  std::uint32_t execs = 0;

  explicit Rig(const EngineConfig& cfg = make_config()) {
    engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy);
    engine->warm_up();
    engine->start();
    drain();
  }
  void drain() {
    while (engine->step() > 0) {
    }
  }
  void push(EventHeader& h) {
    h.recv_ts = clock.now();
    REQUIRE(feed.push(h));
    drain();
  }
  auto pusher() {
    return [this](EventHeader& h) { push(h); };
  }
  void tick(Duration d) {
    clock.advance(d);
    drain();
  }
  // Acks every new order not acked yet.
  void ack_all() {
    for (const OutNewOrderMsg& n : transport.all<OutNewOrderMsg>(EventType::OutNewOrder)) {
      const Handle<Order> h = engine->oms().find(n.cl_ord_id);
      if (h.valid() && engine->oms().is_live(h) &&
          engine->oms().get(h).state == OrderState::PendingNew)
        ack(pusher(), n.hdr.instrument, n.cl_ord_id);
    }
  }
  // Acks every cancel sent so far whose order is still open.
  void cancel_ack_all() {
    for (const OutCancelMsg& c : transport.all<OutCancelMsg>(EventType::OutCancel)) {
      const Handle<Order> h = engine->oms().find(c.cl_ord_id);
      if (h.valid() && engine->oms().is_live(h))
        cancel_ack(pusher(), c.hdr.instrument, c.cl_ord_id);
    }
  }
  std::size_t cancels() const { return transport.all<OutCancelMsg>(EventType::OutCancel).size(); }
};

NewOrderRequest limit(InstrumentId id, Side side, const char* price, const char* qty) {
  NewOrderRequest q{};
  q.instrument = id;
  q.side = side;
  q.type = OrderType::Limit;
  q.price = px(price);
  q.qty = qt(qty);
  return q;
}

}  // namespace

TEST_CASE("sim.retire: a flat instrument retires once its orders are gone") {
  Rig r;
  book(r.pusher(), kBtc, "100.00", "100.02");
  r.ack_all();
  REQUIRE(r.engine->oms().open_count(kBtc) == 2);
  auto& ctx = r.engine->context();
  CHECK(ctx.max_instruments() == 2);

  CHECK(ctx.retire(kBtc));
  CHECK(ctx.retiring(kBtc));
  CHECK(ctx.reduce_only(kBtc));
  CHECK(ctx.tier(kBtc) == Tier::Quoted);  // until it is done
  CHECK(r.cancels() == 2);                // flat: both sides add
  CHECK(r.engine->stats().retires == 1);
  r.tick(milliseconds(300));
  CHECK(ctx.retiring(kBtc));  // the cancels are not acked yet
  CHECK(r.strategy.events.empty());

  r.cancel_ack_all();
  r.tick(milliseconds(300));
  CHECK_FALSE(ctx.retiring(kBtc));
  CHECK_FALSE(ctx.reduce_only(kBtc));
  CHECK(ctx.tier(kBtc) == Tier::Known);
  CHECK_FALSE(r.engine->quoting_enabled(kBtc));
  CHECK(r.engine->market_data_level(kBtc) == MdLevel::None);
  CHECK(r.engine->stats().retired == 1);
  REQUIRE(r.strategy.events.size() == 1);
  CHECK(r.strategy.events[0].first == kBtc);
  CHECK(r.strategy.events[0].second.kind == InstrumentEvent::Kind::Retired);
  CHECK(r.strategy.events[0].second.from == Tier::Quoted);
  CHECK(r.strategy.events[0].second.tier == Tier::Known);

  // Known: no quotes, no orders; admit brings it back.
  CHECK_FALSE(ctx.send(limit(kBtc, Side::Buy, "99", "0.010")).has_value());
  CHECK(ctx.admit(kBtc, Tier::Quoted));
  CHECK(ctx.tier(kBtc) == Tier::Quoted);
  CHECK(r.strategy.events.size() == 1);  // the strategy's own admit is not reported back
  CHECK(ctx.send(limit(kBtc, Side::Buy, "99", "0.010")).has_value());
}

TEST_CASE("sim.retire: a position is worked off reduce-only before the instrument retires") {
  Rig r;
  book(r.pusher(), kBtc, "100.00", "100.02");
  r.ack_all();
  fill(r.pusher(), kBtc, ClientOrderId{0xF00D}, Side::Buy, "100.00", "0.500", ++r.execs);
  auto& ctx = r.engine->context();
  REQUIRE(ctx.position(kBtc).qty == qt("0.500"));
  const std::size_t before = r.cancels();

  // A tier below Quoted does not stop the retire's reducing orders.
  CHECK(ctx.admit(kBtc, Tier::Watched));
  r.cancel_ack_all();
  CHECK(ctx.retire(kBtc));
  CHECK(ctx.send(limit(kBtc, Side::Buy, "99", "0.010")).error() == RejectReason::ReduceOnly);
  const auto sell = ctx.send(limit(kBtc, Side::Sell, "100.02", "0.500"));
  REQUIRE(sell.has_value());
  CHECK(r.cancels() >= before);
  r.ack_all();
  r.tick(seconds(1));
  CHECK(ctx.retiring(kBtc));  // the position is still there

  fill(r.pusher(), kBtc, *sell, Side::Sell, "100.02", "0.500", ++r.execs);
  CHECK(ctx.position(kBtc).qty.is_zero());
  r.tick(milliseconds(300));
  CHECK_FALSE(ctx.retiring(kBtc));
  CHECK(ctx.tier(kBtc) == Tier::Known);
  REQUIRE_FALSE(r.strategy.events.empty());
  CHECK(r.strategy.events.back().second.kind == InstrumentEvent::Kind::Retired);
  CHECK(r.strategy.events.back().second.from == Tier::Watched);
}

TEST_CASE("sim.retire: an order left after the position is gone is cancelled") {
  Rig r;
  fill(r.pusher(), kBtc, ClientOrderId{0xF00D}, Side::Buy, "100.00", "0.500", ++r.execs);
  auto& ctx = r.engine->context();
  CHECK(ctx.retire(kBtc));
  const auto sell = ctx.send(limit(kBtc, Side::Sell, "100.02", "0.500"));
  REQUIRE(sell.has_value());
  CHECK(ctx.send(limit(kBtc, Side::Sell, "100.05", "0.100")).error() == RejectReason::ReduceOnly);
  r.ack_all();
  // The position goes elsewhere (a fill of an order the engine did not send): the sell adds now.
  fill(r.pusher(), kBtc, ClientOrderId{0xBEEF}, Side::Sell, "100.00", "0.500", ++r.execs);
  CHECK(ctx.position(kBtc).qty.is_zero());
  const std::size_t before = r.cancels();
  r.tick(milliseconds(300));
  CHECK(r.cancels() == before + 1);
  CHECK(ctx.retiring(kBtc));
  r.cancel_ack_all();
  r.tick(milliseconds(300));
  CHECK_FALSE(ctx.retiring(kBtc));
  CHECK(ctx.tier(kBtc) == Tier::Known);
}

TEST_CASE("sim.retire: admit and the operator's tier call a retire off") {
  Rig r;
  fill(r.pusher(), kBtc, ClientOrderId{0xF00D}, Side::Buy, "100.00", "0.500", ++r.execs);
  auto& ctx = r.engine->context();
  control(r.pusher(), ControlCommand::Retire, kBtc);
  CHECK(ctx.retiring(kBtc));
  CHECK(ctx.reduce_only(kBtc));
  control(r.pusher(), ControlCommand::SetTier, kBtc, static_cast<std::uint64_t>(Tier::Quoted));
  CHECK_FALSE(ctx.retiring(kBtc));
  CHECK_FALSE(ctx.reduce_only(kBtc));
  CHECK(ctx.tier(kBtc) == Tier::Quoted);
  CHECK(ctx.send(limit(kBtc, Side::Buy, "99", "0.010")).has_value());

  CHECK(ctx.retire(kBtc));
  CHECK(ctx.admit(kBtc, Tier::Watched));
  CHECK_FALSE(ctx.retiring(kBtc));
  CHECK(ctx.tier(kBtc) == Tier::Watched);
  CHECK(ctx.send(limit(kBtc, Side::Sell, "101", "0.010")).error() ==
        RejectReason::InstrumentDisabled);
  r.tick(seconds(1));
  CHECK(r.engine->stats().retired == 0);
  CHECK_FALSE(ctx.retire(InstrumentId{7}));
  CHECK_FALSE(ctx.admit(InstrumentId{7}, Tier::Quoted));
}

TEST_CASE("sim.retire: the venue's halt and resumption reach on_instrument") {
  Rig r;
  status(r.pusher(), kBtc, TradingStatus::Halted);
  status(r.pusher(), kBtc, TradingStatus::Halted);  // no change: no event
  status(r.pusher(), kBtc, TradingStatus::Trading);
  using K = InstrumentEvent::Kind;
  CHECK(r.strategy.kinds() == std::vector<K>{K::Halted, K::Resumed});
  CHECK(r.strategy.events[0].second.status == TradingStatus::Halted);
  CHECK(r.strategy.events[1].second.status == TradingStatus::Trading);
}

TEST_CASE("sim.retire: an expiring instrument retires itself and is gone past its expiry") {
  Rig r(make_config(seconds(120)));
  auto& ctx = r.engine->context();
  book(r.pusher(), kOpt, "100.00", "100.02");
  r.ack_all();
  REQUIRE(r.engine->oms().open_count(kOpt) == 2);
  r.tick(seconds(400));  // 200 s before the expiry: nothing yet
  CHECK(r.strategy.events.empty());
  CHECK(ctx.tier(kOpt) == Tier::Quoted);

  r.tick(seconds(81));  // 119 s before it
  using K = InstrumentEvent::Kind;
  CHECK(r.strategy.kinds() == std::vector<K>{K::Expiring});
  CHECK(ctx.retiring(kOpt));
  CHECK(r.engine->stats().expiries == 1);
  CHECK_FALSE(ctx.admit(kOpt, Tier::Quoted));  // expiring
  CHECK(ctx.tier(kBtc) == Tier::Quoted);       // no expiry: untouched
  r.cancel_ack_all();
  r.tick(milliseconds(300));
  CHECK(r.strategy.kinds() == std::vector<K>{K::Expiring, K::Retired});
  CHECK(ctx.tier(kOpt) == Tier::Known);
  CHECK_FALSE(ctx.gone(kOpt));

  r.tick(seconds(120));  // past the expiry
  CHECK(r.strategy.kinds() == std::vector<K>{K::Expiring, K::Retired, K::Gone});
  CHECK(ctx.gone(kOpt));
  CHECK(r.engine->stats().instruments_gone == 1);
  CHECK_FALSE(ctx.admit(kOpt, Tier::Watched));
  CHECK_FALSE(ctx.retire(kOpt));
  CHECK(r.engine->instruments().size() == 2);  // the id stays
}

TEST_CASE("sim.retire: an instrument held past its expiry is gone once it settles") {
  Rig r(make_config(seconds(60)));
  auto& ctx = r.engine->context();
  fill(r.pusher(), kOpt, ClientOrderId{0xF00D}, Side::Buy, "100.00", "1", ++r.execs);
  r.tick(seconds(610));
  using K = InstrumentEvent::Kind;
  CHECK(r.strategy.kinds() == std::vector<K>{K::Expiring});
  CHECK(ctx.retiring(kOpt));
  CHECK_FALSE(ctx.gone(kOpt));
  // The venue settles it: a fill that closes the position.
  fill(r.pusher(), kOpt, ClientOrderId{0xBEEF}, Side::Sell, "101.00", "1", ++r.execs);
  r.tick(milliseconds(300));
  CHECK(r.strategy.kinds() == std::vector<K>{K::Expiring, K::Retired, K::Gone});
  CHECK(ctx.gone(kOpt));
}

TEST_CASE("sim.retire: without expiry_pull_s an expiry changes nothing") {
  Rig r;
  r.tick(seconds(700));
  CHECK(r.strategy.events.empty());
  CHECK(r.engine->context().tier(kOpt) == Tier::Quoted);
  CHECK_FALSE(r.engine->context().gone(kOpt));
}

TEST_CASE("sim.retire: a replay of the journal retires and expires the same") {
  const auto path = (tmp_dir() / "retire.fmj").string();
  const InstrumentTable instruments = make_table();
  const EngineConfig cfg = make_config(seconds(120));
  std::vector<InstrumentEvent::Kind> live_kinds;
  {
    MsgRing ring(1 << 22);
    JournalSessionInfo info;
    info.strategy = "retirer";
    info.instruments = &instruments;
    info.has_session = true;
    info.session_epoch = 1;
    JournalFileWriter fw(ring, path, info);
    REQUIRE(fw.ok());
    SimClock clock(kStart);
    Transport transport;
    InlineFeed feed(1 << 20);
    Retirer strategy;
    Engine<Retirer, SimClock, Transport, InlineFeed> engine(
        cfg, instruments, clock, transport, feed, strategy, &ring);
    engine.warm_up();
    engine.start();
    const auto push = [&](EventHeader& h) {
      h.recv_ts = clock.now();
      REQUIRE(feed.push(h));
      while (engine.step() > 0) {
      }
      fw.drain_once();
    };
    const auto tick = [&](Duration d) {
      clock.advance(d);
      while (engine.step() > 0) {
      }
      fw.drain_once();
    };
    tick(Duration{});
    book(push, kBtc, "100.00", "100.02");
    book(push, kOpt, "100.00", "100.02");
    for (const OutNewOrderMsg& n : transport.all<OutNewOrderMsg>(EventType::OutNewOrder))
      ack(push, n.hdr.instrument, n.cl_ord_id);
    tick(milliseconds(100));
    control(push, ControlCommand::Retire, kBtc);
    tick(milliseconds(100));
    for (const OutCancelMsg& c : transport.all<OutCancelMsg>(EventType::OutCancel))
      cancel_ack(push, c.hdr.instrument, c.cl_ord_id);
    tick(seconds(500));  // kOpt expiring
    for (const OutCancelMsg& c : transport.all<OutCancelMsg>(EventType::OutCancel)) {
      if (c.hdr.instrument == kOpt) cancel_ack(push, c.hdr.instrument, c.cl_ord_id);
    }
    tick(seconds(200));  // past the expiry
    engine.finish();
    fw.drain_once();
    fw.stop();
    live_kinds = strategy.kinds();
    CHECK(engine.context().gone(kOpt));
    CHECK(engine.context().tier(kBtc) == Tier::Known);
  }
  using K = InstrumentEvent::Kind;
  CHECK(live_kinds == std::vector<K>{K::Retired, K::Expiring, K::Retired, K::Gone});

  JournalReader reader;
  REQUIRE(reader.open(path));
  sim::ReplayTransport rt;
  rt.set_expected(sim::ReplayTransport::load_outbound(reader));
  sim::JournalFeed jf(reader);
  SimClock rclock(Timestamp{reader.header().start_ts_ns});
  Retirer rstrategy;
  Engine<Retirer, SimClock, sim::ReplayTransport, sim::JournalFeed> replay(
      cfg, instruments, rclock, rt, jf, rstrategy);
  sim::ReplayDriver driver(rclock, jf, sim::EngineHooks::for_engine(replay));
  driver.run_all();
  driver.finish();
  CHECK(rt.first_mismatch() < 0);
  CHECK(rstrategy.kinds() == live_kinds);
  CHECK(replay.context().gone(kOpt));
  CHECK(replay.context().tier(kBtc) == Tier::Known);
}
