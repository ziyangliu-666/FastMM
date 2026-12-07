// [markets.<name>], [accounts.<name>], [groups.<name>] and [links.<name>]: the account model,
// read into the [venues.<name>] tables a session runs on (src/core/config.cpp translate_accounts).
#include "test_support.hpp"

#include "fastmm/config/config.hpp"

#include <doctest/doctest.h>

#include <string>

using namespace fastmm;

namespace {

const char* kInstruments = R"(
[[instruments]]
venue = "binance"
symbol = "BTCUSDT"
tick = "0.01"
lot = "0.001"
[[instruments]]
venue = "binance_usdm"
symbol = "BTCUSDT"
asset_class = "perpetual"
tick = "0.1"
lot = "0.001"
)";

std::string with_instruments(const std::string& head) {
  return head + kInstruments;
}

// Keys stay "${VARIABLE}": nothing is read from the environment.
Config parse(const std::string& toml) {
  Config::LoadOptions o;
  o.substitute_env = false;
  return Config::parse(toml, o);
}

const VenueSection& venue(const Config& cfg, std::string_view name) {
  const VenueSection* v = cfg.venue(name);
  REQUIRE(v != nullptr);
  return *v;
}

}  // namespace

TEST_CASE(
    "core.config: each account on each market is a venue, the first takes the market's name") {
  const Config cfg = parse(with_instruments(R"(
[markets.binance]
kind = "binance"
testnet = false
link = "tyo"
[markets.binance_usdm]
kind = "binance_usdm"
[markets.okx]
kind = "okx"
[accounts.mm1]
markets = ["binance", "binance_usdm"]
api_key = "${MM1_KEY}"
api_secret = "${MM1_SECRET}"
collateral = "unified"
[accounts.mm2]
markets = ["binance"]
api_key = "${MM2_KEY}"
api_secret = "${MM2_SECRET}"
link = "second"
[accounts.mm2.fees]
maker_bps = -0.5
[links.tyo]
source_ip = "10.0.0.5"
[links.second]
source_interface = "eth1"
)"));
  // binance (mm1), binance_usdm (mm1), mm2@binance, okx (market data only), in name order.
  REQUIRE(cfg.venues.size() == 4);
  const VenueSection& spot = venue(cfg, "binance");
  CHECK(spot.kind == "binance");
  CHECK(spot.account == "mm1");
  CHECK(spot.api_key == "${MM1_KEY}");
  CHECK_FALSE(spot.testnet);
  CHECK(spot.source_ip == "10.0.0.5");
  CHECK(spot.collateral == "unified");
  CHECK(spot.pool_of.empty());
  const VenueSection& usdm = venue(cfg, "binance_usdm");
  CHECK(usdm.account == "mm1");
  CHECK(usdm.collateral == "unified");
  CHECK(usdm.source_ip.empty());
  const VenueSection& mm2 = venue(cfg, "mm2@binance");
  CHECK(mm2.kind == "binance");
  CHECK(mm2.account == "mm2");
  CHECK(mm2.pool_of == "binance");
  CHECK(mm2.api_key == "${MM2_KEY}");
  CHECK_FALSE(mm2.testnet);               // the market's keys
  CHECK(mm2.source_interface == "eth1");  // its own link before the market's
  CHECK(mm2.source_ip.empty());
  CHECK(mm2.fees.maker_bps == doctest::Approx(-0.5));
  CHECK(mm2.collateral == "separate");
  const VenueSection& okx = venue(cfg, "okx");
  CHECK(okx.public_only);
  CHECK(okx.api_key.empty());
  // The pool and the unified account.
  const PoolPlan pools = cfg.pool_plan();
  CHECK(pools.admits(cfg.venue_id("binance"), cfg.venue_id("mm2@binance")));
  const CollateralPlan col = cfg.collateral_plan();
  CHECK(col.active);
  CHECK(col.same(cfg.venue_id("binance"), cfg.venue_id("binance_usdm")));
  CHECK_FALSE(col.same(cfg.venue_id("binance"), cfg.venue_id("mm2@binance")));
  // The effective configuration is the venues, and reads back to the same.
  const Config back = Config::parse(cfg.effective_toml());
  CHECK(back.effective_toml() == cfg.effective_toml());
  CHECK(back.collateral_plan().same(back.venue_id("binance"), back.venue_id("binance_usdm")));
}

TEST_CASE("core.config: a group orders a market's accounts and carries the pool's tables") {
  const Config cfg = parse(with_instruments(R"(
[markets.binance]
kind = "binance"
[markets.binance_usdm]
kind = "binance_usdm"
[accounts.alpha]
markets = ["binance"]
api_key = "${A_KEY}"
api_secret = "${A_SECRET}"
[accounts.beta]
markets = ["binance", "binance_usdm"]
api_key = "${B_KEY}"
api_secret = "${B_SECRET}"
[groups.spot]
market = "binance"
accounts = ["beta", "alpha"]
[groups.spot.pool]
placement = "home"
homes = { BTCUSDT = "alpha" }
[groups.spot.treasury]
asset = "USDT"
weights = { beta = 2.0, alpha = 1.0 }
)"));
  const VenueSection& primary = venue(cfg, "binance");
  CHECK(primary.account == "beta");
  CHECK(primary.pool.configured);
  CHECK(primary.pool.homes.at("BTCUSDT") == "alpha@binance");
  CHECK(primary.treasury.weights.at("binance") == doctest::Approx(2.0));
  CHECK(primary.treasury.weights.at("alpha@binance") == doctest::Approx(1.0));
  CHECK(venue(cfg, "alpha@binance").pool_of == "binance");
  CHECK(venue(cfg, "binance_usdm").account == "beta");
  CHECK_FALSE(cfg.collateral_plan().active);
}

TEST_CASE("core.config: the account model refuses what it cannot place") {
  const auto fails = [](const std::string& toml, const char* what) {
    CHECK_THROWS_WITH_AS(
        Config::parse(with_instruments(toml)), doctest::Contains(what), ConfigError);
  };
  const std::string markets = R"(
[markets.binance]
kind = "binance"
[markets.binance_usdm]
kind = "binance_usdm"
)";
  fails(markets + R"(
[venues.other]
kind = "sim"
)",
        "describe the same venues");
  fails(markets + R"(
[accounts.mm1]
markets = ["binance", "bybit"]
)",
        "no [markets.bybit]");
  fails(R"(
[markets.binance]
kind = "binance"
api_key = "${K}"
[markets.binance_usdm]
kind = "binance_usdm"
)",
        "belong to [accounts.<name>]");
  fails(markets + R"(
[accounts.a]
markets = ["binance"]
[accounts.b]
markets = ["binance"]
[groups.g]
market = "binance"
accounts = ["a"]
)",
        "must name each account");
  fails(markets + R"(
[accounts.a]
markets = ["binance"]
collateral = "shared"
)",
        "\"separate\" or \"unified\"");
  fails(markets + R"(
[accounts.a]
markets = ["binance"]
link = "nowhere"
)",
        "no [links.nowhere]");
  fails(markets + R"(
[accounts.a]
markets = ["binance"]
unknown = 1
)",
        "unknown key 'accounts.*.unknown'");
}

TEST_CASE("core.config: [venues] reads as before, a venue its own account") {
  const Config cfg = parse(with_instruments(R"(
[venues.binance]
kind = "binance"
[venues.binance_usdm]
kind = "binance_usdm"
)"));
  CHECK(cfg.venues[0].account.empty());
  CHECK(cfg.account_of(cfg.venues[0]) == "binance");
  CHECK(cfg.venues[0].collateral == "separate");
  CHECK_FALSE(cfg.collateral_plan().active);
  // The same two written as one unified account in [venues].
  const Config u = Config::parse(with_instruments(R"(
[venues.binance]
kind = "binance"
account = "main"
collateral = "unified"
[venues.binance_usdm]
kind = "binance_usdm"
account = "main"
collateral = "unified"
)"));
  CHECK(u.collateral_plan().of(VenueId{1}) == VenueId{0});
  CHECK(u.collateral_plan().of(VenueId{0}) == VenueId{0});
}

TEST_CASE("core.config: a session takes 63 venues") {
  std::string toml;
  for (int i = 0; i < 63; ++i)
    toml += "[venues.v" + std::to_string(100 + i) + "]\nkind = \"sim\"\n";
  toml += "[[instruments]]\nvenue = \"v100\"\nsymbol = \"X\"\ntick = \"0.01\"\nlot = \"1\"\n";
  CHECK(Config::parse(toml).venues.size() == 63);
  toml += "[venues.v999]\nkind = \"sim\"\n";
  CHECK_THROWS_WITH_AS(Config::parse(toml), doctest::Contains("too many venues"), ConfigError);
}
