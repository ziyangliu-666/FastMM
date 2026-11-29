// The instrument table while the session runs ([engine] max_instruments, fastmm-ctl universe add):
// a ListInstrument request goes on to the venue, the venue's InstrumentListMsg takes the next id,
// the engine tells the venue (InstrumentListed) and asks for the tier's market data, and the
// strategy hears of it (on_instrument). SetTier moves an instrument between known, watched and
// quoted. A replay of the journal lists the same instrument and sends the same messages.
#include "test_support.hpp"

#include "fastmm/core/engine.hpp"
#include "fastmm/core/journal.hpp"
#include "fastmm/sim/journal_feed.hpp"
#include "fastmm/sim/replay_transport.hpp"
#include "fastmm/sim/sim_driver.hpp"

#include <doctest/doctest.h>

#include <cstddef>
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

constexpr VenueId kVenue{0};
constexpr InstrumentId kBtc{0};
constexpr InstrumentId kSol{2};

Instrument spot(const char* sym) {
  Instrument s{};
  s.symbol = sym;
  s.base = std::string_view(sym).substr(0, 3);
  s.quote = "USDT";
  s.venue = kVenue;
  s.asset_class = AssetClass::Spot;
  s.flags = Instrument::kEnabled;
  s.tick = px("0.01");
  s.lot = qt("0.001");
  s.min_qty = qt("0.001");
  return s;
}

InstrumentTable make_table() {
  InstrumentTable t;
  REQUIRE(t.add(spot("BTCUSDT")));
  REQUIRE(t.add(spot("ETHUSDT")));
  return t;
}

// The control messages the engine sent: command, instrument, arg.
struct Sent {
  ControlCommand command;
  InstrumentId id;
  std::uint64_t arg;
  bool operator==(const Sent&) const = default;
};

struct Transport {
  std::vector<Sent> sent;
  void note(const EventHeader& h) {
    if (h.type == EventType::Control) {
      const auto& c = msg_cast<ControlMsg>(&h);
      sent.push_back(Sent{c.command, h.instrument, c.arg});
    }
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
  [[nodiscard]] std::size_t count(ControlCommand c) const {
    std::size_t n = 0;
    for (const Sent& s : sent) n += s.command == c ? 1U : 0U;
    return n;
  }
};

// Quotes every quoted instrument it hears of; records what on_instrument told it.
struct Lister {
  std::vector<std::pair<InstrumentId, InstrumentEvent>> events;
  std::vector<bool> quoted;
  static std::string_view name() noexcept { return "lister"; }
  template <class Ctx>
  void on_instrument(Ctx& ctx, InstrumentId id, const InstrumentEvent& e) noexcept {
    events.emplace_back(id, e);
    if (e.kind != InstrumentEvent::Kind::Listed) return;
    // The book of a listed instrument is there from the start.
    CHECK(ctx.book(id).best_bid().price.is_zero());
    CHECK((ctx.instrument(id).symbol == "SOLUSDT" || ctx.instrument(id).symbol == "XRPUSDT"));
    DesiredQuotes q;
    q.bid(px("10"), qt("1"));
    quoted.push_back(ctx.set_quotes(id, q));
  }
};

EngineConfig make_config(std::size_t max_instruments) {
  EngineConfig cfg;
  cfg.fees = FeeTable::from_bps(0, 0);
  cfg.risk.max_open_orders = 100;
  cfg.max_instruments = max_instruments;
  return cfg;
}

template <class Push>
void ask(Push&& push, const char* sym, Tier tier) {
  ControlInstrumentMsg m{};
  init_header(m, EventType::Control, InstrumentId{}, kVenue);
  m.command = ControlCommand::ListInstrument;
  m.arg = static_cast<std::uint64_t>(tier);
  m.symbol = sym;
  push(m.hdr);
}
template <class Push>
void venue_lists(Push&& push, const char* sym, Tier tier) {
  InstrumentListMsg m{};
  init_header(m, EventType::InstrumentList, InstrumentId{}, kVenue);
  m.inst = spot(sym);
  m.tier = tier;
  push(m.hdr);
}
template <class Push>
void set_tier(Push&& push, InstrumentId id, Tier tier) {
  ControlMsg m{};
  init_header(m, EventType::Control, id, kVenue);
  m.command = ControlCommand::SetTier;
  m.arg = static_cast<std::uint64_t>(tier);
  push(m.hdr);
}

struct Rig {
  using E = Engine<Lister, SimClock, Transport, InlineFeed>;
  InstrumentTable table = make_table();
  SimClock clock{Timestamp{seconds(100'000).ns}};
  Transport transport;
  InlineFeed feed{1 << 20};
  Lister strategy;
  std::unique_ptr<E> engine;

  explicit Rig(const EngineConfig& cfg) {
    engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy);
    engine->warm_up();
    engine->start();
  }
  void push(EventHeader& h) {
    h.recv_ts = clock.now();
    REQUIRE(feed.push(h));
    while (engine->step() > 0) {
    }
  }
  auto pusher() {
    return [this](EventHeader& h) { push(h); };
  }
};

}  // namespace

TEST_CASE("sim.listing: a symbol asked for is listed at the next id, its venue told") {
  Rig r(make_config(8));
  CHECK(r.engine->max_listed() == 8);
  ask(r.pusher(), "SOLUSDT", Tier::Quoted);
  REQUIRE(r.transport.sent.size() == 1);
  CHECK(r.transport.sent[0].command == ControlCommand::ListInstrument);  // on to the venue
  CHECK(r.engine->instruments().size() == 2);

  venue_lists(r.pusher(), "SOLUSDT", Tier::Quoted);
  REQUIRE(r.engine->instruments().size() == 3);
  CHECK(r.engine->instruments().find(kVenue, "SOLUSDT")->id == kSol);
  CHECK(r.engine->tier(kSol) == Tier::Quoted);
  CHECK(r.engine->tier(kBtc) == Tier::Quoted);
  CHECK(r.engine->stats().listings == 1);
  CHECK(r.engine->market_data_level(kSol) == MdLevel::Full);
  CHECK(r.transport.count(ControlCommand::InstrumentListed) == 1);
  CHECK(r.transport.sent.back() ==
        Sent{ControlCommand::MdDemand, kSol, md_demand_arg(MdLevel::Full)});
  REQUIRE(r.strategy.events.size() == 1);
  CHECK(r.strategy.events[0].first == kSol);
  CHECK(r.strategy.events[0].second.kind == InstrumentEvent::Kind::Listed);
  REQUIRE(r.strategy.quoted.size() == 1);
  CHECK(r.strategy.quoted[0]);  // a quoted instrument takes quotes at once

  // The same symbol again: no second listing.
  venue_lists(r.pusher(), "SOLUSDT", Tier::Quoted);
  CHECK(r.engine->instruments().size() == 3);
  CHECK(r.engine->stats().listings == 1);
}

TEST_CASE("sim.listing: tiers take quotes and market data away and give them back") {
  Rig r(make_config(8));
  venue_lists(r.pusher(), "SOLUSDT", Tier::Watched);
  REQUIRE(r.engine->instruments().size() == 3);
  CHECK(r.engine->tier(kSol) == Tier::Watched);
  CHECK(r.engine->market_data_level(kSol) == MdLevel::Top);
  CHECK(r.transport.sent.back() ==
        Sent{ControlCommand::MdDemand, kSol, md_demand_arg(MdLevel::Top)});
  REQUIRE(r.strategy.quoted.size() == 1);
  CHECK_FALSE(r.strategy.quoted[0]);  // watched: no orders
  CHECK_FALSE(r.engine->quoting_enabled(kSol));

  set_tier(r.pusher(), kSol, Tier::Quoted);
  CHECK(r.engine->tier(kSol) == Tier::Quoted);
  CHECK(r.engine->market_data_level(kSol) == MdLevel::Full);
  CHECK(r.engine->quoting_enabled(kSol));
  REQUIRE(r.strategy.events.size() == 2);
  CHECK(r.strategy.events[1].second.kind == InstrumentEvent::Kind::TierChanged);
  CHECK(r.strategy.events[1].second.from == Tier::Watched);
  CHECK(r.strategy.events[1].second.tier == Tier::Quoted);

  // A configured instrument can be put down to known: no data, no orders.
  set_tier(r.pusher(), kBtc, Tier::Known);
  CHECK(r.engine->market_data_level(kBtc) == MdLevel::None);
  CHECK(r.transport.sent.back() ==
        Sent{ControlCommand::MdDemand, kBtc, md_demand_arg(MdLevel::None)});
  CHECK_FALSE(r.engine->quoting_enabled(kBtc));
  CHECK(r.engine->stats().tier_changes == 2);

  // asking for a listed symbol again sets its tier.
  ask(r.pusher(), "BTCUSDT", Tier::Watched);
  CHECK(r.engine->tier(kBtc) == Tier::Watched);
  CHECK(r.engine->market_data_level(kBtc) == MdLevel::Top);
}

TEST_CASE("sim.listing: without max_instruments the table takes nothing") {
  Rig r(make_config(0));
  CHECK(r.engine->max_listed() == 2);
  ask(r.pusher(), "SOLUSDT", Tier::Quoted);
  CHECK(r.transport.sent.empty());  // refused here, not sent to the venue
  venue_lists(r.pusher(), "SOLUSDT", Tier::Quoted);
  CHECK(r.engine->instruments().size() == 2);
  CHECK(r.engine->stats().listings_refused == 2);
  CHECK(r.strategy.events.empty());
}

TEST_CASE("sim.listing: a replay of the journal lists the same instrument and sends the same") {
  const auto path = (tmp_dir() / "listing.fmj").string();
  const InstrumentTable instruments = make_table();
  const EngineConfig cfg = make_config(8);
  std::size_t recorded = 0;
  {
    MsgRing ring(1 << 22);
    JournalSessionInfo info;
    info.strategy = "lister";
    info.instruments = &instruments;
    info.has_session = true;
    info.session_epoch = 1;
    JournalFileWriter fw(ring, path, info);
    REQUIRE(fw.ok());
    SimClock clock(Timestamp{1'700'000'000'000'000'000LL});
    Transport transport;
    InlineFeed feed(1 << 20);
    Lister strategy;
    Engine<Lister, SimClock, Transport, InlineFeed> engine(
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
    ask(push, "SOLUSDT", Tier::Quoted);
    clock.advance(milliseconds(300));
    venue_lists(push, "SOLUSDT", Tier::Quoted);
    clock.advance(seconds(1));
    set_tier(push, kSol, Tier::Watched);
    engine.finish();
    fw.drain_once();
    fw.stop();
    recorded = transport.sent.size();
    REQUIRE(engine.instruments().size() == 3);
  }
  // The request on to the venue, InstrumentListed and MdDemand; watched keeps the whole book while
  // the quotes pulled at the tier change wait for their cancels.
  REQUIRE(recorded == 3);

  JournalReader reader;
  REQUIRE(reader.open(path));
  CHECK(reader.version() == kJournalVersion);
  CHECK(reader.instruments().size() == 2);  // the header's table: the session's start
  sim::ReplayTransport rt;
  rt.set_expected(sim::ReplayTransport::load_outbound(reader));
  sim::JournalFeed jf(reader);
  SimClock rclock(Timestamp{reader.header().start_ts_ns});
  Lister rstrategy;
  Engine<Lister, SimClock, sim::ReplayTransport, sim::JournalFeed> replay(
      cfg, instruments, rclock, rt, jf, rstrategy);
  sim::ReplayDriver driver(rclock, jf, sim::EngineHooks::for_engine(replay));
  driver.run_all();
  driver.finish();
  CHECK(rt.first_mismatch() < 0);
  REQUIRE(replay.instruments().size() == 3);
  CHECK(replay.instruments().get(kSol).symbol == "SOLUSDT");
  CHECK(replay.tier(kSol) == Tier::Watched);
  CHECK(replay.stats().listings == 1);
}

namespace {
// What a gateway sends an attachment: the listing names the id its table gave, the instrument not
// enabled (nobody trades it until a strategy claims it).
template <class Push>
void gateway_lists(Push&& push, InstrumentId id, const char* sym, Tier tier) {
  InstrumentListMsg m{};
  init_header(m, EventType::InstrumentList, id, kVenue);
  m.inst = spot(sym);
  m.inst.id = id;
  m.inst.flags = 0;
  m.tier = tier;
  m.cause = InstrumentListMsg::kDiscovered;
  push(m.hdr);
}
template <class Push>
void gateway_answers(Push&& push, InstrumentId id, bool granted) {
  ControlMsg m{};
  init_header(m, EventType::Control, id, kVenue);
  m.command = ControlCommand::Claim;
  m.arg = granted ? 1 : 0;
  push(m.hdr);
}
}  // namespace

TEST_CASE("sim.listing: a gateway's listing keeps its id and quoting it waits for the claim") {
  Rig r(make_config(8));
  gateway_lists(r.pusher(), kSol, "SOLUSDT", Tier::Quoted);
  REQUIRE(r.engine->instruments().size() == 3);
  CHECK(r.engine->tier(kSol) == Tier::Watched);  // until the gateway grants it
  CHECK(r.transport.count(ControlCommand::Claim) == 1);
  CHECK_FALSE(r.engine->quoting_enabled(kSol));

  gateway_answers(r.pusher(), kSol, true);
  CHECK(r.engine->tier(kSol) == Tier::Quoted);
  CHECK(r.engine->instruments().get(kSol).enabled());
  CHECK(r.engine->quoting_enabled(kSol));
  CHECK(r.engine->stats().claims == 1);
  CHECK(r.engine->market_data_level(kSol) == MdLevel::Full);
}

TEST_CASE("sim.listing: a refused claim leaves the instrument watched") {
  Rig r(make_config(8));
  gateway_lists(r.pusher(), kSol, "SOLUSDT", Tier::Watched);
  CHECK(r.transport.count(ControlCommand::Claim) == 0);  // watched: nothing to trade
  set_tier(r.pusher(), kSol, Tier::Quoted);
  CHECK(r.transport.count(ControlCommand::Claim) == 1);
  CHECK(r.engine->tier(kSol) == Tier::Watched);
  gateway_answers(r.pusher(), kSol, false);
  CHECK(r.engine->tier(kSol) == Tier::Watched);
  CHECK_FALSE(r.engine->quoting_enabled(kSol));
  CHECK(r.engine->stats().claims_refused == 1);
}

TEST_CASE("sim.listing: a listing naming another id than the table's next is refused") {
  Rig r(make_config(8));
  gateway_lists(r.pusher(), InstrumentId{5}, "SOLUSDT", Tier::Quoted);
  CHECK(r.engine->instruments().size() == 2);
  CHECK(r.engine->stats().listings_refused == 1);
}

TEST_CASE("sim.listing: a backtest lists an instrument when its data begins") {
  InstrumentTable full = make_table();
  REQUIRE(full.add(spot("SOLUSDT")));
  REQUIRE(full.add(spot("XRPUSDT")));
  InstrumentTable start = make_table();
  SimClock clock{Timestamp{seconds(100'000).ns}};
  Transport transport;
  InlineFeed feed{1 << 20};
  Lister strategy;
  using E = Engine<Lister, SimClock, Transport, InlineFeed>;
  E engine(make_config(4), start, clock, transport, feed, strategy);
  engine.warm_up();
  engine.start();
  struct Hooks {
    E* e;
    void* ctx = this;
    void step(void*) {
      while (e->step() > 0) {
      }
    }
  } hooks{&engine};
  // The driver's listing path alone: XRP's data first lists SOL with it (ids are dense).
  std::size_t listed = 2;
  const std::vector<Tier> tiers{Tier::Watched, Tier::Quoted};
  CHECK(sim::SimDriver::list_ahead(feed, full, listed, tiers, InstrumentId{3}, clock.now(), [&] {
          hooks.step(hooks.ctx);
        }) == 2);
  CHECK(listed == 4);
  REQUIRE(engine.instruments().size() == 4);
  CHECK(engine.instruments().get(InstrumentId{3}).symbol == "XRPUSDT");
  CHECK(engine.tier(kSol) == Tier::Watched);
  CHECK(engine.tier(InstrumentId{3}) == Tier::Quoted);
  CHECK(engine.stats().listings == 2);
}
