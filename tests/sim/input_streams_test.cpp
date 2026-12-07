// [[inputs]] and [[outputs]] in the engine (core/input.hpp, core/input_service.hpp): a record is
// the key's latest from then on and reaches on_input; a key with no record for max_age_ms is stale
// on the engine's own timer and pulls, holds or notifies until its next record; a loading sink sets
// the factor loading; ctx.emit journals an Output record and hands the ring its "venue:symbol"
// wire record. A replay of the journal sees the same records and the same stale keys, and does not
// take the Output records as inputs.
#include "test_support.hpp"

#include "fastmm/core/engine.hpp"
#include "fastmm/core/journal.hpp"
#include "fastmm/sim/journal_feed.hpp"
#include "fastmm/sim/replay_transport.hpp"
#include "fastmm/sim/sim_driver.hpp"

#include <doctest/doctest.h>

#include <cstring>
#include <memory>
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

constexpr InstrumentId kA{0};  // binance:BTCUSDT
constexpr InstrumentId kB{1};  // okx:ETHUSDT

struct Theo {
  Price fair;
  Price half;
  std::uint32_t conf;
};
static_assert(sizeof(Theo) == 24);

InstrumentTable make_table() {
  InstrumentTable t;
  Instrument i{};
  i.symbol = "BTCUSDT";
  i.base = "BTC";
  i.quote = "USDT";
  i.venue = VenueId{0};
  i.flags = Instrument::kEnabled;
  i.tick = px("0.01");
  i.lot = qt("0.001");
  i.min_qty = qt("0.001");
  REQUIRE(t.add(i));
  i.symbol = "ETHUSDT";
  i.base = "ETH";
  i.venue = VenueId{1};
  REQUIRE(t.add(i));
  return t;
}

struct Transport {
  bool send(const EventHeader&) noexcept { return true; }
  std::size_t send(std::span<const EventHeader* const> batch) noexcept { return batch.size(); }
  [[nodiscard]] bool supports_replace(VenueId) const noexcept { return false; }
};

struct Seen {
  InputId stream;
  InstrumentId key;
  bool stale = false;
  std::uint64_t seq = 0;
  std::int64_t fair_raw = 0;
  std::int64_t at_ns = 0;
};

// Quotes on every book, and keeps what on_input saw. With an output, sends each theo record back
// out with its conf doubled.
struct Taker {
  std::vector<Seen> seen;
  std::vector<bool> accepted;
  OutputId out{};
  InputId theo{};
  const Theo* read_in_hook = nullptr;
  static std::string_view name() noexcept { return "taker"; }
  template <class Ctx>
  void on_start(Ctx& ctx) noexcept {
    theo = ctx.input_id("theo");
    out = ctx.output_id("fair");
  }
  template <class Ctx, class Book>
  void on_book(Ctx& ctx, InstrumentId id, const Book& b) noexcept {
    if (!b.is_valid()) return;
    DesiredQuotes q;
    static_cast<void>(q.bids.push_back(Level{b.best_bid().price, qt("0.010")}));
    static_cast<void>(q.asks.push_back(Level{b.best_ask().price, qt("0.010")}));
    accepted.push_back(ctx.set_quotes(id, q));
  }
  template <class Ctx>
  void on_input(Ctx& ctx, const InputRecord& r) noexcept {
    Seen s{r.stream, r.key, r.stale, r.seq, 0, r.at.ns};
    if (const Theo* t = r.as<Theo>()) s.fair_raw = t->fair.raw;
    seen.push_back(s);
    if (r.stream == theo) read_in_hook = ctx.template input<Theo>(theo, r.key);
    if (out.valid() && !r.stale && r.stream == theo) {
      Theo t = *r.as<Theo>();
      t.conf *= 2;
      static_cast<void>(ctx.emit(out, r.key, t));
    }
  }
};

InputStreamSpec stream(const char* name,
                       const char* schema,
                       std::int64_t max_age_ms,
                       InputStale on_stale = InputStale::Pull,
                       bool keyed = true) {
  InputStreamSpec s;
  s.name = name;
  auto parsed = parse_input_schema(schema);
  REQUIRE(parsed.has_value());
  s.schema = *parsed;
  s.keyed = keyed;
  s.max_age = milliseconds(max_age_ms);
  s.on_stale = on_stale;
  return s;
}

EngineConfig make_config(std::vector<InputStreamSpec> inputs, bool output = false) {
  EngineConfig cfg;
  cfg.risk.max_open_orders = 16;
  cfg.quotes.min_requote_interval = Duration{};
  cfg.venue_names = {"binance", "okx"};
  cfg.inputs.inputs = std::move(inputs);
  if (output) {
    OutputStreamSpec o;
    o.name = "fair";
    o.schema = *parse_input_schema("fair:px, half:px, conf:u32");
    cfg.inputs.outputs.push_back(o);
  }
  return cfg;
}

// What goes into the engine's feed.
struct Inputs {
  SimClock& clock;
  InlineFeed& feed;
  std::function<void()> drain;
  std::uint32_t seq = 0;

  void theo(InstrumentId key, const char* fair, std::uint32_t conf = 1, std::uint16_t stream = 0) {
    InputMsg m{};
    const Theo t{px(fair), px("0.05"), conf};
    init_header(m, EventType::Input, key, VenueId{}, InputMsg::length_for(sizeof t));
    m.hdr.recv_ts = clock.now();
    m.hdr.exch_ts = clock.now() - milliseconds(1);
    m.hdr.venue_seq = ++seq;
    m.stream = stream;
    m.size = sizeof t;
    std::memcpy(m.data, &t, sizeof t);
    REQUIRE(feed.push(m.hdr));
    drain();
  }
  void raw(std::uint16_t stream, InstrumentId key, std::int64_t v) {
    InputMsg m{};
    init_header(m, EventType::Input, key, VenueId{}, InputMsg::length_for(8));
    m.hdr.recv_ts = clock.now();
    m.hdr.venue_seq = ++seq;
    m.stream = stream;
    m.size = 8;
    std::memcpy(m.data, &v, 8);
    REQUIRE(feed.push(m.hdr));
    drain();
  }
  void book(InstrumentId id, const char* bid, const char* ask) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d,
                EventType::BookSnapshot,
                id,
                VenueId{static_cast<std::uint8_t>(id.value)},
                BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = 1;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
    drain();
  }
  // Time passes in steps of `step_ms`, the timers firing on the way.
  void wait(std::int64_t ms, std::int64_t step_ms = 10) {
    for (std::int64_t t = 0; t < ms; t += step_ms) {
      clock.advance(milliseconds(step_ms));
      drain();
    }
  }
};

struct Rig {
  using E = Engine<Taker, SimClock, Transport, InlineFeed>;
  InstrumentTable table = make_table();
  SimClock clock{Timestamp{1'700'000'000'000'000'000LL}};
  Transport transport;
  InlineFeed feed{1 << 20};
  Taker strategy;
  MsgRing journal{1U << 22};
  std::unique_ptr<E> engine;
  Inputs in{clock, feed, [this] { drain(); }};

  explicit Rig(const EngineConfig& cfg) {
    engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal);
    engine->warm_up();
    engine->start();
  }
  void drain() {
    while (engine->step() > 0) {
    }
  }
  // The journal's records of a type.
  std::vector<std::vector<std::byte>> records(EventType type) {
    std::vector<std::vector<std::byte>> out;
    while (const std::byte* p = journal.try_peek()) {
      const auto* h = reinterpret_cast<const EventHeader*>(p);
      if (h->type == type) out.emplace_back(p, p + h->len);
      journal.release();
    }
    return out;
  }
};

}  // namespace

TEST_CASE("sim.inputs: a record is its key's latest and reaches on_input") {
  Rig r(make_config({stream("theo", "fair:px, half:px, conf:u32", 0)}));
  const InputId theo = r.strategy.theo;
  REQUIRE(theo.valid());
  CHECK_FALSE(r.engine->input_id("nope").valid());
  CHECK(r.engine->inputs().record(theo, kA).valid() == false);

  r.in.theo(kA, "100.5", 3);
  r.in.theo(kB, "2000.25", 4);
  r.in.theo(kA, "100.75", 5);
  REQUIRE(r.strategy.seen.size() == 3);
  CHECK(r.strategy.seen[0].key == kA);
  CHECK(r.strategy.seen[0].fair_raw == px("100.5").raw);
  CHECK(r.strategy.seen[2].seq == 3);
  CHECK(r.strategy.read_in_hook != nullptr);

  const InputRecord a = r.engine->inputs().record(theo, kA);
  REQUIRE(a.valid());
  CHECK(a.as<Theo>()->fair == px("100.75"));
  CHECK(a.as<Theo>()->conf == 5);
  CHECK(a.data.size() == 24);
  CHECK(a.at == r.clock.now());
  CHECK(a.sent == r.clock.now() - milliseconds(1));
  CHECK(r.engine->inputs().record(theo, kB).as<Theo>()->fair == px("2000.25"));
  CHECK(r.engine->stats().inputs == 3);

  // A key outside the table and a stream the session does not have: counted, not delivered.
  r.in.theo(InstrumentId{7}, "1");
  r.in.theo(kA, "1", 1, 5);
  CHECK(r.strategy.seen.size() == 3);
  CHECK(r.engine->stats().inputs_unknown == 2);
}

TEST_CASE("sim.inputs: a stream without keys has one record") {
  Rig r(make_config({stream("risk", "scale:ratio", 0, InputStale::Pull, false)}));
  r.in.raw(0, kB, 7);
  r.in.raw(0, InstrumentId{}, 9);
  const InputRecord rec = r.engine->inputs().record(InputId{0}, kA);
  REQUIRE(rec.valid());
  CHECK_FALSE(rec.key.valid());
  std::int64_t v = 0;
  std::memcpy(&v, rec.data.data(), 8);
  CHECK(v == 9);
  REQUIRE(r.strategy.seen.size() == 2);
  CHECK_FALSE(r.strategy.seen[0].key.valid());
}

TEST_CASE("sim.inputs: a stale key pulls its instrument on the timer until its next record") {
  Rig r(make_config({stream("theo", "fair:px, half:px, conf:u32", 500)}));
  r.in.book(kA, "100.00", "100.02");
  r.in.book(kB, "200.00", "200.02");
  r.in.theo(kA, "100.01");
  r.in.theo(kB, "200.01");
  CHECK(r.engine->quoting_enabled(kA));

  r.in.wait(300);
  r.in.theo(kB, "200.02");  // kB stays fresh
  r.in.wait(250);           // kA's record is 550 ms old: stale without an event of its own
  CHECK_FALSE(r.engine->quoting_enabled(kA));
  CHECK(r.engine->quoting_enabled(kB));
  CHECK(r.engine->inputs().stale(InputId{0}, kA));
  CHECK(r.engine->permits().blocker(kA).holder == PermitHolder::Input);
  CHECK(r.engine->stats().inputs_stale == 1);
  r.in.book(kA, "100.00", "100.02");
  CHECK_FALSE(r.strategy.accepted.back());

  r.in.theo(kA, "100.03");
  CHECK(r.engine->quoting_enabled(kA));
  CHECK_FALSE(r.engine->inputs().stale(InputId{0}, kA));
  CHECK(r.engine->stats().inputs_fresh == 1);
  r.in.book(kA, "100.00", "100.02");
  CHECK(r.strategy.accepted.back());
  // A key with no record is not stale: on_stale acts on a key that had one.
  Rig fresh(make_config({stream("theo", "fair:px, half:px, conf:u32", 500)}));
  fresh.in.wait(1000);
  CHECK(fresh.engine->quoting_enabled(kA));
}

TEST_CASE(
    "sim.inputs: hold keeps the quotes, notify only tells the strategy, none-keyed pulls all") {
  Rig r(make_config({stream("theo", "fair:px, half:px, conf:u32", 200, InputStale::Hold),
                     stream("beta", "k:ratio", 100, InputStale::Notify),
                     stream("session", "on:bool", 1000, InputStale::Pull, false)}));
  r.in.theo(kA, "100");
  r.in.raw(1, kA, 1);
  r.in.raw(2, InstrumentId{}, 1);
  r.strategy.seen.clear();
  r.in.wait(150);
  // beta, 100 ms: stale first, told once.
  REQUIRE(r.strategy.seen.size() == 1);
  CHECK(r.strategy.seen[0].stale);
  CHECK(r.strategy.seen[0].stream == InputId{1});
  CHECK(r.engine->quoting_enabled(kA));
  r.in.wait(100);
  // theo, 200 ms, hold: no quote moves; the blocker is the input's.
  CHECK(r.engine->permits().blocker(kA).level == Permit::Hold);
  CHECK(r.engine->permits().blocker(kA).holder == PermitHolder::Input);
  CHECK(r.strategy.seen.size() == 1);
  r.in.wait(800);
  // session, no keys, 1000 ms: every instrument.
  CHECK_FALSE(r.engine->quoting_enabled(kB));
  CHECK(r.engine->permits().blocker(kB).scope == PermitScope::Session);
  r.in.raw(2, InstrumentId{}, 1);
  CHECK(r.engine->quoting_enabled(kB));
  CHECK(r.engine->permits().blocker(kA).level == Permit::Hold);  // theo still holds kA
}

TEST_CASE("sim.inputs: a shorter max_age moves the armed look earlier") {
  Rig r(make_config({stream("slow", "x:i64", 10'000), stream("fast", "y:i64", 100)}));
  r.in.raw(0, kA, 1);  // arms the look at +10 s
  r.in.raw(1, kB, 1);  // +100 ms comes first
  r.in.wait(150);
  CHECK(r.engine->inputs().stale(InputId{1}, kB));
  CHECK_FALSE(r.engine->inputs().stale(InputId{0}, kA));
  CHECK_FALSE(r.engine->quoting_enabled(kB));
  CHECK(r.engine->quoting_enabled(kA));
}

TEST_CASE("sim.inputs: a loading sink sets the key's loading on the factor") {
  EngineConfig cfg = make_config({});
  InputStreamSpec beta = stream("beta", "k:ratio", 0);
  beta.loading_factor = "SOXL";
  cfg.inputs.inputs.push_back(beta);
  FactorDef f;
  f.name = "SOXL";
  f.max_net = qt("100");
  cfg.factors.factors.push_back(f);
  Rig r(cfg);
  const FactorId soxl = r.engine->factor("SOXL");
  REQUIRE(soxl.valid());
  r.in.raw(0, kA, Ratio::from_decimal("0.85").value().raw);
  CHECK(r.engine->loading(kA, soxl) == Ratio::from_decimal("0.85").value());
  r.in.raw(0, kA, Ratio::from_decimal("1.2").value().raw);
  CHECK(r.engine->loading(kA, soxl) == Ratio::from_decimal("1.2").value());
}

TEST_CASE("sim.inputs: emit journals an Output record and hands the ring venue:symbol") {
  EngineConfig cfg = make_config({stream("theo", "fair:px, half:px, conf:u32", 0)}, true);
  std::vector<InputWire> ring;
  bool full = false;
  struct Sink {
    std::vector<InputWire>* ring;
    bool* full;
  } sink{&ring, &full};
  cfg.inputs.sinks.push_back(OutputSink{&sink, [](void* ctx, const InputWire& w) noexcept {
                                          auto* s = static_cast<Sink*>(ctx);
                                          if (*s->full) return false;
                                          s->ring->push_back(w);
                                          return true;
                                        }});
  Rig r(cfg);
  REQUIRE(r.strategy.out.valid());
  r.in.theo(kB, "2000.5", 21);
  REQUIRE(ring.size() == 1);
  CHECK(ring[0].key_view() == "okx:ETHUSDT");
  CHECK(ring[0].seq == 1);
  CHECK(ring[0].size == 24);
  CHECK(ring[0].len == 128);
  Theo t{};
  std::memcpy(&t, ring[0].data, sizeof t);
  CHECK(t.conf == 42);
  CHECK(t.fair == px("2000.5"));
  full = true;
  r.in.theo(kB, "2000.5", 1);
  CHECK(r.engine->stats().outputs == 2);
  CHECK(r.engine->stats().outputs_dropped == 1);
  // An unknown key or output, or a record too long: refused.
  std::array<std::byte, kMaxInputBytes + 1> big{};
  CHECK_FALSE(
      r.engine->emit(OutputId{0}, InstrumentId{9}, std::span<const std::byte>(big.data(), 8)));
  CHECK_FALSE(r.engine->emit(OutputId{3}, kA, std::span<const std::byte>(big.data(), 8)));
  CHECK_FALSE(r.engine->emit(OutputId{0}, kA, std::span<const std::byte>(big)));

  const auto outs = r.records(EventType::Output);
  REQUIRE(outs.size() == 2);
  const auto* m = reinterpret_cast<const InputMsg*>(outs[0].data());
  CHECK(m->hdr.instrument == kB);
  CHECK(m->stream == 0);
  CHECK(m->size == 24);
  CHECK(m->hdr.venue_seq == 1);
}

TEST_CASE("sim.inputs: a replay of the journal sees the same records and stale keys") {
  const auto path = (tmp_dir() / "input_streams.fmj").string();
  const InstrumentTable instruments = make_table();
  const EngineConfig cfg = make_config({stream("theo", "fair:px, half:px, conf:u32", 300),
                                        stream("beta", "k:ratio", 200, InputStale::Notify)},
                                       true);
  std::vector<Seen> recorded;
  EngineStats recorded_stats;
  {
    MsgRing ring(1 << 22);
    JournalSessionInfo info;
    info.strategy = "taker";
    info.instruments = &instruments;
    info.has_session = true;
    info.session_epoch = 1;
    JournalFileWriter fw(ring, path, info);
    REQUIRE(fw.ok());
    SimClock clock(Timestamp{1'700'000'000'000'000'000LL});
    Transport transport;
    InlineFeed feed(1 << 20);
    Taker strategy;
    Engine<Taker, SimClock, Transport, InlineFeed> engine(
        cfg, instruments, clock, transport, feed, strategy, &ring);
    engine.warm_up();
    engine.start();
    Inputs in{clock, feed, [&] {
                while (engine.step() > 0) {
                }
                fw.drain_once();
              }};
    in.book(kA, "100.00", "100.02");
    in.theo(kA, "100.01");
    in.raw(1, kA, 5);
    in.wait(150, 7);
    in.theo(kB, "200.01");
    in.wait(400, 7);  // kA's theo and beta stale
    in.theo(kA, "100.02");
    in.raw(1, kA, 6);
    in.wait(100, 7);
    engine.finish();
    fw.drain_once();
    fw.stop();
    recorded = strategy.seen;
    recorded_stats = engine.stats();
  }
  CHECK(recorded_stats.inputs_stale == 3);  // theo kA, theo kB, beta kA
  CHECK(recorded_stats.inputs_fresh == 2);
  CHECK(recorded_stats.outputs == 3);

  JournalReader reader;
  REQUIRE(reader.open(path));
  sim::ReplayTransport rt;
  sim::JournalFeed jf(reader);
  SimClock rclock(Timestamp{reader.header().start_ts_ns});
  Taker rstrategy;
  Engine<Taker, SimClock, sim::ReplayTransport, sim::JournalFeed> replay(
      cfg, instruments, rclock, rt, jf, rstrategy);
  sim::ReplayDriver driver(rclock, jf, sim::EngineHooks::for_engine(replay));
  driver.run_all();
  driver.finish();
  REQUIRE(rstrategy.seen.size() == recorded.size());
  for (std::size_t i = 0; i < recorded.size(); ++i) {
    CHECK(rstrategy.seen[i].stream == recorded[i].stream);
    CHECK(rstrategy.seen[i].key == recorded[i].key);
    CHECK(rstrategy.seen[i].stale == recorded[i].stale);
    CHECK(rstrategy.seen[i].fair_raw == recorded[i].fair_raw);
    CHECK(rstrategy.seen[i].at_ns == recorded[i].at_ns);
  }
  CHECK(replay.stats().inputs == recorded_stats.inputs);
  CHECK(replay.stats().inputs_stale == recorded_stats.inputs_stale);
  CHECK(replay.stats().outputs == recorded_stats.outputs);
}
