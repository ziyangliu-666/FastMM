// [[inputs]] and [[outputs]] in a live session (live/input_reader.hpp, core/input_ring.hpp):
//   * fm-input resolves "venue:symbol", drops a key it does not know or a record of the wrong size,
//     conflates per key while the engine's ring is full, and counts a producer's gaps;
//   * a whole session takes a producer's records off its ring, its strategy sends each back out on
//     the output's ring with the "venue:symbol" key, and the journal replays exactly.
#include "integration_util.hpp"

#include "fastmm/backtest/replay.hpp"
#include "fastmm/core/input_ring.hpp"
#include "fastmm/core/journal.hpp"
#include "fastmm/live/input_reader.hpp"
#include "fastmm/live/session.hpp"
#include "fastmm/strategies/factories.hpp"
#include "fastmm/strategy.hpp"
#include "fastmm/venues/symbology.hpp"

#include <atomic>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace fastmm;
using namespace fastmm::integration;

namespace {

struct Theo {
  Price fair;
  Price half;
  std::uint32_t conf;
};

struct EchoParams {
  FASTMM_PARAMS(EchoParams)
  FASTMM_PARAM(int, factor, 2, 1, 10, "conf multiplier of the records sent back")
};

std::atomic<int> g_inputs{0};

// Sends every theo record back out on "fair" with its conf multiplied.
class InputEcho : public StrategyBase<EchoParams> {
 public:
  static constexpr std::string_view name() noexcept { return "input_echo"; }
  void on_start(auto& ctx) noexcept {
    theo_ = ctx.input_id("theo");
    fair_ = ctx.output_id("fair");
  }
  void on_input(auto& ctx, const InputRecord& r) noexcept {
    if (r.stream != theo_ || r.stale) return;
    g_inputs.fetch_add(1, std::memory_order_relaxed);
    Theo t = *r.as<Theo>();
    t.conf *= static_cast<std::uint32_t>(params().factor);
    static_cast<void>(ctx.emit(fair_, r.key, t));
  }

 private:
  InputId theo_{};
  OutputId fair_{};
};

InputsConfig one_stream(bool conflate) {
  InputsConfig c;
  InputStreamSpec s;
  s.name = "theo";
  s.schema = *parse_input_schema("fair:px, half:px, conf:u32");
  s.conflate = conflate;
  s.ring_bytes = 1 << 14;
  c.inputs.push_back(s);
  return c;
}

InstrumentTable two_instruments() {
  InstrumentTable t;
  Instrument i{};
  i.symbol = "BTCUSDT";
  i.venue = VenueId{0};
  i.flags = Instrument::kEnabled;
  i.tick = Price::from_decimal("0.01").value();
  i.lot = Qty::from_decimal("0.001").value();
  REQUIRE(t.add(i));
  i.symbol = "ETHUSDT";
  i.venue = VenueId{1};
  REQUIRE(t.add(i));
  return t;
}

std::string fresh(const std::string& name) {
  const auto p = fastmm::test::tmp_dir() / name;
  std::filesystem::remove(p);
  return p.string();
}

std::vector<InputMsg> drain(MsgRing& ring) {
  std::vector<InputMsg> out;
  while (const std::byte* p = ring.try_peek()) {
    InputMsg m{};
    std::memcpy(&m, p, reinterpret_cast<const EventHeader*>(p)->len);
    out.push_back(m);
    ring.release();
  }
  return out;
}

}  // namespace

TEST_CASE("input reader: keys, sizes, conflation and gaps") {
  const InstrumentTable table = two_instruments();
  venues::SymbolTable symbols;
  REQUIRE(symbols.build(table));
  const InputsConfig cfg = one_stream(true);
  MsgRing engine(1 << 10);  // two records of 512 bytes
  int wakes = 0;
  const std::string name = "input-reader-" + std::to_string(::getpid());
  live::InputReader reader(cfg, name, symbols, {"binance", "okx"}, engine, [&] { ++wakes; });
  REQUIRE(reader.open().has_value());
  CHECK(reader.path(0) == input_ring_path(name, "theo"));
  auto w = InputWriter::open(reader.path(0));
  REQUIRE(w.has_value());

  const Theo t{Price::from_decimal("100").value(), Price::from_decimal("0.1").value(), 1};
  CHECK(w->write("binance:BTCUSDT", t, 5));
  CHECK(w->write("ETHUSDT", t));                         // a bare symbol one venue lists
  CHECK(w->write("okx:BTCUSDT", t));                     // okx does not list it
  CHECK(w->write("binance:BTCUSDT", std::uint64_t{1}));  // not the schema's size
  CHECK(reader.poll());
  CHECK(wakes == 1);
  std::vector<InputMsg> got = drain(engine);
  REQUIRE(got.size() == 2);
  CHECK(got[0].hdr.type == EventType::Input);
  CHECK(got[0].hdr.instrument == InstrumentId{0});
  CHECK(got[0].hdr.exch_ts.ns == 5);
  CHECK(got[0].hdr.venue_seq == 1);
  CHECK(got[0].size == sizeof(Theo));
  CHECK(got[0].hdr.len == 128);
  CHECK(got[1].hdr.instrument == InstrumentId{1});
  CHECK(reader.stats().unknown_key == 1);
  CHECK(reader.stats().bad_record == 1);

  // The engine's ring holds 8 records of 128 bytes: later ones wait, the newest of each key.
  for (std::uint32_t k = 0; k < 12; ++k) {
    Theo x = t;
    x.conf = k;
    CHECK(w->write(k % 2 == 0 ? "binance:BTCUSDT" : "okx:ETHUSDT", x));
  }
  static_cast<void>(reader.poll());
  CHECK(reader.stats().conflated == 2);
  got = drain(engine);
  CHECK(got.size() == 8);
  static_cast<void>(reader.poll());  // the waiting newest of each key
  got = drain(engine);
  REQUIRE(got.size() == 2);
  Theo last{};
  std::memcpy(&last, got[0].data, sizeof last);
  CHECK(last.conf == 10);
  std::memcpy(&last, got[1].data, sizeof last);
  CHECK(last.conf == 11);
  CHECK(reader.stats().records == 12);
  CHECK(reader.stats().gaps == 0);
}

TEST_CASE("input streams session: a producer's records come back out on the output's ring") {
  static const bool registered = [] {
    register_strategy<InputEcho>(StrategyRegistry::instance());
    return true;
  }();
  static_cast<void>(registered);
  g_inputs = 0;
  ServerFixture fx;
  Config cfg = sim_local_config(fx, false);
  cfg.engine.name = "input-streams-" + std::to_string(::getpid());
  cfg.engine.epoch_file = fresh("input-streams.epoch");
  cfg.engine.kill_file = fresh("input-streams.kill");
  cfg.engine.journal = true;
  cfg.strategy.name = "input_echo";
  cfg.strategy.params.clear();
  InputSection in;
  in.name = "theo";
  in.schema = "fair:px, half:px, conf:u32";
  in.max_age_ms = 0;
  cfg.inputs.push_back(in);
  OutputSection out;
  out.name = "fair";
  out.schema = in.schema;
  cfg.outputs.push_back(out);

  live::LiveOptions o;
  o.dry_run = true;
  o.duration_ns = seconds(3).ns;
  o.journal_path = fresh("input-streams.fmj");
  o.status_path = fresh("input-streams.status");
  o.program = "input-streams-test";

  // A dry run runs as <name>-dryrun, its rings too.
  const std::string in_path = input_ring_path(cfg.engine.name + "-dryrun", "theo");
  const std::string out_path = output_ring_path(cfg.engine.name + "-dryrun", "fair");
  std::vector<InputWire> back;
  std::atomic<bool> done{false};
  std::thread producer([&] {
    std::optional<InputWriter> w;
    std::optional<OutputReader> r;
    std::uint32_t sent = 0;
    const std::int64_t until = steady_now().ns + seconds(10).ns;
    while (!done.load() && steady_now().ns < until) {
      if (!w) {
        if (auto x = InputWriter::open(in_path); x) w.emplace(std::move(*x));
      }
      if (!r) {
        if (auto x = OutputReader::open(out_path); x) r.emplace(std::move(*x));
      }
      if (w && sent < 20) {
        const Theo t{
            Price::from_decimal("100").value(), Price::from_decimal("0.1").value(), ++sent};
        static_cast<void>(w->write("sim:BTCUSDT", t));
      }
      if (r) {
        while (const InputWire* rec = r->read()) back.push_back(*rec);
      }
      sleep_for(milliseconds(20));
    }
  });
  const int rc = live::run_live(cfg, o);
  done = true;
  producer.join();
  REQUIRE(rc == live::kExitOk);
  CHECK(g_inputs.load() == 20);
  REQUIRE(back.size() == 20);
  CHECK(back[0].key_view() == "sim:BTCUSDT");
  Theo t{};
  std::memcpy(&t, back[19].data, sizeof t);
  CHECK(t.conf == 40);
  CHECK(back[19].seq == 20);

  // The journal has the records, and a replay sends the same orders and emits the same records.
  JournalReader jr;
  REQUIRE(jr.open(o.journal_path));
  int inputs = 0;
  int outputs = 0;
  jr.for_each([&](const EventHeader* h) {
    inputs += h->type == EventType::Input ? 1 : 0;
    outputs += h->type == EventType::Output ? 1 : 0;
  });
  CHECK(inputs == 20);
  CHECK(outputs == 20);
  const bt::ReplayResult rr = bt::replay_journal(o.journal_path);
  INFO("expected: " << rr.expected_message);
  INFO("actual:   " << rr.actual_message);
  CHECK(rr.ok());
  CHECK(file_inode(in_path) == 0);  // the session removes its rings
  CHECK(file_inode(out_path) == 0);
}
