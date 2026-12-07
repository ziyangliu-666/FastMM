#include "fastmm/config/config.hpp"

#include "test_support.hpp"

#include "fastmm/config/env_subst.hpp"
#include "fastmm/core/engine_config.hpp"

#include <cstdlib>
#include <filesystem>

using namespace fastmm;

namespace {
std::filesystem::path configs_dir() {
  return fastmm::test::fixtures_dir().parent_path().parent_path() / "configs";
}

const char* kMinimal = R"(
[engine]
name = "t"
[venues.sim]
kind = "sim"
[[instruments]]
venue = "sim"
symbol = "BTCUSDT"
tick = "0.01"
lot = 0.001
[strategy]
name = "basic_mm"
[strategy.params]
half_spread_bps = 5
levels = 2
[risk]
max_position = "0.5"
max_open_orders = 4
)";
}  // namespace

TEST_CASE("core.config: shipped configs parse, validate and build instruments") {
  setenv("FASTMM_SIM_API_KEY", "k", 1);
  setenv("FASTMM_SIM_API_SECRET", "s", 1);
  for (const char* name : {"sim-local.toml", "backtest-example.toml"}) {
    CAPTURE(name);
    const Config cfg = Config::load((configs_dir() / name).string());
    CHECK(cfg.warnings.empty());
    CHECK(cfg.strategy.name == "basic_mm");
    REQUIRE(cfg.venues.size() == 1);
    REQUIRE(cfg.instruments.size() == 1);
    CHECK(cfg.instruments[0].tick == "0.01");
    const InstrumentTable t = load_instruments(cfg);
    REQUIRE(t.size() == 1);
    CHECK(t.get(InstrumentId{0}).tick == Price::from_decimal("0.01").value());
    CHECK(t.get(InstrumentId{0}).symbol == "BTCUSDT");
    CHECK(t.get(InstrumentId{0}).enabled());
    const RiskLimits l = cfg.risk_limits();
    CHECK(l.max_order_qty == Qty::from_decimal("0.01").value());
    CHECK(l.stp);
    const QuoteParams q = cfg.quote_params();
    CHECK(q.min_requote_ticks == cfg.engine.min_requote_ticks);
    CHECK(cfg.hash != 0);
  }
  const Config sim = Config::load((configs_dir() / "sim-local.toml").string());
  CHECK(sim.venues[0].api_key == "k");
  CHECK(sim.venues[0].api_secret == "s");
  CHECK(sim.venues[0].fees.maker_bps == doctest::Approx(1.0));
  CHECK(sim.sim.get_int("seed") == 7);
  CHECK(sim.sim.get_string("start_mid") == "60000");
  CHECK(sim.sim.get_double("p_drop") == doctest::Approx(0.0));
  CHECK(sim.log_level() == LogLevel::Info);
  CHECK(sim.spin_mode() == SpinMode::Adaptive);
  CHECK(sim.venue_id("sim") == VenueId{0});
  CHECK_FALSE(sim.venue_id("nope").valid());
  const Config bt = Config::load((configs_dir() / "backtest-example.toml").string());
  CHECK(bt.backtest.get_string("fill_model") == "l2_queue");
  CHECK(bt.backtest.get_double("queue_conservatism") == doctest::Approx(0.5));
  CHECK(bt.venues[0].fees.maker_bps == doctest::Approx(10.0));  // Binance spot VIP 0
  CHECK(bt.strategy.params.at("level_step_ticks") == "5");
  CHECK(bt.strategy.params.at("half_spread_bps") == "0.01");  // shortest round-trip form
}

TEST_CASE("core.config: minimal parse, float decimals stringified exactly, defaults") {
  const Config cfg = Config::parse(kMinimal);
  CHECK(cfg.instruments[0].lot == "0.001");
  CHECK(cfg.strategy.params.at("half_spread_bps") == "5");
  CHECK(cfg.strategy.params.at("levels") == "2");
  CHECK(cfg.engine.max_events_per_step == 64);
  CHECK(cfg.engine.feed_budget_per_ring == 64);
  CHECK_FALSE(cfg.engine.net_spin_dedicated);
  CHECK(cfg.risk.max_open_orders == 4);
  CHECK(cfg.risk_limits().max_position == Qty::from_decimal("0.5").value());
  const InstrumentTable t = load_instruments(cfg);
  CHECK(t.get(InstrumentId{0}).lot == Qty::from_decimal("0.001").value());
  CHECK(t.get(InstrumentId{0}).min_qty == Qty::from_decimal("0.001").value());  // defaults to lot
}

TEST_CASE("core.config: feed_budget_per_ring and net_spin_dedicated") {
  const Config cfg =
      Config::parse("[engine]\nfeed_budget_per_ring = 1\nnet_spin_dedicated = true\n");
  CHECK(cfg.engine.feed_budget_per_ring == 1);
  CHECK(cfg.engine.net_spin_dedicated);
  CHECK(cfg.effective_toml().find("feed_budget_per_ring = 1") != std::string::npos);
  CHECK(cfg.effective_toml().find("net_spin_dedicated = true") != std::string::npos);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nfeed_budget_per_ring = 0\n"),
                       doctest::Contains("feed_budget_per_ring must be >= 1"),
                       ConfigError);
}

TEST_CASE("core.config: [engine] order_slots") {
  CHECK(Config::parse("[engine]\n").engine.order_slots == 4096);
  CHECK(Config::parse("[engine]\n").effective_toml().find("order_slots") == std::string::npos);
  const Config cfg = Config::parse("[engine]\norder_slots = 20000\n");
  CHECK(cfg.engine.order_slots == 20'000);
  CHECK(cfg.effective_toml().find("order_slots = 20000") != std::string::npos);
  CHECK(Config::parse(cfg.effective_toml()).engine.order_slots == 20'000);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\norder_slots = 10\n"),
                       doctest::Contains("order_slots must be in [64, 1048576]"),
                       ConfigError);
}

TEST_CASE("core.config: instance_lock, lock_file and handoff_timeout_ms") {
  const Config defaults = Config::parse("[engine]\n");
  CHECK_FALSE(defaults.engine.instance_lock);
  CHECK(defaults.engine.lock_file.empty());
  CHECK(defaults.engine.handoff_timeout_ms == 75'000);
  const Config cfg = Config::parse(
      "[engine]\ninstance_lock = true\nlock_file = \"/run/mm.lock\"\nhandoff_timeout_ms = 5000\n");
  CHECK(cfg.engine.instance_lock);
  CHECK(cfg.engine.lock_file == "/run/mm.lock");
  CHECK(cfg.engine.handoff_timeout_ms == 5000);
  CHECK(cfg.effective_toml().find("instance_lock = true") != std::string::npos);
  CHECK(cfg.effective_toml().find("handoff_timeout_ms = 5000") != std::string::npos);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nhandoff_timeout_ms = 0\n"),
                       doctest::Contains("handoff_timeout_ms must be > 0"),
                       ConfigError);
}

TEST_CASE("core.config: cpu_dma_latency_us") {
  CHECK(Config::parse(kMinimal).engine.cpu_dma_latency_us == -1);
  const Config cfg = Config::parse("[engine]\ncpu_dma_latency_us = 0\n");
  CHECK(cfg.engine.cpu_dma_latency_us == 0);
  CHECK(cfg.effective_toml().find("cpu_dma_latency_us = 0") != std::string::npos);
  CHECK(Config::parse("[engine]\ncpu_dma_latency_us = 20\n").engine.cpu_dma_latency_us == 20);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\ncpu_dma_latency_us = -2\n"),
                       doctest::Contains("cpu_dma_latency_us must be -1"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\ncpu_dma_latency_us = 2147483648\n"),
                       doctest::Contains("cpu_dma_latency_us must be -1"),
                       ConfigError);
}

TEST_CASE("core.config: log_irq_affinity") {
  CHECK_FALSE(Config::parse(kMinimal).engine.log_irq_affinity);
  const Config cfg = Config::parse("[engine]\nlog_irq_affinity = true\n");
  CHECK(cfg.engine.log_irq_affinity);
  CHECK(cfg.effective_toml().find("log_irq_affinity = true") != std::string::npos);
}

TEST_CASE("core.config: rt_priority and net_rt_priority") {
  const Config def = Config::parse(kMinimal);
  CHECK(def.engine.rt_priority == 0);
  CHECK(def.engine.net_rt_priority == 0);
  const Config cfg = Config::parse("[engine]\nrt_priority = 80\nnet_rt_priority = 1\n");
  CHECK(cfg.engine.rt_priority == 80);
  CHECK(cfg.engine.net_rt_priority == 1);
  CHECK(cfg.effective_toml().find("rt_priority = 80") != std::string::npos);
  CHECK(cfg.effective_toml().find("net_rt_priority = 1") != std::string::npos);
  CHECK(Config::parse("[engine]\nrt_priority = 99\n").engine.rt_priority == 99);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nrt_priority = 100\n"),
                       doctest::Contains("rt_priority must be 0 (off) or 1..99"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nrt_priority = -1\n"),
                       doctest::Contains("rt_priority must be 0 (off) or 1..99"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nnet_rt_priority = 100\n"),
                       doctest::Contains("net_rt_priority must be 0 (off) or 1..99"),
                       ConfigError);
}

TEST_CASE("core.config: env substitution only in venues, missing var is an error") {
  setenv("FASTMM_T_URL", "wss://x", 1);
  unsetenv("FASTMM_MISSING");
  const Config ok = Config::parse(R"(
[venues.v]
kind = "bybit"
ws_url = "${FASTMM_T_URL}/public"
[strategy]
name = "${FASTMM_T_URL}"
)");
  CHECK(ok.venues[0].ws_url == "wss://x/public");
  CHECK(ok.strategy.name == "${FASTMM_T_URL}");  // not substituted outside [venues.*]
  CHECK_THROWS_WITH_AS(
      Config::parse("[venues.v]\nkind = \"bybit\"\napi_key = \"${FASTMM_MISSING}\"\n"),
      doctest::Contains("FASTMM_MISSING"),
      ConfigError);
  Config::LoadOptions no_env;
  no_env.substitute_env = false;
  const Config raw =
      Config::parse("[venues.v]\nkind = \"bybit\"\nws_url = \"${FASTMM_T_URL}\"\n", no_env);
  CHECK(raw.venues[0].ws_url == "${FASTMM_T_URL}");
  CHECK(substitute_env("a${FASTMM_T_URL}b").value() == "awss://xb");
  CHECK(substitute_env("${").error().find("unterminated") != std::string::npos);
  CHECK(has_env_reference("${X}"));
  CHECK_FALSE(has_env_reference("plain"));
}

TEST_CASE("core.config: inline secret guard and redaction") {
  const std::string inline_secret =
      "[venues.v]\nkind = \"binance_spot\"\napi_secret = "
      "\"0123456789abcdef0123456789abcdef0123456789\"\n";
  CHECK_THROWS_WITH_AS(
      Config::parse(inline_secret), doctest::Contains("inline secret"), ConfigError);
  Config::LoadOptions allow;
  allow.allow_inline_secrets = true;
  const Config cfg = Config::parse(inline_secret, allow);
  CHECK(cfg.venues[0].api_secret.size() == 42);
  const std::string dump = cfg.redacted();
  CHECK(dump.find("0123456789abcdef") == std::string::npos);
  CHECK(dump.find("api_secret = \"***\"") != std::string::npos);
  CHECK(dump.find("[venues.v]") != std::string::npos);
  // short values are not treated as secrets
  const Config short_ok = Config::parse("[venues.v]\nkind = \"sim\"\napi_key = \"short\"\n");
  CHECK(short_ok.venues[0].api_key == "short");
}

TEST_CASE("core.config: api_passphrase is a credential: substituted, masked, not journaled") {
  setenv("FASTMM_T_PASS", "pass-phrase-1", 1);
  const Config cfg = Config::parse(
      "[venues.o]\nkind = \"okx\"\napi_key = \"k\"\napi_passphrase = \"${FASTMM_T_PASS}\"\n");
  REQUIRE(cfg.venues.size() == 1);
  CHECK(cfg.venues[0].api_passphrase == "pass-phrase-1");
  CHECK(cfg.venues[0].extra.count("api_passphrase") == 0);  // generic, not the connector's
  const std::string dump = cfg.redacted();
  CHECK(dump.find("pass-phrase-1") == std::string::npos);
  CHECK(dump.find("api_passphrase = \"***\"") != std::string::npos);
  CHECK(cfg.effective_toml().find("pass-phrase-1") == std::string::npos);
  CHECK(cfg.effective_toml().find("api_passphrase") == std::string::npos);
  CHECK_THROWS_WITH_AS(Config::parse("[venues.o]\nkind = \"okx\"\napi_passphrase = "
                                     "\"0123456789abcdef0123456789abcdef0123\"\n"),
                       doctest::Contains("inline secret"),
                       ConfigError);
}

TEST_CASE("core.config: [strategy] state_file and state_interval_s round-trip") {
  const Config plain = Config::parse("[strategy]\nname = \"basic_mm\"\n");
  CHECK(plain.strategy.state_file.empty());
  CHECK(plain.strategy.state_interval_s == 300);
  CHECK(plain.effective_toml().find("state_") == std::string::npos);
  const Config cfg = Config::parse(
      "[strategy]\nname = \"basic_mm\"\nstate_file = \"runs/mm.state\"\nstate_interval_s = 60\n");
  CHECK(cfg.strategy.state_file == "runs/mm.state");
  CHECK(cfg.strategy.state_interval_s == 60);
  const Config again = Config::parse(cfg.effective_toml());
  CHECK(again.strategy.state_file == "runs/mm.state");
  CHECK(again.strategy.state_interval_s == 60);
  CHECK_THROWS_WITH_AS(Config::parse("[strategy]\nname = \"basic_mm\"\nstate_interval_s = 0\n"),
                       doctest::Contains("state_interval_s must be > 0"),
                       ConfigError);
  CHECK(plain.engine.checkpoint_s == 0);
  const Config snap =
      Config::parse("[engine]\ncheckpoint_s = 30\n[strategy]\nname = \"basic_mm\"\n");
  CHECK(Config::parse(snap.effective_toml()).engine.checkpoint_s == 30);
  CHECK_THROWS_WITH_AS(
      Config::parse("[engine]\ncheckpoint_s = -1\n[strategy]\nname = \"basic_mm\"\n"),
      doctest::Contains("checkpoint_s must be >= 0"),
      ConfigError);
  CHECK_THROWS_WITH_AS(
      Config::parse("[strategy]\nname = \"basic_mm\"\nstate_snapshot_interval_s = 30\n"),
      doctest::Contains("unknown key 'strategy.state_snapshot_interval_s'"),
      ConfigError);
}

TEST_CASE("core.config: validation errors carry line numbers, unknown keys are errors") {
  auto line_of = [](const char* toml) {
    try {
      Config::parse(toml);
    } catch (const ConfigError& e) {
      return e.line();
    }
    return -1;
  };
  CHECK(line_of("[engine]\nname = 5\n") == 2);          // wrong type
  CHECK(line_of("[venues.v]\nws_url = \"x\"\n") == 1);  // missing required kind
  CHECK(line_of("[venues.v]\nkind = \"sim\"\n[[instruments]]\nvenue = \"nope\"\nsymbol = "
                "\"X\"\ntick = \"1\"\nlot = \"1\"\n") == 4);
  CHECK(line_of("[engine]\nspin_mode = \"turbo\"\n") == 2);
  CHECK(line_of("[engine\n") == 1);                         // syntax error
  CHECK(line_of("[engine]\nmd_ring_bytes = 1000\n") == 1);  // not a power of two
  CHECK(line_of("[logging]\nlevel = \"loud\"\n") == 0);     // semantic error without position
  CHECK_THROWS_AS(Config::parse("[logging]\nlevel = \"loud\"\n"), ConfigError);
  CHECK_THROWS_AS(Config::load("/nonexistent/file.toml"), ConfigError);
  // An unknown key or section is an error with its line: a misspelled key would leave the real
  // one at its default.
  CHECK(line_of("[engine]\nbogus = 1\n") == 2);
  CHECK(line_of("[weird]\nx = 1\n") == 1);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nbogus = 1\n"),
                       doctest::Contains("unknown key 'engine.bogus'"),
                       ConfigError);
  // `venues.v.foo` belongs to the connector, which checks it when it validates the section
  // (fastmm::venues::validate_venues).
  const Config w = Config::parse("[venues.v]\nkind = \"sim\"\nfoo = \"bar\"\n");
  CHECK(w.warnings.empty());
  CHECK(w.venues[0].extra.at("foo") == "bar");
  // instrument loader errors
  CHECK_THROWS_WITH_AS(
      load_instruments(Config::parse("[venues.v]\nkind = \"sim\"\n[[instruments]]\nvenue = "
                                     "\"v\"\nsymbol = \"X\"\ntick = \"0\"\nlot = \"1\"\n")),
      doctest::Contains("tick must be > 0"),
      ConfigError);
  CHECK_THROWS_WITH_AS(
      load_instruments(Config::parse("[venues.v]\nkind = \"sim\"\n[[instruments]]\nvenue = "
                                     "\"v\"\nsymbol = \"X\"\ntick = \"abc\"\nlot = \"1\"\n")),
      doctest::Contains("not a valid decimal"),
      ConfigError);
  CHECK_THROWS_WITH_AS(load_instruments(Config::parse(
                           "[venues.v]\nkind = \"sim\"\n[[instruments]]\nvenue = \"v\"\nsymbol = "
                           "\"X\"\ntick = \"1\"\nlot = \"1\"\n[[instruments]]\nvenue = "
                           "\"v\"\nsymbol = \"X\"\ntick = \"1\"\nlot = \"1\"\n")),
                       doctest::Contains("duplicate symbol"),
                       ConfigError);
  const Config opt = Config::parse(
      "[venues.v]\nkind = \"sim\"\n[[instruments]]\nvenue = \"v\"\nsymbol = "
      "\"BTC-27DEC24-100000-C\"\ntick = \"0.5\"\nlot = \"1\"\nasset_class = \"option\"\nstrike = "
      "100000\noption_type = \"call\"\nexpiry = \"2024-12-27T08:00:00Z\"\ncontract_multiplier = "
      "\"0.01\"\n");
  const InstrumentTable t = load_instruments(opt);
  CHECK(t.get(InstrumentId{0}).option_type == OptionType::Call);
  CHECK(t.get(InstrumentId{0}).strike == Price::from_int(100000));
  CHECK(t.get(InstrumentId{0}).expiry_ns == 1735286400LL * 1'000'000'000LL);
  CHECK(t.get(InstrumentId{0}).contract_multiplier == Qty::from_decimal("0.01").value());
  CHECK(t.get(InstrumentId{0}).is_derivative());
}

TEST_CASE("core.config: venue keys the generic parser does not read are kept for their connector") {
  const Config cfg = Config::parse(R"(
[venues.b]
kind = "binance_spot"
stale_ms = 10000
order_api = "rest"
cancel_on_order_channel_loss = false
not_a_real_key = 1

[[instruments]]
venue = "b"
symbol = "BTCUSDT"
tick = "0.01"
lot = "0.00001"
)");
  const VenueSection& v = cfg.venues.at(0);
  CHECK(v.extra.at("stale_ms") == "10000");
  CHECK(v.extra.at("order_api") == "rest");
  CHECK(v.extra.at("cancel_on_order_channel_loss") == "false");
  CHECK(v.extra.count("not_a_real_key") == 1);
  // The line of every one of them, so the connector can report it the way the schema does.
  CHECK(v.extra_lines.at("stale_ms") == 4);
  CHECK(v.extra_lines.at("not_a_real_key") == 7);
  // The central schema knows none of these keys, so it neither warns nor type-checks: the venue
  // does both (tests/venues/registry_test.cpp).
  CHECK(cfg.warnings.empty());
  CHECK_NOTHROW(static_cast<void>(
      Config::parse("[venues.b]\nkind = \"binance_spot\"\nstale_ms = \"soon\"\n")));
}

TEST_CASE("core.config: shipped venue configs load without warnings") {
  ConfigLoadOptions opts;
  opts.substitute_env = false;  // keep ${FASTMM_*} references; no secrets needed to validate
  for (const char* name : {"binance-testnet.toml",
                           "bybit-testnet.toml",
                           "deribit-testnet.toml",
                           "gemini-sandbox.toml",
                           "okx-demo.toml",
                           "sim-local.toml",
                           "sim-local-tls.toml"}) {
    const Config cfg = Config::load((configs_dir() / name).string(), opts);
    INFO(name);
    for (const auto& w : cfg.warnings) MESSAGE(w);
    CHECK(cfg.warnings.empty());
  }
}

TEST_CASE("core.config: engine tsc_recalibrate_s defaults to 10, 0 disables, negative rejected") {
  CHECK(Config::parse("[engine]\nname = \"x\"\n").engine.tsc_recalibrate_s == 10);
  CHECK(Config::parse("[engine]\ntsc_recalibrate_s = 0\n").engine.tsc_recalibrate_s == 0);
  CHECK(Config::parse("[engine]\ntsc_recalibrate_s = 3\n").warnings.empty());
  CHECK_THROWS_AS(Config::parse("[engine]\ntsc_recalibrate_s = -1\n"), ConfigError);
}

TEST_CASE("config: engine net_backend selects the network reactor") {
  CHECK(Config::parse("[engine]\n").engine.net_backend == "epoll");
  const Config c = Config::parse("[engine]\nnet_backend = \"io_uring\"\n");
  CHECK(c.engine.net_backend == "io_uring");
  CHECK(c.warnings.empty());
  CHECK(c.redacted().find("net_backend = \"io_uring\"") != std::string::npos);
  int line = -1;
  try {
    static_cast<void>(Config::parse("[engine]\nnet_backend = \"kqueue\"\n"));
  } catch (const ConfigError& e) {
    line = e.line();
  }
  CHECK(line == 2);
}

TEST_CASE("core.config: [engine] on_kill defaults to exit, accepts stay and rejects other values") {
  CHECK(Config::parse("[engine]\nname = \"x\"\n").engine.on_kill == "exit");
  const Config stay = Config::parse("[engine]\non_kill = \"stay\"\n");
  CHECK(stay.engine.on_kill == "stay");
  CHECK(stay.warnings.empty());
  // The effective configuration (journal header) carries it and round-trips.
  CHECK(Config::parse(stay.effective_toml()).engine.on_kill == "stay");
  CHECK(stay.effective_hash() != Config::parse("[engine]\n").effective_hash());
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\non_kill = \"restart\"\n"),
                       doctest::Contains("on_kill must be exit|stay"),
                       ConfigError);
}

TEST_CASE("core.config: [engine] base_flows, base_flows_settle_s and base_flows_from") {
  const Config none = Config::parse("[engine]\n");
  CHECK(none.engine.base_flows == "off");
  CHECK(none.engine.base_flows_settle_s == 30);
  CHECK(none.engine.base_flows_from == "session");
  const Config on = Config::parse(
      "[engine]\nbase_flows = \"adjust\"\nbase_flows_settle_s = 60\nbase_flows_from = \"zero\"\n");
  CHECK(on.warnings.empty());
  const Config back = Config::parse(on.effective_toml());
  CHECK(back.engine.base_flows == "adjust");
  CHECK(back.engine.base_flows_settle_s == 60);
  CHECK(back.engine.base_flows_from == "zero");
  CHECK(on.effective_hash() != none.effective_hash());
  CHECK(base_flows_of(on.engine.base_flows) == BaseFlows::Adjust);
  CHECK(base_flows_of("report") == BaseFlows::Report);
  CHECK(base_flows_of(none.engine.base_flows) == BaseFlows::Off);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nbase_flows = \"book\"\n"),
                       doctest::Contains("base_flows must be off|report|adjust"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nbase_flows_from = \"start\"\n"),
                       doctest::Contains("base_flows_from must be session|zero"),
                       ConfigError);
  CHECK_THROWS_AS(Config::parse("[engine]\nbase_flows_settle_s = -1\n"), ConfigError);
}

TEST_CASE("core.config: [engine] threading is split or single, and single takes one venue") {
  CHECK(Config::parse("[engine]\n").engine.threading == "split");
  CHECK_FALSE(Config::parse("[engine]\n").single_threaded());
  const Config single = Config::parse("[engine]\nthreading = \"single\"\n");
  CHECK(single.single_threaded());
  CHECK(single.warnings.empty());
  CHECK(Config::parse(single.effective_toml()).single_threaded());
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nthreading = \"inline\"\n"),
                       doctest::Contains("threading must be split|single"),
                       ConfigError);
  const char* two = R"([engine]
threading = "single"
[venues.a]
kind = "binance"
[venues.b]
kind = "binance"
)";
  CHECK_THROWS_WITH_AS(
      Config::parse(two), doctest::Contains("threading = \"single\" runs one venue"), ConfigError);
}

namespace {
// ETHBTC settles in BTC, BTCUSDT in USDT; `accounting` is appended as it is.
std::string two_currencies(const std::string& accounting, const std::string& risk = "") {
  return R"([venues.sim]
kind = "sim"
[[instruments]]
venue = "sim"
symbol = "BTCUSDT"
base = "BTC"
quote = "USDT"
tick = "0.01"
lot = "0.001"
[[instruments]]
venue = "sim"
symbol = "ETHBTC"
base = "ETH"
quote = "BTC"
tick = "0.00001"
lot = "0.001"
[strategy]
name = "basic_mm"
[risk]
)" + risk +
         "\n" + accounting;
}
std::string plan_error(const Config& cfg) {
  std::string warning;
  const std::vector<std::string> venues{"sim"};
  const auto p = session_fx_plan(load_instruments(cfg),
                                 cfg.accounting,
                                 venues,
                                 false,
                                 cfg.risk_limits().reads_totals(),
                                 &warning);
  return p ? warning : p.error();
}
}  // namespace

TEST_CASE("core.config: [accounting] parses, round-trips and prices each currency") {
  const Config cfg = Config::parse(two_currencies(
      "[accounting]\nreporting_currency = \"USDT\"\n[accounting.fx]\nBTC = \"sim:BTCUSDT\"\n"));
  CHECK(cfg.warnings.empty());
  CHECK(cfg.accounting.reporting_currency == "USDT");
  CHECK(cfg.accounting.fx.at("BTC") == "sim:BTCUSDT");
  const Config again = Config::parse(cfg.effective_toml());
  CHECK(again.accounting.fx == cfg.accounting.fx);
  CHECK(again.effective_hash() == cfg.effective_hash());
  CHECK(cfg.redacted().find("BTC = \"sim:BTCUSDT\"") != std::string::npos);
  const std::vector<std::string> venues{"sim"};
  const auto plan = build_fx_plan(load_instruments(cfg), cfg.accounting, venues);
  REQUIRE(plan.has_value());
  CHECK(plan->active());
  CHECK(plan->ccy[1] == 1);  // ETHBTC in BTC
  CHECK(plan->sources[1].instrument == InstrumentId{0});
  CHECK(plan->stale == seconds(60));  // stale_fx_ms by default
}

TEST_CASE("core.config: [accounting] stale_fx_ms sets the FX rates' age limit and round-trips") {
  const std::string text = two_currencies(
      "[accounting]\nreporting_currency = \"USDT\"\nstale_fx_ms = 0\n[accounting.fx]\nBTC = "
      "\"sim:BTCUSDT\"\n");
  const Config cfg = Config::parse(text);
  CHECK(cfg.warnings.empty());
  CHECK(cfg.accounting.stale_fx_ms == 0);
  const Config again = Config::parse(cfg.effective_toml());
  CHECK(again.accounting.stale_fx_ms == 0);
  CHECK(again.effective_hash() == cfg.effective_hash());
  const std::vector<std::string> venues{"sim"};
  const auto plan = build_fx_plan(load_instruments(cfg), cfg.accounting, venues);
  REQUIRE(plan.has_value());
  CHECK(plan->stale.ns == 0);
  CHECK_THROWS_AS(static_cast<void>(Config::parse(two_currencies(
                      "[accounting]\nreporting_currency = \"USDT\"\nstale_fx_ms = -1\n"))),
                  ConfigError);
}

TEST_CASE("core.config: a single-currency configuration needs no [accounting] and is unchanged") {
  const Config cfg = Config::parse(kMinimal);
  CHECK_FALSE(cfg.accounting.configured());
  CHECK(cfg.effective_toml().find("accounting") == std::string::npos);
  CHECK(cfg.redacted().find("accounting") == std::string::npos);
  const std::vector<std::string> venues{"sim"};
  const auto plan = build_fx_plan(load_instruments(cfg), cfg.accounting, venues);
  REQUIRE(plan.has_value());
  CHECK_FALSE(plan->active());
}

TEST_CASE("core.config: [accounting] sources are checked at load") {
  const auto err = [](const std::string& text) -> std::string {
    try {
      static_cast<void>(Config::parse(text));
    } catch (const ConfigError& e) {
      return e.what();
    }
    return "";
  };
  CHECK(err(two_currencies("[accounting.fx]\nBTC = \"sim:BTCUSDT\"\n"))
            .find("needs [accounting] reporting_currency") != std::string::npos);
  CHECK(
      err(two_currencies(
              "[accounting]\nreporting_currency = \"USDT\"\n[accounting.fx]\nBTC = \"sim:XYZ\"\n"))
          .find("XYZ is not in [[instruments]]") != std::string::npos);
  CHECK(err(two_currencies("[accounting]\nreporting_currency = \"USDT\"\n[accounting.fx]\nBTC = "
                           "\"other:BTCUSDT\"\n"))
            .find("unknown venue 'other'") != std::string::npos);
  CHECK(
      err(two_currencies(
              "[accounting]\nreporting_currency = \"USDT\"\n[accounting.fx]\nBTC = \"BTCUSDT\"\n"))
          .find("expected \"venue:symbol\"") != std::string::npos);
  CHECK(err(two_currencies("[accounting]\nreporting_currency = \"USDT\"\n[accounting.fx]\nUSDT = "
                           "\"sim:BTCUSDT\"\n"))
            .find("needs no source") != std::string::npos);
  CHECK(err(two_currencies("[accounting]\nreporting_currency = \"TOOLONGCCY\"\n"))
            .find("1 to 8 characters") != std::string::npos);
}

TEST_CASE("core.config: a settlement currency without a source is refused while a limit reads it") {
  const std::string no_source = "[accounting]\nreporting_currency = \"USDT\"\n";
  for (const char* limit :
       {"max_loss = \"100\"", "max_gross_notional = \"100\"", "max_net_notional = \"100\""}) {
    INFO(limit);
    const std::string e = plan_error(Config::parse(two_currencies(no_source, limit)));
    CHECK(e.find("ETHBTC settles in BTC and [accounting.fx] has no source for BTC") !=
          std::string::npos);
  }
  // Without one the totals are only reported: a warning, and nothing converts.
  CHECK(plan_error(Config::parse(two_currencies(no_source))).find("not converted") !=
        std::string::npos);
}

TEST_CASE("core.config: [risk.underlying] and [gateway.underlying] parse and round-trip") {
  const Config cfg = Config::parse(two_currencies(
      "[risk.underlying.BTC]\nmax_net = 0.5\n[risk.underlying.eth]\nmax_net = \"0\"\n"
      "[gateway.underlying.BTC]\nmax_net = \"2\"\n"));
  CHECK(cfg.warnings.empty());
  CHECK(cfg.risk.underlying.max_net.at("BTC") == "0.5");
  CHECK(cfg.risk.underlying.max_net.at("eth") == "0");
  CHECK(cfg.gateway.underlying.max_net.at("BTC") == "2");
  CHECK(cfg.gateway.any());
  const Config again = Config::parse(cfg.effective_toml());
  CHECK(again.risk.underlying.max_net == cfg.risk.underlying.max_net);
  CHECK(again.gateway.underlying.max_net == cfg.gateway.underlying.max_net);
  CHECK(again.effective_hash() == cfg.effective_hash());
  CHECK(cfg.redacted().find("[risk.underlying.BTC]\nmax_net = \"0.5\"") != std::string::npos);
  const auto plan = build_underlying_plan(load_instruments(cfg), cfg.risk.underlying);
  REQUIRE(plan.has_value());
  CHECK(plan->count == 2);
  CHECK(plan->max_net[static_cast<std::size_t>(plan->find("BTC"))] ==
        Qty::from_decimal("0.5").value());

  // Absent, nothing about it is in the effective configuration: its text and hash are unchanged.
  const Config plain = Config::parse(kMinimal);
  CHECK_FALSE(plain.risk.underlying.configured());
  CHECK(plain.effective_toml().find("underlying") == std::string::npos);
  CHECK(plain.redacted().find("underlying") == std::string::npos);
}

TEST_CASE("core.config: [risk.underlying.\"*\"] parses, round-trips and spans the other bases") {
  const Config cfg = Config::parse(two_currencies(
      "[risk.underlying.BTC]\nmax_net = 0.5\n[risk.underlying.\"*\"]\nmax_net = 3\n"));
  CHECK(cfg.warnings.empty());
  CHECK(cfg.risk.underlying.max_net.at("*") == "3");
  const Config again = Config::parse(cfg.effective_toml());
  CHECK(again.risk.underlying.max_net == cfg.risk.underlying.max_net);
  CHECK(again.effective_hash() == cfg.effective_hash());
  CHECK(cfg.redacted().find("[risk.underlying.\"*\"]\nmax_net = \"3\"") != std::string::npos);
  const auto plan = build_underlying_plan(load_instruments(cfg), cfg.risk.underlying);
  REQUIRE(plan.has_value());
  CHECK(plan->wildcard);
  CHECK(plan->wildcard_max == Qty::from_decimal("3").value());
  REQUIRE(plan->find("BTC") >= 0);
  CHECK(plan->max_net[static_cast<std::size_t>(plan->find("BTC"))] ==
        Qty::from_decimal("0.5").value());
}

TEST_CASE("core.config: [risk.underlying] errors") {
  const auto err = [](const std::string& text) -> std::string {
    try {
      static_cast<void>(Config::parse(two_currencies(text)));
    } catch (const ConfigError& e) {
      return e.what();
    }
    return "";
  };
  CHECK(err("[risk.underlying]\nBTC = 0.5\n").find("risk.underlying.BTC must be a table") !=
        std::string::npos);
  CHECK(err("[risk.underlying.BTC]\nmax_position = 1\n")
            .find("[risk.underlying.BTC] needs max_net") != std::string::npos);
  CHECK(err("[risk.underlying.BTC]\nmax_net = -1\n").find("not a non-negative decimal") !=
        std::string::npos);
  CHECK(err("[risk.underlying.BTC]\nmax_net = \"lots\"\n").find("'lots' is not") !=
        std::string::npos);
  CHECK(err("[risk.underlying.BTC]\nmax_net = 0.000000001\n").find("not a non-negative decimal") !=
        std::string::npos);
  CHECK(err("[risk.underlying.TOOLONGNAME]\nmax_net = 1\n").find("1 to 8 characters") !=
        std::string::npos);
  CHECK(err("[risk.underlying.BTC]\nmax_net = 1\n[risk.underlying.btc]\nmax_net = 2\n")
            .find("named already") != std::string::npos);
  std::string many;
  for (std::size_t i = 0; i <= kMaxUnderlyings; ++i)
    many += "[risk.underlying.C" + std::to_string(i) + "]\nmax_net = 1\n";
  CHECK(err(many).find("at most 255 base assets") != std::string::npos);
  CHECK(err("[gateway.underlying.BTC]\nmax_net = -2\n").find("gateway.underlying.BTC.max_net") !=
        std::string::npos);
  // `underlying` as a plain key of [risk] (two_currencies' [risk] is open: the risk text goes
  // there).
  bool threw = false;
  try {
    static_cast<void>(Config::parse(two_currencies("", "underlying = 1")));
  } catch (const ConfigError& e) {
    threw = true;
    CHECK(std::string(e.what()).find("'risk.underlying' has the wrong type (expected table)") !=
          std::string::npos);
  }
  CHECK(threw);

  // An unknown key is an error, as in every other section.
  CHECK(err("[risk.underlying.BTC]\nmax_net = 1\nmax_gross = 2\n")
            .find("unknown key 'risk.underlying.*.max_gross'") != std::string::npos);

  // A base asset no instrument has is refused once the table is known.
  const Config sol = Config::parse(two_currencies("[risk.underlying.SOL]\nmax_net = 1\n"));
  const auto plan = build_underlying_plan(load_instruments(sol), sol.risk.underlying);
  REQUIRE_FALSE(plan.has_value());
  CHECK(plan.error() == "[risk.underlying.SOL]: no instrument of this session has base SOL");
}

TEST_CASE("core.config: [gateway.shared] parses, round-trips and names instruments it has") {
  const Config cfg = Config::parse(two_currencies(
      "[gateway.shared.\"sim:BTCUSDT\"]\nprimary = \"mm-a\"\n[gateway.shared.\"sim:ETHBTC\"]\n"));
  CHECK(cfg.warnings.empty());
  REQUIRE(cfg.gateway.shared.size() == 2);
  CHECK(cfg.gateway.shared.at("sim:BTCUSDT") == "mm-a");
  CHECK(cfg.gateway.shared.at("sim:ETHBTC").empty());
  CHECK(cfg.gateway.any());
  const Config again = Config::parse(cfg.effective_toml());
  CHECK(again.gateway.shared == cfg.gateway.shared);
  CHECK(again.effective_hash() == cfg.effective_hash());
  CHECK(cfg.redacted().find("[gateway.shared.\"sim:BTCUSDT\"]\nprimary = \"mm-a\"") !=
        std::string::npos);
  CHECK(Config::parse(kMinimal).effective_toml().find("shared") == std::string::npos);

  const auto err = [](const std::string& text) -> std::string {
    try {
      static_cast<void>(Config::parse(two_currencies(text)));
    } catch (const ConfigError& e) {
      return e.what();
    }
    return "";
  };
  CHECK(err("[gateway.shared]\n\"sim:BTCUSDT\" = \"mm-a\"\n").find("must be a table") !=
        std::string::npos);
  CHECK(err("[gateway.shared.BTCUSDT]\n").find("expected \"venue:symbol\"") != std::string::npos);
  CHECK(err("[gateway.shared.\"other:BTCUSDT\"]\n").find("unknown venue 'other'") !=
        std::string::npos);
  CHECK(err("[gateway.shared.\"sim:SOLUSDT\"]\n").find("SOLUSDT is not in [[instruments]]") !=
        std::string::npos);
  CHECK(err("[gateway.shared.\"sim:BTCUSDT\"]\nprimary = 3\n").find("wrong type") !=
        std::string::npos);
  CHECK(err("[gateway.shared.\"sim:BTCUSDT\"]\nowner = \"mm-a\"\n")
            .find("unknown key 'gateway.shared.*.owner'") != std::string::npos);
}

// ---- account pools ([venues.<x>] pool_of, core/account_pool.hpp) --------------------------------

namespace {
// A primary with one instrument and the member `tail` appended.
std::string pool_toml(const char* tail) {
  return std::string(R"(
[venues.binance]
kind = "sim"
[venues.binance_b]
kind = "sim"
pool_of = "binance"
[[instruments]]
venue = "binance"
symbol = "BTCUSDT"
tick = "0.01"
lot = "0.001"
)") + tail;
}
}  // namespace

TEST_CASE("core.config: a pool member names its primary and takes no instruments of its own") {
  const Config cfg = Config::parse(pool_toml(""));
  REQUIRE(cfg.venues.size() == 2);
  CHECK(cfg.venues[1].pool_of == "binance");
  const PoolPlan plan = cfg.pool_plan();
  CHECK(plan.active);
  CHECK(plan.primary(VenueId{1}) == VenueId{0});
  CHECK(plan.primary(VenueId{0}) == VenueId{0});
  CHECK(plan.is_member(VenueId{1}));
  CHECK_FALSE(plan.is_member(VenueId{0}));
  CHECK(plan.pooled(VenueId{0}));
  CHECK(plan.pooled(VenueId{1}));
  const PoolMembers m = plan.members(VenueId{0});
  REQUIRE(m.size() == 2);
  CHECK(m[0] == VenueId{0});
  CHECK(m[1] == VenueId{1});
  CHECK(plan.admits(VenueId{0}, VenueId{1}));
  CHECK_FALSE(plan.admits(VenueId{1}, VenueId{0}));
  CHECK(plan.members(VenueId{1}).size() == 1);
  // The member stays a member through the effective configuration (journals, replay).
  const Config back = Config::parse(cfg.effective_toml());
  CHECK(back.venues[1].pool_of == "binance");
  CHECK(back.effective_toml() == cfg.effective_toml());
  CHECK(cfg.redacted().find("pool_of = \"binance\"") != std::string::npos);
  // A configuration without pools has an inactive plan.
  CHECK_FALSE(Config::parse(kMinimal).pool_plan().active);
  // The instrument table is the primary's alone.
  const InstrumentTable t = load_instruments(cfg);
  REQUIRE(t.size() == 1);
  CHECK(t.get(InstrumentId{0}).venue == VenueId{0});
}

TEST_CASE("core.config: pool members are checked against their primary") {
  // An instrument on a member.
  CHECK_THROWS_WITH_AS(Config::parse(pool_toml("[[instruments]]\nvenue = \"binance_b\"\n"
                                               "symbol = \"ETHUSDT\"\ntick = \"0.01\"\n"
                                               "lot = \"0.001\"\n")),
                       doctest::Contains("venues.binance_b: a pool member has no instruments"),
                       ConfigError);
  // A member of a member.
  CHECK_THROWS_WITH_AS(
      Config::parse(pool_toml("[venues.binance_c]\nkind = \"sim\"\npool_of = \"binance_b\"\n")),
      doctest::Contains("'binance_b' is itself a member of pool 'binance'"),
      ConfigError);
  // Another kind.
  CHECK_THROWS_WITH_AS(
      Config::parse(pool_toml("[venues.okx_b]\nkind = \"okx\"\npool_of = \"binance\"\n")),
      doctest::Contains("kind 'okx' differs from the primary's 'sim'"),
      ConfigError);
  // Market data only.
  CHECK_THROWS_WITH_AS(Config::parse(pool_toml("[venues.binance_c]\nkind = \"sim\"\npool_of = "
                                               "\"binance\"\npublic_only = true\n")),
                       doctest::Contains("venues.binance_c: a pool member takes orders"),
                       ConfigError);
  // Its own primary, and one that does not exist.
  CHECK_THROWS_WITH_AS(
      Config::parse(pool_toml("[venues.binance_c]\nkind = \"sim\"\npool_of = \"binance_c\"\n")),
      doctest::Contains("a venue cannot be its own primary"),
      ConfigError);
  CHECK_THROWS_WITH_AS(
      Config::parse(pool_toml("[venues.binance_c]\nkind = \"sim\"\npool_of = \"nowhere\"\n")),
      doctest::Contains("venues.binance_c.pool_of: unknown venue 'nowhere'"),
      ConfigError);
  // The error carries the line of the key.
  try {
    static_cast<void>(
        Config::parse(pool_toml("[venues.okx_b]\nkind = \"okx\"\npool_of = \"binance\"\n")));
    FAIL("a member of another kind passed");
  } catch (const ConfigError& e) {
    CHECK(e.line() == 14);
  }
}

TEST_CASE("core.config: [venues.<primary>.treasury] is typed, defaulted and round-trips") {
  const Config cfg = Config::parse(pool_toml(R"(
[engine]
name = "mm"
journal_dir = "runs"
[venues.binance.treasury]
enabled = true
asset = "USDT"
weights = { binance = 3, binance_b = 1 }
min_free = { binance_b = "250.5" }
threshold = 0.1
max_amount = 1000
step = "1"
max_per_hour = 4
)"));
  const TreasurySection& s = cfg.venues[0].treasury;
  CHECK(s.configured);
  CHECK(s.enabled);
  CHECK_FALSE(cfg.venues[1].treasury.configured);
  const TreasuryConfig t = cfg.treasury_config("binance");
  CHECK(t.enabled);
  CHECK_FALSE(t.dry_run);
  CHECK(t.asset == "USDT");
  REQUIRE(t.members.size() == 2);
  CHECK(t.names[0] == "binance");
  CHECK(t.names[1] == "binance_b");
  CHECK(t.weight[0] == 3.0);
  CHECK(t.weight[1] == 1.0);
  CHECK(t.min_free[0] == Notional{});
  CHECK(t.min_free[1] == *Notional::parse("250.5"));
  CHECK(t.threshold == 0.1);
  CHECK(t.max_amount == *Notional::parse("1000"));
  CHECK(t.step == *Notional::parse("1"));
  CHECK(t.max_per_hour == 4);
  CHECK(t.min_interval_ns == 60'000'000'000);  // the defaults
  CHECK(t.cooldown_ns == 300'000'000'000);
  CHECK(t.state_file == "runs/mm.binance.treasury");
  CHECK(t.targets == TreasuryTargets::Weights);  // today's plan, unless asked
  CHECK_FALSE(t.reserve);
  CHECK_FALSE(cfg.treasury_config("binance_b").enabled);
  const Config back = Config::parse(cfg.effective_toml());
  CHECK(back.effective_toml() == cfg.effective_toml());
  CHECK(back.treasury_config("binance").min_free[1] == *Notional::parse("250.5"));
  CHECK(cfg.redacted().find("treasury = { enabled = true") != std::string::npos);
  // Without the table: disabled, and nothing in the effective configuration.
  const Config none = Config::parse(pool_toml(""));
  CHECK_FALSE(none.treasury_config("binance").enabled);
  CHECK(none.effective_toml().find("treasury") == std::string::npos);
}

TEST_CASE("core.config: demand targets and reserve, with the pool's homes") {
  const Config cfg = Config::parse(pool_toml(R"(
[venues.binance.pool]
placement = "home"
[venues.binance.treasury]
enabled = true
asset = "USDT"
targets = "demand"
headroom = 0.25
reserve = true
)"));
  const TreasuryConfig t = cfg.treasury_config("binance");
  CHECK(t.targets == TreasuryTargets::Demand);
  CHECK(t.headroom == 0.25);
  CHECK(t.reserve);
  const Config back = Config::parse(cfg.effective_toml());
  CHECK(back.treasury_config("binance").targets == TreasuryTargets::Demand);
  CHECK(back.treasury_config("binance").reserve);
  CHECK(cfg.redacted().find("targets = \"demand\", reserve = true") != std::string::npos);
  const auto err = [](const char* tail) {
    try {
      static_cast<void>(Config::parse(pool_toml(tail)));
    } catch (const ConfigError& e) {
      return std::string(e.what());
    }
    return std::string();
  };
  CHECK(err("[venues.binance.treasury]\nasset = \"USDT\"\ntargets = \"demand\"\n")
            .find("needs a [venues.binance.pool] table") != std::string::npos);
  CHECK(err("[venues.binance.treasury]\nasset = \"USDT\"\ntargets = \"even\"\n")
            .find("targets must be") != std::string::npos);
  CHECK(err("[venues.binance.treasury]\nasset = \"USDT\"\nheadroom = -1.0\n")
            .find("headroom must be at least 0") != std::string::npos);
}

TEST_CASE("core.config: spill busy and the share of the home's window it starts at") {
  const Config cfg = Config::parse(pool_toml(R"(
[venues.binance.pool]
placement = "home"
spill = "busy"
spill_at = 0.6
)"));
  const PoolHomesPlan plan = pool_homes(cfg, load_instruments(cfg));
  CHECK(plan.of(VenueId{0}).spill == HomeSpill::Busy);
  CHECK(plan.of(VenueId{0}).spill_at == 0.6);
  CHECK(cfg.redacted().find("spill = \"busy\", spill_at = 0.6") != std::string::npos);
  const Config back = Config::parse(cfg.effective_toml());
  CHECK(back.effective_toml() == cfg.effective_toml());
  CHECK(pool_homes(Config::parse(pool_toml("[venues.binance.pool]\n")), load_instruments(cfg))
            .of(VenueId{0})
            .spill_at == 0.8);
  const auto err = [](const char* tail) {
    try {
      static_cast<void>(Config::parse(pool_toml(tail)));
    } catch (const ConfigError& e) {
      return std::string(e.what());
    }
    return std::string();
  };
  CHECK(err("[venues.binance.pool]\nspill = \"often\"\n").find("spill must be") !=
        std::string::npos);
  CHECK(err("[venues.binance.pool]\nspill_at = 0.0\n").find("spill_at must be") !=
        std::string::npos);
  CHECK(err("[venues.binance.pool]\nspill_at = 1.5\n").find("spill_at must be") !=
        std::string::npos);
}

TEST_CASE("core.config: a treasury belongs to a pool's primary and names its accounts") {
  const auto err = [](const char* tail) {
    try {
      static_cast<void>(Config::parse(pool_toml(tail)));
    } catch (const ConfigError& e) {
      return std::string(e.what());
    }
    return std::string();
  };
  CHECK(err("[venues.binance_b.treasury]\nasset = \"USDT\"\n")
            .find("the treasury goes on the "
                  "primary") != std::string::npos);
  CHECK(err("[venues.binance.treasury]\nenabled = true\n").find("enabled needs asset") !=
        std::string::npos);
  CHECK(err("[venues.binance.treasury]\nasset = \"USDT\"\nweights = { other = 1 }\n")
            .find("'other' is not an account of the pool") != std::string::npos);
  CHECK(err("[venues.binance.treasury]\nasset = \"USDT\"\nmin_free = { binance_b = \"-1\" }\n")
            .find("not a non-negative decimal") != std::string::npos);
  CHECK(err("[venues.binance.treasury]\nasset = \"USDT\"\nthreshold = 2.0\n")
            .find("threshold must be 0 to 1") != std::string::npos);
  CHECK(err("[venues.binance.treasury]\nasset = \"USDT\"\ninterval_s = 0\n")
            .find("interval_s must be at least 1") != std::string::npos);
  CHECK(err("[venues.binance.treasury]\nasset = \"USDT\"\nweights = { binance = 0, binance_b = 0 "
            "}\n")
            .find("all zero") != std::string::npos);
  CHECK(err("[venues.binance.treasury]\nasset = \"USDT\"\nspeed = 1\n")
            .find("unknown key 'venues.*.treasury.speed'") != std::string::npos);
  // A venue without a pool.
  CHECK_THROWS_WITH_AS(Config::parse(R"(
[venues.solo]
kind = "sim"
[venues.solo.treasury]
asset = "USDT"
)"),
                       doctest::Contains("solo has no pool"),
                       ConfigError);
}

TEST_CASE("core.pool_plan: up to every venue in one pool, each venue in one pool") {
  PoolPlan plan;
  CHECK(plan.widest() == 1);
  CHECK_FALSE(plan.add(VenueId{0}, VenueId{0}));
  CHECK_FALSE(plan.add(VenueId{1}, VenueId{static_cast<std::uint8_t>(kMaxVenues)}));
  for (std::uint8_t v = 1; v < kMaxVenues; ++v) CHECK(plan.add(VenueId{v}, VenueId{0}));
  const PoolMembers all = plan.members(VenueId{0});
  REQUIRE(all.size() == kMaxVenues);
  CHECK(all[30] == VenueId{30});
  CHECK(all[62] == VenueId{62});
  CHECK(plan.widest() == kMaxVenues);
  CHECK_FALSE(plan.add(VenueId{1}, VenueId{2}));  // already a member
  CHECK_FALSE(plan.add(VenueId{0}, VenueId{3}));  // a primary cannot join another pool
  // A second pool whose members come in any order and list in id order.
  PoolPlan two;
  CHECK(two.add(VenueId{30}, VenueId{20}));
  CHECK(two.add(VenueId{21}, VenueId{20}));
  CHECK(two.add(VenueId{1}, VenueId{0}));
  CHECK(two.widest() == 3);
  const PoolMembers high = two.members(VenueId{20});
  REQUIRE(high.size() == 3);
  CHECK(high[0] == VenueId{20});
  CHECK(high[1] == VenueId{21});
  CHECK(high[2] == VenueId{30});
  CHECK(two.pooled(VenueId{20}));
  CHECK(two.pooled(VenueId{30}));
  CHECK_FALSE(two.pooled(VenueId{19}));
  CHECK(two.members(VenueId{19}).size() == 1);
  PoolPlan small;
  CHECK(small.add(VenueId{1}, VenueId{0}));
  CHECK_FALSE(small.add(VenueId{2}, VenueId{1}));  // a member is nobody's primary
  CHECK(small.members(VenueId{0}).contains(VenueId{1}));
  CHECK_FALSE(small.members(VenueId{0}).contains(VenueId{2}));
}

// ---- fill audit ([venues.<x>] fill_audit_*, live/fill_auditor.hpp) ------------------------------

namespace {
std::string audit_toml(const char* keys) {
  return std::string("[venues.binance]\nkind = \"sim\"\n") + keys +
         "[[instruments]]\nvenue = \"binance\"\nsymbol = \"BTCUSDT\"\ntick = \"0.01\"\n"
         "lot = \"0.001\"\n";
}
}  // namespace

TEST_CASE("core.config: rules_mismatch adopts by default and takes warn or refuse") {
  const Config def = Config::parse(audit_toml(""));
  CHECK(def.venues[0].rules_mismatch == "adopt");
  CHECK(def.effective_toml().find("rules_mismatch") == std::string::npos);
  const Config refuse = Config::parse(audit_toml("rules_mismatch = \"refuse\"\n"));
  CHECK(refuse.venues[0].rules_mismatch == "refuse");
  CHECK(Config::parse(refuse.effective_toml()).venues[0].rules_mismatch == "refuse");
  CHECK(Config::parse(audit_toml("rules_mismatch = \"warn\"\n")).venues[0].rules_mismatch ==
        "warn");
  CHECK_THROWS_WITH_AS(Config::parse(audit_toml("rules_mismatch = \"ignore\"\n")),
                       doctest::Contains(R"(rules_mismatch must be "adopt", "warn" or "refuse")"),
                       ConfigError);
}

TEST_CASE("core.config: the fill audit is off by default and checked when set") {
  const Config off = Config::parse(audit_toml(""));
  CHECK(off.venues[0].fill_audit_interval_s == 0);
  CHECK(off.venues[0].fill_audit_lag_s == 180);
  CHECK(off.venues[0].fill_audit_mode == "report");
  // Off, the effective configuration does not name it.
  CHECK(off.effective_toml().find("fill_audit") == std::string::npos);

  const Config on = Config::parse(audit_toml(
      "fill_audit_interval_s = 600\nfill_audit_lag_s = 120\nfill_audit_mode = \"book\"\n"));
  CHECK(on.venues[0].fill_audit_interval_s == 600);
  CHECK(on.venues[0].fill_audit_lag_s == 120);
  CHECK(on.venues[0].fill_audit_mode == "book");
  const Config back = Config::parse(on.effective_toml());
  CHECK(back.venues[0].fill_audit_interval_s == 600);
  CHECK(back.venues[0].fill_audit_mode == "book");
  CHECK(on.redacted().find("fill_audit_interval_s = 600") != std::string::npos);

  CHECK_THROWS_WITH_AS(Config::parse(audit_toml("fill_audit_interval_s = 5\n")),
                       doctest::Contains("fill_audit_interval_s must be 0 (off) or at least 10"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(Config::parse(audit_toml("fill_audit_lag_s = -1\n")),
                       doctest::Contains("fill_audit_lag_s must be >= 0"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(Config::parse(audit_toml("fill_audit_mode = \"fix\"\n")),
                       doctest::Contains(R"(fill_audit_mode must be "report" or "book")"),
                       ConfigError);
}

TEST_CASE("core.config: md_copies, md_copy_cpus and aux_cpus") {
  const Config none = Config::parse(audit_toml(""));
  CHECK(none.venues[0].md_copies == 0);
  CHECK(none.venues[0].md_copy_cpus.empty());
  CHECK(none.engine.aux_cpus.empty());
  CHECK(none.effective_toml().find("md_cop") == std::string::npos);
  const Config on = Config::parse(audit_toml("md_copies = 3\nmd_copy_cpus = [5, -1]\n"));
  CHECK(on.venues[0].md_copies == 3);
  CHECK(on.venues[0].md_copy_cpus == std::vector<int>{5, -1});
  const Config back = Config::parse(on.effective_toml());
  CHECK(back.venues[0].md_copies == 3);
  CHECK(back.venues[0].md_copy_cpus == std::vector<int>{5, -1});
  CHECK(on.redacted().find("md_copy_cpus = [5, -1]") != std::string::npos);
  CHECK_THROWS_WITH_AS(Config::parse(audit_toml("md_copies = 9\n")),
                       doctest::Contains("md_copies must be 0 to 8"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(Config::parse(audit_toml("md_copies = 1\nmd_copy_cpus = [2, 3]\n")),
                       doctest::Contains("names 2 cores for 1 md_copies"),
                       ConfigError);
  const Config aux = Config::parse("[engine]\naux_cpus = [0, 4]\n" + audit_toml(""));
  CHECK(aux.engine.aux_cpus == std::vector<int>{0, 4});
  CHECK(Config::parse(aux.effective_toml()).engine.aux_cpus == std::vector<int>{0, 4});
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\naux_cpus = [-1]\n" + audit_toml("")),
                       doctest::Contains("aux_cpus entries must be CPU numbers"),
                       ConfigError);
}

TEST_CASE("core.config: endpoint selection, for the engine and per venue") {
  const Config none = Config::parse(audit_toml(""));
  CHECK_FALSE(none.engine.endpoint_select);
  CHECK(none.engine.endpoint_probe_interval_s == 300);
  CHECK(none.engine.endpoint_probe_samples == 8);
  CHECK(none.engine.endpoint_spread_us == 20);
  CHECK(none.engine.endpoint_switch_us == 50);
  CHECK_FALSE(none.venues[0].endpoint_select.has_value());
  const Config on = Config::parse(
      "[engine]\nendpoint_select = true\nendpoint_probe_interval_s = 60\n"
      "endpoint_probe_samples = 20\nendpoint_spread_us = 5\nendpoint_switch_us = 0\n" +
      audit_toml("endpoint_select = false\n"));
  CHECK(on.engine.endpoint_select);
  CHECK(on.engine.endpoint_probe_interval_s == 60);
  CHECK(on.engine.endpoint_probe_samples == 20);
  CHECK(on.engine.endpoint_spread_us == 5);
  CHECK(on.engine.endpoint_switch_us == 0);
  CHECK(on.venues[0].endpoint_select == false);
  const Config back = Config::parse(on.effective_toml());
  CHECK(back.engine.endpoint_select);
  CHECK(back.engine.endpoint_probe_interval_s == 60);
  CHECK(back.engine.endpoint_probe_samples == 20);
  CHECK(back.venues[0].endpoint_select == false);
  CHECK(on.redacted().find("endpoint_select = false") != std::string::npos);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nendpoint_probe_samples = 0\n" + audit_toml("")),
                       doctest::Contains("endpoint_probe_samples must be 1 to 100"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(Config::parse("[engine]\nendpoint_switch_us = -1\n" + audit_toml("")),
                       doctest::Contains("endpoint_switch_us must be 0"),
                       ConfigError);
}

TEST_CASE("core.config: source_ip and source_interface are checked as written") {
  const Config none = Config::parse(audit_toml(""));
  CHECK(none.venues[0].source_ip.empty());
  CHECK(none.effective_toml().find("source_") == std::string::npos);
  const Config ip = Config::parse(audit_toml("source_ip = \"10.0.0.7\"\n"));
  CHECK(ip.venues[0].source_ip == "10.0.0.7");
  CHECK(Config::parse(ip.effective_toml()).venues[0].source_ip == "10.0.0.7");
  CHECK(ip.redacted().find("source_ip = \"10.0.0.7\"") != std::string::npos);
  CHECK(Config::parse(audit_toml("source_ip = \"fe80::1\"\n")).venues[0].source_ip == "fe80::1");
  const Config nic = Config::parse(audit_toml("source_interface = \"eth1\"\n"));
  CHECK(nic.venues[0].source_interface == "eth1");
  CHECK(Config::parse(nic.effective_toml()).venues[0].source_interface == "eth1");
  CHECK_THROWS_WITH_AS(Config::parse(audit_toml("source_ip = \"10.0.0.300\"\n")),
                       doctest::Contains("is not an IPv4 or IPv6 address"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(
      Config::parse(audit_toml("source_ip = \"10.0.0.7\"\nsource_interface = \"eth1\"\n")),
      doctest::Contains("source_ip and source_interface are exclusive"),
      ConfigError);
  CHECK_THROWS_WITH_AS(Config::parse(audit_toml("source_interface = \"a-name-far-too-long\"\n")),
                       doctest::Contains("longer than an interface name"),
                       ConfigError);
}

TEST_CASE("core.config: [risk] max_loss_period is total or utc_day") {
  const Config none = Config::parse(kMinimal);
  CHECK(none.risk.max_loss_period == "total");
  CHECK(none.effective_toml().find("max_loss_period") == std::string::npos);
  const Config daily = Config::parse("[risk]\nmax_loss = \"100\"\nmax_loss_period = \"utc_day\"\n");
  CHECK(daily.risk.max_loss_period == "utc_day");
  CHECK(daily.effective_toml().find("max_loss_period") != std::string::npos);
  CHECK(Config::parse(daily.effective_toml()).risk.max_loss_period == "utc_day");
  CHECK_THROWS_WITH_AS(Config::parse("[risk]\nmax_loss_period = \"week\"\n"),
                       doctest::Contains("max_loss_period must be"),
                       ConfigError);
}

TEST_CASE("core.config: [risk] fill_cluster keys, their range and the effective configuration") {
  const Config none = Config::parse(kMinimal);
  CHECK_FALSE(none.fill_cluster_config().enabled());
  CHECK(none.effective_toml().find("fill_cluster") == std::string::npos);
  CHECK(none.redacted().find("fill_cluster") == std::string::npos);
  const Config on = Config::parse(
      "[risk]\nfill_cluster_names = 3\nfill_cluster_window_ms = 250\nfill_cluster_hold_ms = 800\n");
  const FillClusterConfig c = on.fill_cluster_config();
  CHECK(c.names == 3);
  CHECK(c.window == milliseconds(250));
  CHECK(c.hold == milliseconds(800));
  const FillClusterConfig back = Config::parse(on.effective_toml()).fill_cluster_config();
  CHECK(back.names == 3);
  CHECK(back.window == milliseconds(250));
  CHECK(back.hold == milliseconds(800));
  CHECK(on.redacted().find("fill_cluster_names = 3") != std::string::npos);
  CHECK(Config::parse("[risk]\nfill_cluster_names = 2\n").fill_cluster_config().hold ==
        milliseconds(500));
  CHECK_THROWS_WITH_AS(Config::parse("[risk]\nfill_cluster_names = 17\n"),
                       doctest::Contains("fill_cluster_names must be"),
                       ConfigError);
  CHECK_THROWS_AS(Config::parse("[risk]\nfill_cluster_hold_ms = -1\n"), ConfigError);
}

TEST_CASE("core.config: [[risk.hazard]] groups, their members and the effective configuration") {
  const Config none = Config::parse(kMinimal);
  CHECK(none.risk.hazard.empty());
  CHECK(none.effective_toml().find("hazard") == std::string::npos);
  CHECK(none.redacted().find("hazard") == std::string::npos);
  const std::string base = R"(
[venues.a]
kind = "sim"
[venues.b]
kind = "sim"
[[instruments]]
venue = "a"
symbol = "X"
tick = "0.01"
lot = "0.001"
[[instruments]]
venue = "a"
symbol = "Y"
tick = "0.01"
lot = "0.001"
[[instruments]]
venue = "b"
symbol = "Y"
tick = "0.01"
lot = "0.001"
[[instruments]]
venue = "b"
symbol = "Z"
tick = "0.01"
lot = "0.001"
[strategy]
name = "basic_mm"
[strategy.groups]
pair = ["X", "a:Y"]
)";
  const std::string text = base + R"(
[[risk.hazard]]
name = "semis"
instruments = ["pair"]
threshold = 600
half_life_ms = 12.5
hold_ms = 250
side = "bid"
prints = false
mode = "log"
[risk.hazard.weights]
"a:Y" = 0.5
[[risk.hazard]]
name = "rest"
instruments = ["b:Y", "Z"]
threshold = 1.5
)";
  const Config on = Config::parse(text);
  REQUIRE(on.risk.hazard.size() == 2);
  const std::vector<std::string> venues{"a", "b"};
  const Config back = Config::parse(on.effective_toml());
  for (const Config* c : {&on, &back}) {
    const InstrumentTable table = load_instruments(*c);
    const HazardConfig h = hazard_config(*c, table, venues);
    REQUIRE(h.groups.size() == 2);
    const HazardGroupConfig& g = h.groups[0];
    CHECK(g.name == "semis");
    REQUIRE(g.members.size() == 2);
    CHECK(g.members[0] == InstrumentId{0});
    CHECK(g.members[1] == InstrumentId{1});
    CHECK(g.weights[0] == 1.0);
    CHECK(g.weights[1] == 0.5);
    CHECK(g.threshold == 600.0);
    CHECK(g.half_life == Duration{12'500'000});
    CHECK(g.hold == milliseconds(250));
    CHECK(g.sides[0]);
    CHECK_FALSE(g.sides[1]);
    CHECK_FALSE(g.prints);
    CHECK(g.log_only);
    const HazardGroupConfig& d = h.groups[1];
    REQUIRE(d.members.size() == 2);
    CHECK(d.members[0] == InstrumentId{2});
    CHECK(d.members[1] == InstrumentId{3});
    CHECK(d.half_life == milliseconds(20));
    CHECK(d.hold == milliseconds(500));
    CHECK(d.sides[0]);
    CHECK(d.sides[1]);
    CHECK(d.prints);
    CHECK_FALSE(d.log_only);
  }
  CHECK(on.redacted().find("[[risk.hazard]]") != std::string::npos);
  CHECK(on.redacted().find("threshold = 600") != std::string::npos);

  const auto bad = [&](const std::string& group) { return Config::parse(base + group); };
  const auto resolve = [&](const std::string& group) {
    const Config c = bad(group);
    const InstrumentTable table = load_instruments(c);
    return hazard_config(c, table, venues);
  };
  CHECK_THROWS_WITH_AS(bad("[[risk.hazard]]\nname = \"g\"\ninstruments = [\"X\"]\nthreshold = 0\n"),
                       doctest::Contains("threshold must be > 0"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(bad("[[risk.hazard]]\nname = \"g\"\ninstruments = [\"X\"]\n"),
                       doctest::Contains("missing required key 'risk.hazard[].threshold'"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(bad("[[risk.hazard]]\nname = \"g\"\ninstruments = [\"X\"]\n"
                           "threshold = 1\nmode = \"shadow\"\n"),
                       doctest::Contains("mode must be"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(bad("[[risk.hazard]]\nname = \"g\"\ninstruments = [\"X\"]\n"
                           "threshold = 1\nhalf_life = 3\n"),
                       doctest::Contains("unknown key 'risk.hazard[].half_life'"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(bad("[risk]\nhazard = 3\n"),
                       doctest::Contains("must be [[risk.hazard]] tables"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(
      resolve("[[risk.hazard]]\nname = \"g\"\ninstruments = [\"Q\"]\nthreshold = 1\n"),
      doctest::Contains("no instrument 'Q'"),
      ConfigError);
  CHECK_THROWS_WITH_AS(
      resolve("[[risk.hazard]]\nname = \"g\"\ninstruments = [\"Y\"]\nthreshold = 1\n"),
      doctest::Contains("more than one venue"),
      ConfigError);
  CHECK_THROWS_WITH_AS(
      resolve("[[risk.hazard]]\nname = \"g\"\ninstruments = [\"X\"]\nthreshold = 1\n"
              "[[risk.hazard]]\nname = \"h\"\ninstruments = [\"pair\"]\nthreshold = 1\n"),
      doctest::Contains("X is already in group 'g'"),
      ConfigError);
  CHECK_THROWS_WITH_AS(
      resolve("[[risk.hazard]]\nname = \"g\"\ninstruments = [\"X\"]\nthreshold = 1\n"
              "[risk.hazard.weights]\nZ = 2\n"),
      doctest::Contains("weights names 'Z', not a member"),
      ConfigError);
}

TEST_CASE("core.config: reduce_only in [risk] and per venue survives the effective configuration") {
  const Config off = Config::parse(pool_toml(""));
  CHECK_FALSE(off.risk.reduce_only);
  CHECK(off.reduce_only_venues() == 0);
  CHECK(off.effective_toml().find("reduce_only") == std::string::npos);
  std::string text = pool_toml("[risk]\nreduce_only = true\n");
  text.replace(text.find("[venues.binance_b]"), 0, "reduce_only = true\n");
  const Config cfg = Config::parse(text);
  CHECK(cfg.risk.reduce_only);
  CHECK(cfg.venues[0].reduce_only);
  CHECK_FALSE(cfg.venues[1].reduce_only);
  CHECK(cfg.reduce_only_venues() == 1U);
  const Config back = Config::parse(cfg.effective_toml());
  CHECK(back.risk.reduce_only);
  CHECK(back.reduce_only_venues() == 1U);
  CHECK(cfg.redacted().find("reduce_only = true") != std::string::npos);
}

TEST_CASE("core.config: [capacity] is typed, checked and survives the effective configuration") {
  const Config off = Config::parse(pool_toml(""));
  CHECK_FALSE(off.capacity.configured);
  CHECK(off.capacity_config().mode == CapacityMode::Off);
  CHECK(off.effective_toml().find("capacity") == std::string::npos);
  const Config cfg = Config::parse(pool_toml(
      "[capacity]\nmode = \"enforce\"\nvalue = \"learned\"\norders_10s = 100\nfill_credit = true\n"
      "orders_1d = 200000\nmargin_bps = 0.8\n"));
  const CapacityConfig c = cfg.capacity_config();
  CHECK(c.mode == CapacityMode::Enforce);
  CHECK(c.value == CapacityValue::Learned);
  CHECK(c.orders_10s == 100);
  CHECK(c.fill_credit);
  CHECK(c.orders_1d == 200000);
  CHECK(c.margin_bps == doctest::Approx(0.8));
  CHECK(c.full_move_bps == doctest::Approx(10.0));
  const Config back = Config::parse(cfg.effective_toml());
  CHECK(back.capacity_config().mode == CapacityMode::Enforce);
  CHECK(back.capacity_config().orders_1d == 200000);
  CHECK(cfg.redacted().find("[capacity]") != std::string::npos);
  CHECK_THROWS_AS(Config::parse(pool_toml("[capacity]\nmode = \"on\"\n")), ConfigError);
  CHECK_THROWS_AS(Config::parse(pool_toml("[capacity]\norders_10s = -1\n")), ConfigError);
  CHECK_THROWS_AS(Config::parse(pool_toml("[capacity]\nmargin_bps = 0\n")), ConfigError);
  CHECK_THROWS_AS(Config::parse(pool_toml("[capacity]\nspeed = 1\n")), ConfigError);
}

TEST_CASE("core.config: [capacity] venues prices a venue's pool and leaves the others out") {
  CHECK(Config::parse(pool_toml("")).capacity_config().accounts == kAllVenues);
  std::string text = pool_toml("[capacity]\nmode = \"observe\"\nvenues = [\"binance\"]\n");
  text.replace(text.find("[[instruments]]"), 0, "[venues.usdm]\nkind = \"sim\"\n");
  const Config cfg = Config::parse(text);
  CHECK(cfg.capacity_config().accounts == 3U);  // binance and its member binance_b, not usdm
  CHECK(Config::parse(cfg.effective_toml()).capacity_config().accounts == 3U);
  CHECK_THROWS_AS(Config::parse(pool_toml("[capacity]\nvenues = [\"nowhere\"]\n")), ConfigError);
}

TEST_CASE("core.config: glob_match, as [[universe]] matches symbols") {
  static_assert(glob_match("*", ""));
  static_assert(glob_match("*USDT", "ethusdt"));
  static_assert(glob_match("BTC-*-C", "BTC-25DEC26-78000-C"));
  static_assert(!glob_match("BTC-*-C", "BTC-25DEC26-78000-P"));
  static_assert(glob_match("?TCUSDT", "BTCUSDT"));
  static_assert(!glob_match("?TCUSDT", "TCUSDT"));
  static_assert(glob_match("a*b*c", "aXbYbZc"));
  static_assert(!glob_match("a*b*c", "aXbYbZ"));
  CHECK(glob_match("**", "x"));
}

TEST_CASE("core.config: [[universe]] rules") {
  const Config cfg = Config::parse(std::string(kMinimal) + R"(
[[universe]]
venue = "sim"
match = "*USDT"
asset_class = "perpetual"
base = "ETH"
expiry_within_d = 30
tier = "watched"
refresh_s = 120

[[universe]]
venue = "sim"
)");
  REQUIRE(cfg.universe.size() == 2);
  const UniverseRule& r = cfg.universe[0];
  CHECK(r.venue == "sim");
  CHECK(r.match == "*USDT");
  CHECK(r.asset_class == AssetClass::Perpetual);
  CHECK(r.base == "ETH");
  CHECK(r.expiry_within_ns == std::int64_t{30} * 86'400'000'000'000);
  CHECK(r.tier == Tier::Watched);
  CHECK(r.refresh_s == 120);
  const UniverseRule& d = cfg.universe[1];
  CHECK(d.match == "*");
  CHECK_FALSE(d.asset_class.has_value());
  CHECK(d.tier == Tier::Known);
  CHECK(d.refresh_s == UniverseRule::kDefaultRefreshS);

  // The rule takes an instrument by symbol, class, base, quote and expiry.
  Instrument i{};
  i.symbol = "ETHUSDT";
  i.base = "eth";
  i.quote = "USDT";
  i.asset_class = AssetClass::Perpetual;
  CHECK_FALSE(r.matches(i, 0));  // no expiry inside the window
  UniverseRule no_expiry = r;
  no_expiry.expiry_within_ns = 0;
  CHECK(no_expiry.matches(i, 0));
  i.expiry_ns = 10 * 86'400'000'000'000LL;
  CHECK(r.matches(i, 0));
  CHECK_FALSE(r.matches(i, i.expiry_ns));  // expired
  i.asset_class = AssetClass::Spot;
  CHECK_FALSE(r.matches(i, 0));

  // The effective configuration carries them.
  const Config back = Config::parse(cfg.effective_toml());
  REQUIRE(back.universe.size() == 2);
  CHECK(back.universe[0].tier == Tier::Watched);
  CHECK(back.universe[0].expiry_within_ns == r.expiry_within_ns);

  const auto bad = [](const std::string& rule) {
    return Config::parse(std::string(kMinimal) + "[[universe]]\n" + rule);
  };
  CHECK_THROWS_WITH_AS(bad("venue = \"nope\"\n"), doctest::Contains("unknown venue"), ConfigError);
  CHECK_THROWS_WITH_AS(
      bad("venue = \"sim\"\ntier = \"hot\"\n"), doctest::Contains("universe.tier"), ConfigError);
  CHECK_THROWS_WITH_AS(bad("venue = \"sim\"\nrefresh_s = 1\n"),
                       doctest::Contains("universe.refresh_s"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(bad("venue = \"sim\"\nasset_class = \"bond\"\n"),
                       doctest::Contains("universe.asset_class"),
                       ConfigError);
  CHECK_THROWS_WITH_AS(
      bad("venue = \"sim\"\nmatch = \"\"\n"), doctest::Contains("universe.match"), ConfigError);
  CHECK_THROWS(bad("venue = \"sim\"\ncolour = \"red\"\n"));
}
