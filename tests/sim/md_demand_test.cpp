// [engine] md_on_demand (core/engine.hpp md_demand_tick): the engine tells each venue which
// instruments' market data it needs (ControlCommand::MdDemand on the outbound ring). An instrument
// the strategy does not want is released once it has had no position and no working order for
// md_release; one wanted again is asked for at once; nothing is released before the first
// reconciliation; off, the engine sends nothing. A replay of the journal sends the same messages.
#include "test_support.hpp"

#include "fastmm/core/engine.hpp"
#include "fastmm/core/journal.hpp"
#include "fastmm/sim/journal_feed.hpp"
#include "fastmm/sim/replay_transport.hpp"
#include "fastmm/sim/sim_driver.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <cstring>
#include <functional>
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

constexpr InstrumentId kBtc{0};
constexpr InstrumentId kEth{1};
constexpr InstrumentId kSol{2};
constexpr VenueId kVenue{0};

InstrumentTable make_table() {
  InstrumentTable t;
  for (const char* sym : {"BTCUSDT", "ETHUSDT", "SOLUSDT"}) {
    Instrument s{};
    s.symbol = sym;
    s.base = std::string_view(sym).substr(0, 3);
    s.quote = "USDT";
    s.venue = kVenue;
    s.asset_class = AssetClass::Spot;
    s.flags = Instrument::kEnabled;
    s.tick = px("0.01");
    s.lot = qt("0.0001");
    s.min_qty = qt("0.0001");
    REQUIRE(t.add(s));
  }
  return t;
}

// One MdDemand the engine sent: the instrument and whether it is needed.
struct Demand {
  InstrumentId id;
  bool needed;
  bool operator==(const Demand&) const = default;
};

struct Transport {
  std::vector<Demand> demands;
  void note(const EventHeader& h) {
    if (h.type == EventType::Control &&
        msg_cast<ControlMsg>(&h).command == ControlCommand::MdDemand)
      demands.push_back(Demand{h.instrument, msg_cast<ControlMsg>(&h).arg != 0});
  }
  bool send(const EventHeader& h) noexcept {
    note(h);
    return true;
  }
  std::size_t send(std::span<const EventHeader* const> batch) noexcept {
    for (const EventHeader* h : batch) note(*h);
    return batch.size();
  }
  [[nodiscard]] bool supports_replace(VenueId) const noexcept { return true; }
};

// Needs BTC alone; wants ETH again from 200 s on.
struct Picky {
  static std::string_view name() noexcept { return "picky"; }
  template <class Ctx>
  void on_start(Ctx& ctx) noexcept {
    ctx.need_market_data(kEth, false);
    ctx.need_market_data(kSol, false);
    static_cast<void>(ctx.once(seconds(200), 1));
  }
  template <class Ctx>
  void on_timer(Ctx& ctx, TimerId, std::uint64_t) noexcept {
    ctx.need_market_data(kEth, true);
  }
};

EngineConfig make_config(bool on, std::uint32_t await_reconcile = 0) {
  EngineConfig cfg;
  cfg.fees = FeeTable::from_bps(0, 0);
  cfg.risk.max_open_orders = 100;
  cfg.md_on_demand = on;
  cfg.md_release = seconds(30);
  cfg.await_reconcile = await_reconcile;
  return cfg;
}

template <class E>
struct Inputs {
  SimClock& clock;
  InlineFeed& feed;
  std::function<void()> drain;

  template <class M>
  void push(M& m) {
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
    drain();
  }
  // Time passes in quarter seconds, the timers firing on the way.
  void wait(std::int64_t ms) {
    for (std::int64_t t = 0; t < ms; t += 250) {
      clock.advance(milliseconds(250));
      drain();
    }
  }
  // The venue's view of a position (the store's, as fastmm-live restores it).
  void position(InstrumentId id, const char* qty) {
    ReconcileMsg m{};
    init_header(m, EventType::Reconcile, id, kVenue);
    m.kind = ReconcileMsg::Kind::Position;
    m.position_qty = qt(qty);
    m.avg_px = px("100");
    push(m);
  }
  void reconcile(ReconcileMsg::Kind kind) {
    ReconcileMsg m{};
    init_header(m, EventType::Reconcile, InstrumentId::invalid(), kVenue);
    m.kind = kind;
    m.flags = ReconcileMsg::kExecutionsExact;
    push(m);
  }
};

struct Rig {
  using E = Engine<Picky, SimClock, Transport, InlineFeed>;
  InstrumentTable table = make_table();
  SimClock clock{Timestamp{seconds(100'000).ns}};
  Transport transport;
  InlineFeed feed{1 << 20};
  Picky strategy;
  std::unique_ptr<E> engine;
  Inputs<E> in{clock, feed, [this] { drain(); }};

  explicit Rig(const EngineConfig& cfg) {
    engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy);
    engine->warm_up();
    engine->start();
  }
  void drain() {
    while (engine->step() > 0) {
    }
  }
};

}  // namespace

TEST_CASE("sim.md_demand: an instrument nobody needs is released, one wanted again asked for") {
  Rig r(make_config(true));
  r.in.position(kSol, "2");  // a position keeps SOL's market data
  r.in.wait(20'000);
  CHECK(r.transport.demands.empty());  // not before md_release
  r.in.wait(12'000);
  REQUIRE(r.transport.demands.size() == 1);
  CHECK(r.transport.demands[0] == Demand{kEth, false});
  CHECK_FALSE(r.engine->market_data_held(kEth));
  CHECK(r.engine->market_data_held(kBtc));
  CHECK(r.engine->market_data_held(kSol));
  // SOL's position is closed: released md_release later.
  r.in.position(kSol, "0");
  r.in.wait(29'000);
  CHECK(r.transport.demands.size() == 1);
  r.in.wait(2'000);
  REQUIRE(r.transport.demands.size() == 2);
  CHECK(r.transport.demands[1] == Demand{kSol, false});
  // A position again (an order of the strategy's filled): SOL is asked for within a second.
  r.in.position(kSol, "1");
  r.in.wait(1'000);
  REQUIRE(r.transport.demands.size() == 3);
  CHECK(r.transport.demands[2] == Demand{kSol, true});
  // The strategy wants ETH again at 200 s: asked for at once, and kept.
  r.in.wait(140'000);
  REQUIRE(r.transport.demands.size() == 4);
  CHECK(r.transport.demands[3] == Demand{kEth, true});
  r.in.wait(60'000);
  CHECK(r.transport.demands.size() == 4);
  CHECK(r.engine->stats().md_releases == 2);
  CHECK(r.engine->stats().md_requests == 2);
}

TEST_CASE("sim.md_demand: nothing is released before the first reconciliation") {
  Rig r(make_config(true, /*await_reconcile=*/1U << kVenue.value));
  r.in.wait(60'000);
  CHECK(r.transport.demands.empty());
  r.in.reconcile(ReconcileMsg::Kind::Begin);
  r.in.reconcile(ReconcileMsg::Kind::End);
  r.in.wait(1'000);
  REQUIRE(r.transport.demands.size() == 2);
  CHECK(r.transport.demands[0] == Demand{kEth, false});
  CHECK(r.transport.demands[1] == Demand{kSol, false});
}

TEST_CASE("sim.md_demand: off, the engine sends nothing") {
  Rig r(make_config(false));
  r.in.wait(250'000);
  CHECK(r.transport.demands.empty());
  CHECK(r.engine->market_data_held(kEth));
}

TEST_CASE("sim.md_demand: a replay of the journal sends the same demands") {
  const auto path = (tmp_dir() / "md_demand.fmj").string();
  const InstrumentTable instruments = make_table();
  const EngineConfig cfg = make_config(true);
  std::vector<Demand> recorded;
  {
    MsgRing ring(1 << 22);
    JournalSessionInfo info;
    info.strategy = "picky";
    info.instruments = &instruments;
    info.has_session = true;
    info.session_epoch = 1;
    JournalFileWriter fw(ring, path, info);
    REQUIRE(fw.ok());
    SimClock clock(Timestamp{1'700'000'000'000'000'000LL});
    Transport transport;
    InlineFeed feed(1 << 20);
    Picky strategy;
    Engine<Picky, SimClock, Transport, InlineFeed> engine(
        cfg, instruments, clock, transport, feed, strategy, &ring);
    engine.warm_up();
    engine.start();
    Inputs<decltype(engine)> in{clock, feed, [&] {
                                  while (engine.step() > 0) {
                                  }
                                  fw.drain_once();
                                }};
    in.position(kSol, "2");
    in.wait(40'000);
    in.position(kSol, "0");
    in.wait(180'000);
    engine.finish();
    fw.drain_once();
    fw.stop();
    recorded = transport.demands;
  }
  REQUIRE(recorded.size() == 3);

  JournalReader reader;
  REQUIRE(reader.open(path));
  sim::ReplayTransport rt;
  rt.set_expected(sim::ReplayTransport::load_outbound(reader));
  sim::JournalFeed jf(reader);
  SimClock rclock(Timestamp{reader.header().start_ts_ns});
  Picky rstrategy;
  Engine<Picky, SimClock, sim::ReplayTransport, sim::JournalFeed> replay(
      cfg, instruments, rclock, rt, jf, rstrategy);
  sim::ReplayDriver driver(rclock, jf, sim::EngineHooks::for_engine(replay));
  driver.run_all();
  driver.finish();
  CHECK(rt.first_mismatch() < 0);
  CHECK(rt.count() == 3);
  CHECK(replay.stats().md_releases == 2);
  CHECK(replay.stats().md_requests == 1);
}
