// [[inputs]] and [[outputs]] do not allocate (5.2): records delivered to on_input and stored as
// their key's latest, the staleness look pulling and releasing an instrument, a loading sink, and
// ctx.emit journaling and handing the record to the output's sink.
#include "alloc_counter.hpp"
#include "test_support.hpp"

#include "fastmm/core/engine.hpp"

#include <cstring>
#include <memory>

using namespace fastmm;
using fastmm::test::NoAllocScope;

namespace {

struct Theo {
  Price fair;
  std::uint32_t conf;
};

struct NullTransport {
  bool send(const EventHeader&) noexcept { return true; }
  std::size_t send(std::span<const EventHeader* const> b) noexcept { return b.size(); }
  bool supports_replace(VenueId) const noexcept { return false; }
};

struct Echo {
  std::uint64_t seen = 0;
  std::uint64_t stale = 0;
  static std::string_view name() noexcept { return "echo"; }
  template <class Ctx>
  void on_input(Ctx& ctx, const InputRecord& r) noexcept {
    if (r.stale) {
      ++stale;
      return;
    }
    if (r.stream.value != 0) return;
    ++seen;
    if (const Theo* t = ctx.template input<Theo>(r.stream, r.key))
      static_cast<void>(ctx.emit(OutputId{0}, r.key, *t));
  }
};

}  // namespace

TEST_CASE("hotpath.noalloc: inputs, staleness, a loading sink and outputs") {
  InstrumentTable table;
  Instrument i{};
  i.symbol = "BTCUSDT";
  i.base = "BTC";
  i.flags = Instrument::kEnabled;
  i.tick = Price::from_decimal("0.01").value();
  i.lot = Qty::from_decimal("0.001").value();
  REQUIRE(table.add(i));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  MsgRing journal{1 << 20};
  Echo strategy;
  EngineConfig cfg;
  cfg.venue_names = {"binance"};
  InputStreamSpec theo;
  theo.name = "theo";
  theo.schema = *parse_input_schema("fair:px, conf:u32");
  theo.max_age = milliseconds(100);
  cfg.inputs.inputs.push_back(theo);
  InputStreamSpec beta;
  beta.name = "beta";
  beta.schema = *parse_input_schema("k:ratio");
  beta.max_age = milliseconds(100);
  beta.on_stale = InputStale::Notify;
  beta.loading_factor = "BTC";
  cfg.inputs.inputs.push_back(beta);
  OutputStreamSpec out;
  out.name = "fair";
  out.schema = theo.schema;
  cfg.inputs.outputs.push_back(out);
  std::uint64_t pushed = 0;
  cfg.inputs.sinks.push_back(OutputSink{&pushed, [](void* c, const InputWire&) noexcept {
                                          ++*static_cast<std::uint64_t*>(c);
                                          return true;
                                        }});
  FactorDef f;
  f.name = "BTC";
  cfg.factors.factors.push_back(f);
  using E = Engine<Echo, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy, &journal);
  engine->warm_up();
  engine->start();

  const auto push = [&](std::uint16_t stream, const void* data, std::uint16_t size) {
    std::byte* p = feed.reserve(InputMsg::length_for(size));
    REQUIRE(p != nullptr);
    auto* m = reinterpret_cast<InputMsg*>(p);
    init_header(*m, EventType::Input, InstrumentId{0}, VenueId{}, InputMsg::length_for(size));
    m->hdr.recv_ts = clock.now();
    m->stream = stream;
    m->size = size;
    std::memcpy(m->data, data, size);
    feed.commit();
  };
  const auto drain = [&] {
    while (engine->step() > 0) {
    }
    while (journal.try_peek() != nullptr) journal.release();
  };
  {
    NoAllocScope guard(true);
    for (int round = 0; round < 3; ++round) {
      const Theo t{Price::from_int(100 + round), static_cast<std::uint32_t>(round)};
      push(0, &t, sizeof t);
      const std::int64_t k = Ratio::from_decimal("0.5").value().raw;
      push(1, &k, sizeof k);
      drain();
      for (int s = 0; s < 30; ++s) {  // 300 ms: both stale
        clock.advance(milliseconds(10));
        drain();
      }
    }
  }
  CHECK(strategy.seen == 3);
  CHECK(strategy.stale == 3);
  CHECK(pushed == 3);
  CHECK(engine->stats().inputs == 6);
  CHECK(engine->stats().inputs_stale == 6);
  CHECK(engine->stats().inputs_fresh == 4);
}
