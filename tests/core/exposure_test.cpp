// The exposure ledger (core/exposure.hpp): sums per factor that follow positions, open orders and
// loadings exactly; the pre-trade check and the room in the order's direction with signed loadings;
// inverse loadings at the mark and option loadings from the venue's greeks; the window that trips
// on fills. The plan from [factors] and [risk.underlying]. In the engine: a beta loading limits an
// order on another instrument, a strategy's set_loading moves the sums, a tripped window holds the
// adding side of every member until the hold ends.
#include "fastmm/core/exposure.hpp"

#include "test_support.hpp"

#include "fastmm/config/config.hpp"
#include "fastmm/core/engine.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace fastmm;

namespace {

Price px(const char* s) {
  return Price::from_decimal(s).value();
}
Qty qt(const char* s) {
  return Qty::from_decimal(s).value();
}
std::int64_t k(const char* s) {
  return Ratio::from_decimal(s).value().raw;
}

constexpr InstrumentId kA{0};
constexpr InstrumentId kB{1};
constexpr InstrumentId kC{2};

struct Ledger {
  ExposureLedger l;
  FactorId f;
  Ledger() {
    l.configure(8);
    f = l.add_factor("IDX", qt("1"));
  }
};

}  // namespace

TEST_CASE("core.exposure: the sums follow positions, open orders and loadings exactly") {
  Ledger x;
  ExposureLedger& l = x.l;
  REQUIRE(x.f.valid());
  CHECK(l.find("idx") == x.f);
  CHECK_FALSE(l.add_factor("Idx", Qty{}).valid());  // names ignore case
  CHECK(l.limited());

  REQUIRE(l.set_loading(kA, x.f, k("1")));
  REQUIRE(l.set_loading(kB, x.f, k("2")));
  REQUIRE(l.set_loading(kC, x.f, k("-0.5")));
  l.on_position(kA, qt("0.3").raw, false, Timestamp{});
  l.on_position(kB, qt("0.1").raw, false, Timestamp{});
  l.on_position(kC, qt("0.4").raw, false, Timestamp{});
  // 0.3 + 0.2 - 0.2
  CHECK(l.view(x.f, Timestamp{}).net == qt("0.3"));
  // Buys of B and sells of C add long; sells of B and buys of C add short.
  l.on_open(kB, qt("0.1").raw, qt("0.05").raw);
  l.on_open(kC, qt("0.2").raw, qt("0.4").raw);
  ExposureView v = l.view(x.f, Timestamp{});
  CHECK(v.open_long == qt("0.4"));   // 0.2 + 0.2
  CHECK(v.open_short == qt("0.2"));  // 0.1 + 0.1
  // A loading that changes moves what the instrument holds with it.
  REQUIRE(l.set_loading(kB, x.f, k("1")));
  v = l.view(x.f, Timestamp{});
  CHECK(v.net == qt("0.2"));
  CHECK(v.open_long == qt("0.3"));
  CHECK(v.open_short == qt("0.15"));
  // Removing it takes it all out; the other slots stay.
  REQUIRE(l.set_loading(kB, x.f, 0));
  CHECK_FALSE(l.loads(kB, x.f));
  v = l.view(x.f, Timestamp{});
  CHECK(v.net == qt("0.1"));
  CHECK(v.open_long == qt("0.2"));
  CHECK(v.open_short == qt("0.1"));
  // A recount from scratch gives the same sums.
  ExposureLedger fresh;
  fresh.configure(8);
  const FactorId g = fresh.add_factor("IDX", qt("1"));
  REQUIRE(fresh.set_loading(kA, g, k("1")));
  REQUIRE(fresh.set_loading(kC, g, k("-0.5")));
  fresh.sync(kA, qt("0.3").raw, 0, 0);
  fresh.sync(kC, qt("0.4").raw, qt("0.2").raw, qt("0.4").raw);
  const ExposureView w = fresh.view(g, Timestamp{});
  CHECK(w.net == v.net);
  CHECK(w.open_long == v.open_long);
  CHECK(w.open_short == v.open_short);

  // Four loadings an instrument; the fifth is refused.
  for (const char* n : {"F1", "F2", "F3"}) {
    const FactorId f = l.add_factor(n, Qty{});
    REQUIRE(l.set_loading(kA, f, k("1")));
  }
  CHECK_FALSE(l.set_loading(kA, l.add_factor("F4", Qty{}), k("1")));
  CHECK_FALSE(l.set_loading(kA, FactorId{200}, k("1")));
}

TEST_CASE("core.exposure: the check takes the worst case in the order's direction") {
  Ledger x;
  ExposureLedger& l = x.l;
  REQUIRE(l.set_loading(kA, x.f, k("1")));
  REQUIRE(l.set_loading(kB, x.f, k("2")));
  REQUIRE(l.set_loading(kC, x.f, k("-0.5")));
  // Flat: a buy of 0.5 B is 1 of IDX, at the limit; more is refused. A sell of C adds long too.
  CHECK(l.check(kB, Side::Buy, qt("0.5").raw) == RejectReason::None);
  CHECK(l.check(kB, Side::Buy, qt("0.501").raw) == RejectReason::MaxUnderlyingNet);
  CHECK(l.refused() == x.f);
  CHECK(l.check(kC, Side::Sell, qt("2").raw) == RejectReason::None);
  CHECK(l.check(kC, Side::Sell, qt("2.002").raw) == RejectReason::MaxUnderlyingNet);
  CHECK(l.room(kB, Side::Buy) == qt("0.5").raw);
  CHECK(l.room(kC, Side::Sell) == qt("2").raw);
  // Open buys of A (0.6) count against every order that adds long, a C sell included.
  l.on_open(kA, qt("0.6").raw, 0);
  CHECK(l.check(kB, Side::Buy, qt("0.2").raw) == RejectReason::None);
  CHECK(l.check(kB, Side::Buy, qt("0.201").raw) == RejectReason::MaxUnderlyingNet);
  CHECK(l.check(kC, Side::Sell, qt("0.801").raw) == RejectReason::MaxUnderlyingNet);
  CHECK(l.room(kC, Side::Sell) == qt("0.8").raw);
  // A replace passes its quantity less the leaves it takes over.
  CHECK(l.check(kA, Side::Buy, qt("1").raw - qt("0.6").raw) == RejectReason::None);
  // Long 1.5: over the limit, an order that brings it back passes; one that goes past -1 does not.
  l.on_open(kA, 0, 0);
  l.on_position(kA, qt("1.5").raw, false, Timestamp{});
  CHECK(l.check(kB, Side::Buy, qt("0.001").raw) == RejectReason::MaxUnderlyingNet);
  CHECK(l.check(kC, Side::Buy, qt("1").raw) == RejectReason::None);     // 1.0
  CHECK(l.check(kA, Side::Sell, qt("2.5").raw) == RejectReason::None);  // -1.0
  CHECK(l.check(kA, Side::Sell, qt("3.001").raw) == RejectReason::MaxUnderlyingNet);
  CHECK(l.room(kA, Side::Sell) == qt("3").raw);  // max(1 + 1.5, 2 * 1.5)
  CHECK(l.room(kB, Side::Buy) == 0);
  // No limit: nothing is refused and the room is unlimited.
  REQUIRE(l.set_limit(x.f, Qty{}));
  CHECK_FALSE(l.limited());
  CHECK(l.room(kB, Side::Buy) == Qty::max().raw);
}

TEST_CASE("core.exposure: an inverse loading follows the mark, unknown until the first") {
  Ledger x;
  ExposureLedger& l = x.l;
  REQUIRE(l.set_inverse(kA, x.f, qt("100")));  // 100 USD contracts
  REQUIRE(l.set_loading(kB, x.f, k("1")));
  CHECK(l.follows_marks());
  CHECK(l.unknown(kA));
  // Nothing held on A: the rest trade on; A's own orders cannot be measured.
  CHECK(l.check(kB, Side::Buy, qt("0.5").raw) == RejectReason::None);
  CHECK(l.check(kA, Side::Sell, qt("1").raw) == RejectReason::UnderlyingMarkUnknown);
  // A position on A without a mark stops every order on the factor.
  l.on_position(kA, qt("-150").raw, false, Timestamp{});
  CHECK_FALSE(l.view(x.f, Timestamp{}).known);
  CHECK(l.check(kB, Side::Buy, qt("0.1").raw) == RejectReason::UnderlyingMarkUnknown);
  CHECK(l.room(kB, Side::Buy) == 0);
  l.on_mark(kA, px("50000"));
  CHECK_FALSE(l.unknown(kA));
  CHECK(l.view(x.f, Timestamp{}).known);
  CHECK(l.view(x.f, Timestamp{}).net == qt("-0.3"));
  CHECK(l.loading(kA, x.f) == k("0.002"));
  // Under a basis point the loading stays; past it, it follows.
  l.on_mark(kA, px("50004"));
  CHECK(l.loading(kA, x.f) == k("0.002"));
  l.on_mark(kA, px("40000"));
  CHECK(l.view(x.f, Timestamp{}).net == qt("-0.375"));
  // A loading set by hand ends the one that followed the mark.
  REQUIRE(l.set_loading(kA, x.f, k("0.001")));
  CHECK_FALSE(l.follows_mark(kA));
  l.on_mark(kA, px("20000"));
  CHECK(l.loading(kA, x.f) == k("0.001"));
}

TEST_CASE("core.exposure: an option loads the venue's delta and vega times its multiplier") {
  ExposureLedger l;
  l.configure(4);
  const FactorId delta = l.add_factor("BTC", qt("2"));
  const FactorId vega = l.add_factor("BTC_VEGA", Qty{});
  REQUIRE(l.set_option(kA, delta, OptionLoading::Delta, qt("1")));
  REQUIRE(l.set_option(kA, vega, OptionLoading::Vega, qt("1")));
  CHECK(l.follows_option(kA));
  l.on_position(kA, qt("10").raw, false, Timestamp{});
  CHECK(l.view(delta, Timestamp{}).net.is_zero());  // no ticker yet
  l.on_option(kA, 0.4, 25.5);
  CHECK(l.view(delta, Timestamp{}).net == qt("4"));
  CHECK(l.view(vega, Timestamp{}).net == qt("255"));
  // Long 10 at delta 0.4 is 4 BTC, past the limit of 2: buys are refused, sells that bring it
  // back to -2 pass.
  CHECK(l.check(kA, Side::Buy, qt("0.001").raw) == RejectReason::MaxUnderlyingNet);
  CHECK(l.check(kA, Side::Sell, qt("15").raw) == RejectReason::None);  // -2
  // Delta turns negative: now a sell adds long, and a buy is what goes short.
  l.on_option(kA, -0.25, 25.5);
  CHECK(l.view(delta, Timestamp{}).net == qt("-2.5"));
  // Over the limit, an order may go as far past zero as the net was: to 2.5, not beyond.
  CHECK(l.check(kA, Side::Sell, qt("20").raw) == RejectReason::None);
  CHECK(l.check(kA, Side::Sell, qt("20.004").raw) == RejectReason::MaxUnderlyingNet);
  CHECK(l.check(kA, Side::Buy, qt("0.001").raw) == RejectReason::MaxUnderlyingNet);
}

TEST_CASE("core.exposure: a window trips when fills move the net past max_change") {
  Ledger x;
  ExposureLedger& l = x.l;
  l.set_window(x.f, milliseconds(1000), qt("1"), milliseconds(500));
  REQUIRE(l.set_loading(kA, x.f, k("1")));
  REQUIRE(l.set_loading(kB, x.f, k("-2")));
  const Timestamp t0{seconds(100).ns};
  // A position the venue reports is no fill: it does not count.
  l.on_position(kA, qt("5").raw, false, t0);
  CHECK_FALSE(l.trips_pending());
  l.on_position(kA, qt("5.6").raw, true, t0);
  l.on_position(kA, qt("5.2").raw, true, t0 + milliseconds(100));  // back 0.4: 0.2 in the window
  CHECK(l.view(x.f, t0 + milliseconds(100)).window_change == qt("0.2"));
  l.on_position(kB, qt("-0.4").raw, true, t0 + milliseconds(200));  // +0.8: 1.0, not past
  CHECK_FALSE(l.trips_pending());
  l.on_position(kA, qt("5.201").raw, true, t0 + milliseconds(300));
  REQUIRE(l.trips_pending());
  std::vector<std::int8_t> dirs;
  l.take_trips([&](FactorId f, std::int8_t dir, Timestamp until) {
    CHECK(f == x.f);
    CHECK(until == t0 + milliseconds(800));
    dirs.push_back(dir);
  });
  CHECK(dirs == std::vector<std::int8_t>{1});
  CHECK_FALSE(l.trips_pending());
  // The adding side: buys of A, sells of B (a negative loading).
  CHECK(l.holds(kA, Side::Buy));
  CHECK_FALSE(l.holds(kA, Side::Sell));
  CHECK(l.holds(kB, Side::Sell));
  CHECK_FALSE(l.holds(kC, Side::Buy));
  CHECK(l.view(x.f, t0 + milliseconds(300)).held == 1);
  CHECK(l.trips(x.f) == 1);
  // The window started again; old fills fall out of it.
  CHECK(l.view(x.f, t0 + milliseconds(300)).window_change.is_zero());
  CHECK_FALSE(l.lift_due(t0 + milliseconds(799)));
  REQUIRE(l.lift_due(t0 + milliseconds(800)));
  int lifted = 0;
  l.lift(t0 + milliseconds(800), [&](FactorId, std::int8_t dir) {
    CHECK(dir == 1);
    ++lifted;
  });
  CHECK(lifted == 1);
  CHECK_FALSE(l.holds(kA, Side::Buy));
  // Fills spread wider than the window do not add up.
  for (int i = 1; i <= 5; ++i) {
    l.on_position(kA,
                  qt("5.201").raw + i * qt("0.6").raw,
                  true,
                  t0 + milliseconds(1000 + 1200 * static_cast<std::int64_t>(i)));
  }
  CHECK_FALSE(l.trips_pending());
}

TEST_CASE("core.exposure: the plan reads [factors], loadings and [risk.underlying]") {
  InstrumentTable t;
  const auto add = [&](const char* sym, const char* base, AssetClass ac = AssetClass::Perpetual) {
    Instrument i{};
    i.symbol = sym;
    i.base = base;
    i.quote = "USDT";
    i.asset_class = ac;
    i.flags = Instrument::kEnabled;
    i.tick = px("0.01");
    i.lot = qt("0.01");
    REQUIRE(t.add(i));
  };
  add("SOXLUSDT", "SOXL");
  add("MUBUSDT", "MUB", AssetClass::Spot);
  add("BTCUSDT", "BTC");
  FactorsSpec s;
  s.factors["SOXL"].unit = "binance_usdm:SOXLUSDT";
  s.factors["SOXL"].max_net = "400";
  s.factors["SOXL"].window_ms = 1000;
  s.factors["SOXL"].max_change = "80";
  s.loadings[1]["soxl"] = "0.021";
  UnderlyingSpec u;
  u.max_net["BTC"] = "2";
  const auto p = build_factor_plan(t, s, u);
  REQUIRE_MESSAGE(p.has_value(), p.error());
  REQUIRE(p->factors.size() == 2);
  CHECK(p->factors[0].name.view() == "BTC");  // [risk.underlying] first
  CHECK(p->factors[0].max_net == qt("2"));
  CHECK_FALSE(p->factors[0].unit.valid());
  CHECK(p->factors[1].unit == InstrumentId{0});
  CHECK(p->factors[1].window == milliseconds(1000));
  CHECK(p->factors[1].max_change == qt("80"));
  REQUIRE(p->loadings.size() == 1);
  CHECK(p->loadings[0].id == InstrumentId{1});
  CHECK(p->loadings[0].factor == 1);
  CHECK(p->loadings[0].k.raw == k("0.021"));

  // A loading of a factor no table names, a unit no instrument has, a name in both sections.
  FactorsSpec bad = s;
  bad.loadings[1]["NOPE"] = "1";
  CHECK(build_factor_plan(t, bad, u).error().find("NOPE is not a [factors] table") !=
        std::string::npos);
  bad = s;
  bad.factors["SOXL"].unit = "ETHUSDT";
  CHECK(build_factor_plan(t, bad, u).error().find("not an instrument of this session") !=
        std::string::npos);
  bad = s;
  bad.factors["btc"] = FactorSpec{};
  CHECK(build_factor_plan(t, bad, u).error().find("named twice") != std::string::npos);
  bad = s;
  bad.factors["SOXL"].max_change = "";
  CHECK(build_factor_plan(t, bad, u).error().find("window_ms and max_change go together") !=
        std::string::npos);
}

TEST_CASE("core.exposure: [factors] and loadings parse, and the effective text keeps them") {
  const Config cfg = Config::parse(R"(
[venues.v]
kind = "sim"

[[instruments]]
venue = "v"
symbol = "SOXLUSDT"
base = "SOXL"
tick = "0.01"
lot = "1"

[[instruments]]
venue = "v"
symbol = "MUBUSDT"
base = "MUB"
tick = "0.01"
lot = "0.01"
loadings = { SOXL = "0.021" }

[factors.SOXL]
unit = "v:SOXLUSDT"
max_net = "400"
window_ms = 1000
max_change = "80"
hold_ms = 250

[factors.BTC]
max_net = "2"
options = "venue_delta"
)");
  REQUIRE(cfg.factors.size() == 2);
  CHECK(cfg.factors.at("SOXL").unit == "v:SOXLUSDT");
  CHECK(cfg.factors.at("SOXL").hold_ms == 250);
  CHECK(cfg.factors.at("BTC").options == "venue_delta");
  CHECK(cfg.instruments[1].loadings.at("SOXL") == "0.021");
  const FactorsSpec spec = cfg.factors_spec();
  CHECK(spec.loadings.at(1).at("SOXL") == "0.021");
  const Config again = Config::parse(cfg.effective_toml());
  CHECK(again.factors.size() == 2);
  CHECK(again.factors.at("SOXL").max_change == "80");
  CHECK(again.instruments[1].loadings.at("SOXL") == "0.021");

  CHECK_THROWS_WITH_AS(Config::parse(R"(
[risk.underlying.BTC]
max_net = "1"
[factors.btc]
max_net = "2"
)"),
                       doctest::Contains("[risk.underlying.BTC] names it already"),
                       ConfigError);
  CHECK_THROWS_AS(Config::parse("[factors.X]\nwindow_ms = 100\n"), ConfigError);
  CHECK_THROWS_AS(Config::parse("[factors.X]\noptions = \"model\"\n"), ConfigError);
  CHECK_THROWS_AS(Config::parse("[factors.X]\nmax_nett = \"1\"\n"), ConfigError);
}

// ---- the engine --------------------------------------------------------------------------------

namespace {

struct Outbox {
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
  bool supports_replace(VenueId) const noexcept { return false; }
  [[nodiscard]] const EventHeader& header(std::size_t i) const {
    return *reinterpret_cast<const EventHeader*>(out[i].data());
  }
  template <class M>
  [[nodiscard]] const M& at(std::size_t i) const {
    return *reinterpret_cast<const M*>(out[i].data());
  }
};

// Sets a loading from its fill hook when the test asks it to.
struct Loader {
  static std::string_view name() noexcept { return "loader"; }
  FactorId factor{};
  InstrumentId id{};
  Ratio k{};
  bool armed = false;
  bool set = false;
  template <class Ctx>
  void on_fill(Ctx& ctx, const Fill&) noexcept {
    if (!armed) return;
    armed = false;
    set = ctx.set_loading(id, factor, k);
  }
};

using FactorEngine = Engine<Loader, SimClock, Outbox, InlineFeed>;
constexpr std::uint16_t kInstruments = 4;

// S0 is the factor's unit; S1 loads it twice, S2 loads -0.5 of it, S3 is apart.
struct Desk {
  InstrumentTable table;
  SimClock clock{Timestamp{seconds(1000).ns}};
  Outbox transport;
  InlineFeed feed{1 << 20};
  Loader strategy;
  std::unique_ptr<FactorEngine> engine;
  std::uint64_t exec = 0;

  explicit Desk(const FactorSpec& f) {
    for (std::uint16_t i = 0; i < kInstruments; ++i) {
      Instrument inst{};
      const std::string sym = "S" + std::to_string(i);
      inst.symbol = std::string_view(sym);
      inst.base = std::string_view(sym);
      inst.venue = VenueId{0};
      inst.flags = Instrument::kEnabled;
      inst.tick = px("0.01");
      inst.lot = qt("0.001");
      inst.min_qty = qt("0.001");
      REQUIRE(table.add(inst));
    }
    FactorsSpec spec;
    spec.factors["IDX"] = f;
    spec.factors["IDX"].unit = "S0";
    spec.loadings[1]["IDX"] = "2";
    spec.loadings[2]["IDX"] = "-0.5";
    auto plan = build_factor_plan(table, spec, UnderlyingSpec{});
    REQUIRE_MESSAGE(plan.has_value(), plan.error());
    EngineConfig cfg;
    cfg.risk.max_order_qty = qt("10");
    cfg.quotes.min_requote_interval = Duration{};
    cfg.quotes.min_requote_ticks = 1;
    cfg.factors = *plan;
    engine = std::make_unique<FactorEngine>(cfg, table, clock, transport, feed, strategy);
    engine->warm_up();
    engine->start();
    for (std::uint16_t i = 0; i < kInstruments; ++i) push_book(InstrumentId{i});
    drain();
  }
  void push_book(InstrumentId id) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d, EventType::BookSnapshot, id, VenueId{0}, BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->bid_count = d->ask_count = 1;
    d->levels()[0] = Level{px("100.00"), qt("5")};
    d->levels()[1] = Level{px("100.02"), qt("5")};
    feed.commit();
  }
  template <class M>
  void push(M& m) {
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  }
  void drain() {
    while (engine->step() != 0) {
    }
  }
  void ack_all() {
    for (std::size_t i = 0; i < transport.out.size(); ++i) {
      if (transport.header(i).type != EventType::OutNewOrder) continue;
      const auto& n = transport.at<OutNewOrderMsg>(i);
      const Handle<Order> h = engine->oms().find(n.cl_ord_id);
      if (!h.valid() || engine->oms().get(h).state != OrderState::PendingNew) continue;
      OrderAckMsg a{};
      init_header(a, EventType::OrderAck, n.hdr.instrument, n.hdr.venue);
      a.cl_ord_id = n.cl_ord_id;
      a.venue_order_id = "V";
      push(a);
    }
    drain();
  }
  void cancel_ack_all() {
    for (std::size_t i = 0; i < transport.out.size(); ++i) {
      if (transport.header(i).type != EventType::OutCancel) continue;
      const auto& c = transport.at<OutCancelMsg>(i);
      const Handle<Order> h = engine->oms().find(c.cl_ord_id);
      if (!h.valid() || engine->oms().get(h).state != OrderState::PendingCancel) continue;
      OrderCancelAckMsg a{};
      init_header(a, EventType::OrderCancelAck, c.hdr.instrument, c.hdr.venue);
      a.cl_ord_id = c.cl_ord_id;
      push(a);
    }
    drain();
  }
  void fill(InstrumentId id, Side side, ClientOrderId cl, const char* qty) {
    const Handle<Order> h = engine->oms().find(cl);
    REQUIRE(h.valid());
    const Order& o = engine->oms().get(h);
    OrderFillMsg f{};
    init_header(f, EventType::OrderFill, id, VenueId{0});
    f.cl_ord_id = cl;
    f.side = side;
    f.price = o.price;
    f.qty = qt(qty);
    f.cum_qty = o.cum_qty + qt(qty);
    f.liquidity = Liquidity::Maker;
    const std::string e = std::to_string(++exec);
    f.exec_id = std::string_view(e);
    push(f);
    drain();
  }
  RejectReason order(InstrumentId id, Side side, const char* price, const char* qty) {
    const auto r = engine->context().send(NewOrderRequest::limit(id, side, px(price), qt(qty)));
    drain();
    return r ? RejectReason::None : r.error();
  }
  [[nodiscard]] ClientOrderId quote(InstrumentId id, Side side) {
    return engine->oms().get(engine->quote_manager().slot_handle(id, side, 0)).cl_ord_id;
  }
  [[nodiscard]] std::size_t working(InstrumentId id, Side side) const {
    std::size_t n = 0;
    engine->oms().for_each_open_order(id, [&](Handle<Order>, const Order& o) {
      n += o.side == side && o.is_working() ? 1U : 0U;
    });
    return n;
  }
  [[nodiscard]] std::size_t count(EventType t) const {
    std::size_t n = 0;
    for (std::size_t i = 0; i < transport.out.size(); ++i)
      n += transport.header(i).type == t ? 1U : 0U;
    return n;
  }
  void quote_all() {
    DesiredQuotes q;
    q.bid(px("99.90"), qt("0.01"));
    q.ask(px("100.10"), qt("0.01"));
    for (std::uint16_t i = 0; i < kInstruments; ++i)
      REQUIRE(engine->set_quotes(InstrumentId{i}, q));
    ack_all();
  }
  [[nodiscard]] ExposureView idx() { return engine->context().exposure(engine->factor("IDX")); }
};

}  // namespace

TEST_CASE("core.engine: a factor limit refuses an order on any instrument that loads it") {
  FactorSpec f;
  f.max_net = "0.01";
  Desk d(f);
  auto& ctx = d.engine->context();
  const FactorId idx = ctx.factor("idx");
  REQUIRE(idx.valid());
  CHECK(ctx.factor_count() == 1);
  CHECK(ctx.loading(InstrumentId{0}, idx) == Ratio::from_decimal("1").value());
  CHECK(ctx.loading(InstrumentId{1}, idx) == Ratio::from_decimal("2").value());
  CHECK(ctx.loading(InstrumentId{3}, idx).is_zero());
  // 0.005 of S1 is 0.01 of IDX; a buy of S2 adds short.
  CHECK(d.order(InstrumentId{1}, Side::Buy, "99", "0.006") == RejectReason::MaxUnderlyingNet);
  CHECK(d.order(InstrumentId{1}, Side::Buy, "99", "0.005") == RejectReason::None);
  CHECK(d.idx().open_long == qt("0.01"));
  CHECK(d.order(InstrumentId{0}, Side::Buy, "99", "0.001") == RejectReason::MaxUnderlyingNet);
  CHECK(d.order(InstrumentId{2}, Side::Sell, "101", "0.002") == RejectReason::MaxUnderlyingNet);
  CHECK(d.order(InstrumentId{2}, Side::Buy, "99", "0.02") == RejectReason::None);  // -0.01
  CHECK(d.order(InstrumentId{3}, Side::Buy, "99", "5") == RejectReason::None);     // not a member
  const RiskHeadroom h = d.engine->risk_headroom(InstrumentId{0});
  CHECK(h.underlying_buy_qty.is_zero());
  CHECK(h.underlying_sell_qty.is_zero());  // the working S2 buy is -0.01 already
  CHECK(d.order(InstrumentId{0}, Side::Sell, "101", "0.001") == RejectReason::MaxUnderlyingNet);
  CHECK(d.engine->risk_headroom(InstrumentId{3}).underlying_buy_qty == Qty::max());
  // The strategy halves S1's loading: the working 0.005 now counts 0.005.
  d.ack_all();
  CHECK(ctx.set_loading(InstrumentId{1}, idx, Ratio::from_decimal("1").value()));
  CHECK(d.idx().open_long == qt("0.005"));
  CHECK(d.order(InstrumentId{0}, Side::Buy, "99", "0.005") == RejectReason::None);
  CHECK(d.engine->stats().risk_rejects_by_reason[RejectReason::MaxUnderlyingNet] == 4);
}

// Old executions a venue replays from its history move the net, not the window: nothing traded now.
TEST_CASE("core.engine: a factor's window does not count replayed fills") {
  FactorSpec f;
  f.window_ms = 1000;
  f.max_change = "0.005";
  f.hold_ms = 300;
  Desk d(f);
  d.quote_all();
  OrderFillMsg m{};
  init_header(m, EventType::OrderFill, InstrumentId{0}, VenueId{0});
  m.side = Side::Buy;
  m.price = px("100");
  m.qty = qt("0.01");
  m.exec_id = "old";
  m.flags = OrderFillMsg::kReplayed;
  d.push(m);
  d.drain();
  CHECK(d.idx().net == qt("0.01"));
  CHECK(d.idx().window_change.is_zero());
  CHECK(d.idx().held == 0);
}

TEST_CASE("core.engine: a factor's window holds the adding side of every member, then lets go") {
  FactorSpec f;
  f.window_ms = 1000;
  f.max_change = "0.005";
  f.hold_ms = 300;
  Desk d(f);
  d.quote_all();
  REQUIRE(d.count(EventType::OutNewOrder) == 8);
  // 0.002 of S1 is 0.004: under the change. Then 0.002 of S0 in the window: 0.006, past it.
  d.fill(InstrumentId{1}, Side::Buy, d.quote(InstrumentId{1}, Side::Buy), "0.002");
  CHECK(d.count(EventType::OutCancel) == 0);
  CHECK(d.idx().window_change == qt("0.004"));
  d.clock.advance(milliseconds(10));
  d.fill(InstrumentId{0}, Side::Buy, d.quote(InstrumentId{0}, Side::Buy), "0.002");
  CHECK(d.idx().held == 1);
  CHECK(d.idx().net == qt("0.006"));
  // The side that adds long: the bids of S0 and S1, the ask of S2 (a negative loading). S3 is
  // apart.
  CHECK(d.count(EventType::OutCancel) == 3);
  d.cancel_ack_all();
  CHECK(d.working(InstrumentId{0}, Side::Buy) == 0);
  CHECK(d.working(InstrumentId{1}, Side::Buy) == 0);
  CHECK(d.working(InstrumentId{2}, Side::Sell) == 0);
  CHECK(d.working(InstrumentId{2}, Side::Buy) == 1);
  CHECK(d.working(InstrumentId{3}, Side::Buy) == 1);
  CHECK(d.engine->quote_manager().side_held(InstrumentId{2}, Side::Sell));
  CHECK_FALSE(d.engine->quote_manager().side_held(InstrumentId{2}, Side::Buy));
  // While it holds, set_quotes places nothing on a held side.
  const std::size_t news = d.count(EventType::OutNewOrder);
  DesiredQuotes q;
  q.bid(px("99.80"), qt("0.01"));
  q.ask(px("100.20"), qt("0.01"));
  CHECK(d.engine->set_quotes(InstrumentId{0}, q));
  d.cancel_ack_all();
  d.ack_all();
  CHECK(d.working(InstrumentId{0}, Side::Buy) == 0);
  CHECK(d.working(InstrumentId{0}, Side::Sell) == 1);
  // The hold ends at the next event after it: the last quotes go back.
  d.clock.advance(milliseconds(300));
  d.push_book(InstrumentId{3});
  d.drain();
  d.ack_all();
  CHECK(d.idx().held == 0);
  CHECK(d.count(EventType::OutNewOrder) > news);
  CHECK(d.working(InstrumentId{0}, Side::Buy) == 1);
  CHECK(d.working(InstrumentId{2}, Side::Sell) == 1);
  CHECK_FALSE(d.engine->quote_manager().side_held(InstrumentId{0}, Side::Buy));
}

TEST_CASE("core.engine: without a factor the ledger follows nothing and refuses nothing") {
  InstrumentTable t;
  Instrument i{};
  i.symbol = "S0";
  i.venue = VenueId{0};
  i.flags = Instrument::kEnabled;
  i.tick = px("0.01");
  i.lot = qt("0.001");
  REQUIRE(t.add(i));
  SimClock clock{Timestamp{seconds(1000).ns}};
  Outbox transport;
  InlineFeed feed{1 << 16};
  Loader strategy;
  FactorEngine e(EngineConfig{}, t, clock, transport, feed, strategy);
  e.start();
  CHECK(e.factor_count() == 0);
  CHECK_FALSE(e.risk().factors_on());
  CHECK_FALSE(e.context().factor("BTC").valid());
  CHECK_FALSE(
      e.context().set_loading(InstrumentId{0}, FactorId{0}, Ratio::from_decimal("1").value()));
  // A factor a strategy adds starts the ledger, from what the instrument holds.
  const FactorId f = e.context().add_factor("MINE");
  REQUIRE(f.valid());
  CHECK(e.context().add_factor("mine") == f);
  CHECK(e.context().set_loading(InstrumentId{0}, f, Ratio::from_decimal("3").value()));
  CHECK(e.context().exposure(f).valid);
  CHECK(e.context().exposure(f).net.is_zero());
}
