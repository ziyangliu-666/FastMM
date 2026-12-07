#include "fastmm/backtest/backtest_config.hpp"

#include "fastmm/backtest/fill_model.hpp"
#include "fastmm/strategies/ab_test.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fastmm::bt {

namespace {
std::int64_t non_negative(const GenericSection& s, std::string_view key, std::int64_t def) {
  const std::int64_t v = s.get_int(key, def);
  if (v < 0) throw ConfigError("backtest." + std::string(key) + " must be >= 0");
  return v;
}
// The lognormal shape of a latency's excess (its mean stays the jitter): larger, a heavier tail.
double shape(const GenericSection& s, std::string_view key, double def) {
  const double v = s.get_double(key, def);
  if (!(v > 0.0 && v <= 4.0))
    throw ConfigError("backtest." + std::string(key) + " must be in (0, 4]");
  return v;
}
double drop_probability(const GenericSection& s, std::string_view key, double def) {
  const double p = s.get_double(key, def);
  if (!(p >= 0.0 && p < 1.0))
    throw ConfigError("backtest." + std::string(key) + " must be in [0, 1)");
  return p;
}

// The latency keys of [backtest] and of [backtest.venues.<name>]: `prefix` is "" or
// "venues.<name>.", and a missing key keeps the value `v` has. The venue -> engine path follows
// the order path unless latency_ack_us / latency_ack_jitter_us are set, here or (for a venue) in
// [backtest]: a real venue's replies are often slower than its intake (Binance Spot from AWS
// Tokyo: ~0.4 ms to transactTime, ~1.1 ms more to the ack).
void read_latency(const GenericSection& bt, const std::string& prefix, sim::SimVenueConfig& v) {
  const std::int64_t fixed_def = v.order_out.fixed.ns / 1000;
  const std::int64_t jitter_def = v.order_out.jitter.ns / 1000;
  const Duration fixed = microseconds(non_negative(bt, prefix + "latency_fixed_us", fixed_def));
  const Duration jitter = microseconds(non_negative(bt, prefix + "latency_jitter_us", jitter_def));
  const double p_drop = drop_probability(bt, prefix + "p_drop", v.order_out.p_drop);
  const double sigma = shape(bt, prefix + "latency_sigma", v.order_out.sigma);
  v.order_out = sim::LatencyParams{fixed, jitter, p_drop, sigma};
  const auto ack = [&](std::string_view key, Duration order_path) {
    const std::string own = prefix + std::string(key);
    if (bt.has(own)) return microseconds(non_negative(bt, own, 0));
    if (!prefix.empty() && bt.has(key)) return microseconds(non_negative(bt, key, 0));
    return order_path;
  };
  // The ack path's shape: its own key, here or in [backtest], else the order path's.
  double ack_shape = sigma;
  if (bt.has(prefix + "latency_ack_sigma"))
    ack_shape = shape(bt, prefix + "latency_ack_sigma", sigma);
  else if (!prefix.empty() && bt.has("latency_ack_sigma"))
    ack_shape = shape(bt, "latency_ack_sigma", sigma);
  v.ack_in = sim::LatencyParams{
      ack("latency_ack_us", fixed), ack("latency_ack_jitter_us", jitter), 0.0, ack_shape};
  v.md_in = sim::LatencyParams{
      microseconds(non_negative(bt, prefix + "latency_md_us", v.md_in.fixed.ns / 1000)),
      microseconds(non_negative(bt, prefix + "latency_md_jitter_us", v.md_in.jitter.ns / 1000)),
      0.0};
  // A cancel's own path: the keys given, the others from the cancel path already set, else from
  // the order path.
  const std::string cancel_fixed = prefix + "latency_cancel_us";
  const std::string cancel_jitter = prefix + "latency_cancel_jitter_us";
  const std::string cancel_sigma = prefix + "latency_cancel_sigma";
  if (bt.has(cancel_fixed) || bt.has(cancel_jitter) || bt.has(cancel_sigma)) {
    const sim::LatencyParams base = v.cancel_latency ? v.cancel_out : v.order_out;
    v.cancel_out =
        sim::LatencyParams{microseconds(non_negative(bt, cancel_fixed, base.fixed.ns / 1000)),
                           microseconds(non_negative(bt, cancel_jitter, base.jitter.ns / 1000)),
                           0.0,
                           shape(bt, cancel_sigma, base.sigma)};
    v.cancel_latency = true;
  }
  // Fills and balances on a path of their own (the venue's private stream): the keys given, the
  // others from the fill path already set, else from the ack path.
  const std::string fill_fixed = prefix + "latency_fill_us";
  const std::string fill_jitter = prefix + "latency_fill_jitter_us";
  const std::string fill_sigma = prefix + "latency_fill_sigma";
  if (bt.has(fill_fixed) || bt.has(fill_jitter) || bt.has(fill_sigma)) {
    const sim::LatencyParams base = v.fill_latency ? v.fill_in : v.ack_in;
    v.fill_in =
        sim::LatencyParams{microseconds(non_negative(bt, fill_fixed, base.fixed.ns / 1000)),
                           microseconds(non_negative(bt, fill_jitter, base.jitter.ns / 1000)),
                           0.0,
                           shape(bt, fill_sigma, base.sigma)};
    v.fill_latency = true;
  }
  v.order_service =
      microseconds(non_negative(bt, prefix + "order_service_us", v.order_service.ns / 1000));
  const std::string arrival_key = prefix + "md_arrival";
  if (bt.has(arrival_key)) {
    const std::string a = bt.get_string(arrival_key, "venue");
    if (a != "recorded" && a != "venue")
      throw ConfigError("backtest." + arrival_key + ": '" + a + "' is not venue or recorded");
    v.md_recorded_arrival = a == "recorded";
  }
}

// Keys of [backtest.venues.<name>] (docs/reference/configuration.md#backtest).
constexpr std::array<std::string_view, 22> kVenueKeys = {"latency_fixed_us",
                                                         "latency_fill_us",
                                                         "latency_fill_jitter_us",
                                                         "latency_fill_sigma",
                                                         "latency_jitter_us",
                                                         "latency_sigma",
                                                         "latency_ack_sigma",
                                                         "latency_cancel_sigma",
                                                         "latency_ack_us",
                                                         "latency_ack_jitter_us",
                                                         "latency_md_us",
                                                         "latency_md_jitter_us",
                                                         "latency_cancel_us",
                                                         "latency_cancel_jitter_us",
                                                         "order_service_us",
                                                         "md_arrival",
                                                         "p_drop",
                                                         "supports_replace",
                                                         "stp",
                                                         "orders_10s",
                                                         "orders_1d",
                                                         "orders_credit_fills"};
constexpr std::string_view kVenuesPrefix = "venues.";
constexpr std::string_view kBalancesPrefix = "balances.";
constexpr std::string_view kPositionsPrefix = "positions.";

// One `<ASSET> = "<amount>"` of [backtest.balances] or [backtest.venues.<name>.balances].
sim::SimBalance read_balance(const GenericSection& bt,
                             const std::string& key,
                             std::string_view asset) {
  const auto line = bt.lines.find(key);
  const std::string where =
      line == bt.lines.end() ? std::string() : fmt::format(" (line {})", line->second);
  if (asset.empty() || asset.size() > 8 || asset.find('.') != std::string_view::npos) {
    throw ConfigError(
        fmt::format("backtest.{}: expected an asset name of 1 to 8 characters{}", key, where));
  }
  const std::string text = bt.get_string(key, "");
  const auto amount = Notional::from_decimal(text);
  if (!amount || amount->raw < 0) {
    throw ConfigError(fmt::format(
        "backtest.{}: '{}' is not a decimal amount >= 0 (write it as a string: \"0.5\"){}",
        key,
        text,
        where));
  }
  sim::SimBalance b;
  b.asset = FixedString<8>(asset);
  b.amount = *amount;
  return b;
}

// An instrument trades on the venue, or on the primary of the pool it is a member of.
bool traded_on(const Config& cfg, const std::string& name) {
  const VenueSection* v = cfg.venue(name);
  const std::string& primary = v != nullptr && !v->pool_of.empty() ? v->pool_of : name;
  return std::any_of(cfg.instruments.begin(),
                     cfg.instruments.end(),
                     [&](const InstrumentSection& i) { return i.venue == primary; });
}

// [backtest.venues.<name>]: one venue's own latency, cancel-replace and STP, over the [backtest]
// values. A name that is not in [venues] or a key that is not one of kVenueKeys is an error.
std::vector<sim::SimVenueConfig> read_venues(const Config& cfg,
                                             const GenericSection& bt,
                                             const sim::SimVenueConfig& defaults) {
  std::vector<std::string> names;
  for (const auto& [key, value] : bt.values) {
    if (!key.starts_with(kVenuesPrefix)) continue;
    const std::string rest = key.substr(kVenuesPrefix.size());
    const std::size_t dot = rest.find('.');
    const auto line = bt.lines.find(key);
    const std::string where =
        line == bt.lines.end() ? std::string() : fmt::format(" (line {})", line->second);
    if (dot == std::string::npos || dot == 0) {
      throw ConfigError(
          fmt::format("backtest.{}: expected [backtest.venues.<name>] with keys{}", key, where));
    }
    const std::string name = rest.substr(0, dot);
    const std::string field = rest.substr(dot + 1);
    if (!cfg.venue_id(name).valid()) {
      std::string known;
      for (const VenueSection& v : cfg.venues)
        known.append(known.empty() ? "" : ", ").append(v.name);
      throw ConfigError(fmt::format("backtest.venues.{0}: no venue '{0}' in [venues] ({1}){2}",
                                    name,
                                    known.empty() ? "none configured" : "known: " + known,
                                    where));
    }
    if (!traded_on(cfg, name)) {
      throw ConfigError(fmt::format(
          "backtest.venues.{0}: no [[instruments]] trade on venue '{0}'{1}", name, where));
    }
    if (field.starts_with(kBalancesPrefix)) {
      static_cast<void>(
          read_balance(bt, key, std::string_view(field).substr(kBalancesPrefix.size())));
    } else if (std::find(kVenueKeys.begin(), kVenueKeys.end(), field) == kVenueKeys.end()) {
      throw ConfigError(
          fmt::format("backtest.{}: unknown key (latency_fixed_us, latency_jitter_us, "
                      "latency_sigma, latency_ack_sigma, latency_cancel_sigma, latency_ack_us, "
                      "latency_ack_jitter_us, latency_md_us, "
                      "latency_md_jitter_us, latency_cancel_us, latency_cancel_jitter_us, "
                      "latency_fill_us, latency_fill_jitter_us, latency_fill_sigma, "
                      "order_service_us, md_arrival, p_drop, supports_replace, stp, "
                      "orders_10s, orders_1d, orders_credit_fills, balances.<ASSET>){}",
                      key,
                      where));
    }
    if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
  }
  std::vector<sim::SimVenueConfig> out;
  for (const std::string& name : names) {
    const std::string prefix = std::string(kVenuesPrefix) + name + ".";
    sim::SimVenueConfig v = defaults;
    v.venue = cfg.venue_id(name);
    read_latency(bt, prefix, v);
    v.supports_replace = bt.get_bool(prefix + "supports_replace", defaults.supports_replace);
    if (bt.has(prefix + "stp")) {
      v.stp = bt.get_bool(prefix + "stp", false) ? sim::StpMode::CancelTaker : sim::StpMode::None;
    }
    v.orders_10s = non_negative(bt, prefix + "orders_10s", defaults.orders_10s);
    v.orders_1d = non_negative(bt, prefix + "orders_1d", defaults.orders_1d);
    v.orders_credit_fills =
        bt.get_bool(prefix + "orders_credit_fills", defaults.orders_credit_fills);
    out.push_back(v);
  }
  std::sort(out.begin(), out.end(), [](const sim::SimVenueConfig& a, const sim::SimVenueConfig& b) {
    return a.venue < b.venue;
  });
  return out;
}
// The strategy's account per simulated venue: [backtest.venues.<name>.balances] for that venue,
// else [backtest.balances] for every venue an instrument trades on. Neither: no accounts. The
// venues of a unified account (collateral = "unified") take the balances of its first venue.
std::vector<sim::SimAccountConfig> read_accounts(const Config& cfg, const GenericSection& bt) {
  const CollateralPlan collateral = cfg.collateral_plan();
  std::vector<sim::SimBalance> defaults;
  for (const auto& [key, value] : bt.values) {
    if (key.starts_with(kBalancesPrefix)) {
      defaults.push_back(
          read_balance(bt, key, std::string_view(key).substr(kBalancesPrefix.size())));
    }
  }
  std::vector<sim::SimAccountConfig> out;
  for (const VenueSection& venue : cfg.venues) {
    const std::string& name = venue.name;
    if (!traded_on(cfg, name)) continue;
    const std::string prefix =
        std::string(kVenuesPrefix) + name + "." + std::string(kBalancesPrefix);
    sim::SimAccountConfig a;
    a.venue = cfg.venue_id(name);
    bool own = false;
    for (const auto& [key, value] : bt.values) {
      if (!key.starts_with(prefix)) continue;
      own = true;
      a.balances.push_back(read_balance(bt, key, std::string_view(key).substr(prefix.size())));
    }
    if (const VenueId d = collateral.of(a.venue); d != a.venue) {
      if (own)
        throw ConfigError(
            fmt::format("backtest.venues.{}.balances: {} shares the balances of {} "
                        "(collateral = \"unified\"): give them there",
                        name,
                        name,
                        cfg.venues[d.value].name));
      if (std::any_of(
              out.begin(), out.end(), [&](const sim::SimAccountConfig& x) { return x.venue == d; }))
        out.push_back(std::move(a));
      continue;
    }
    if (!own) {
      if (defaults.empty()) continue;
      a.balances = defaults;
    }
    out.push_back(std::move(a));
  }
  return out;
}

// [backtest.positions]: `<SYMBOL> = "<qty>"` or `"<qty>@<avg_px>"`, signed, for the instrument of
// that symbol (the first listed when several venues trade it).
std::vector<StartPosition> read_positions(const GenericSection& bt, const InstrumentTable& table) {
  std::vector<StartPosition> out;
  for (const auto& [key, value] : bt.values) {
    if (!key.starts_with(kPositionsPrefix)) continue;
    const std::string_view symbol = std::string_view(key).substr(kPositionsPrefix.size());
    const auto line = bt.lines.find(key);
    const std::string where =
        line == bt.lines.end() ? std::string() : fmt::format(" (line {})", line->second);
    const Instrument* inst = nullptr;
    for (const Instrument& i : table) {
      if (i.symbol.view() == symbol) {
        inst = &i;
        break;
      }
    }
    if (inst == nullptr)
      throw ConfigError(fmt::format("backtest.{}: no instrument {}{}", key, symbol, where));
    const std::string text = bt.get_string(key, "");
    const std::size_t at = text.find('@');
    const auto qty = Qty::from_decimal(std::string_view(text).substr(0, at));
    std::optional<Price> px = Price{};
    if (at != std::string::npos) px = Price::from_decimal(std::string_view(text).substr(at + 1));
    if (!qty || !px || px->raw < 0) {
      throw ConfigError(fmt::format(
          "backtest.{}: '{}' is not \"<qty>\" or \"<qty>@<avg_px>\" (a string: \"-0.5@101.2\"){}",
          key,
          text,
          where));
    }
    out.push_back(StartPosition{inst->id, *qty, *px});
  }
  return out;
}

std::int64_t positive(const GenericSection& s, std::string_view key, std::int64_t def) {
  const std::int64_t v = s.get_int(key, def);
  if (v <= 0) throw ConfigError(std::string(key) + " must be > 0");
  return v;
}

// "1,10,60" or "[1, 10, 60]" (a TOML array arrives stringified) -> markout horizons. An empty
// string turns markouts off; a value that is not a positive number of seconds is an error.
std::vector<Duration> parse_horizons(const std::string& text) {
  std::vector<Duration> out;
  std::string_view s = text;
  while (!s.empty() && (s.front() == '[' || s.front() == ' ')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ']' || s.back() == ' ')) s.remove_suffix(1);
  std::size_t pos = 0;
  while (pos <= s.size() && !s.empty()) {
    const std::size_t comma = s.find(',', pos);
    std::string item(s.substr(pos, comma == std::string_view::npos ? comma : comma - pos));
    const auto first = item.find_first_not_of(" \t");
    const auto last = item.find_last_not_of(" \t");
    item = first == std::string::npos ? std::string() : item.substr(first, last - first + 1);
    if (!item.empty()) {
      char* end = nullptr;
      const double v = std::strtod(item.c_str(), &end);
      if (end == item.c_str() || *end != '\0' || !(v > 0.0) || v > 86'400.0) {
        throw ConfigError("backtest.markout_horizons_s: '" + item +
                          "' is not a number of seconds in (0, 86400]");
      }
      out.push_back(Duration{std::llround(v * 1e9)});
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  std::sort(out.begin(), out.end(), [](Duration a, Duration b) { return a.ns < b.ns; });
  out.erase(
      std::unique(out.begin(), out.end(), [](Duration a, Duration b) { return a.ns == b.ns; }),
      out.end());
  return out;
}

// Every [backtest] key from_config reads (docs/reference/configuration.md#backtest).
constexpr std::array<std::string_view, 45> kBacktestKeys = {"start_at",
                                                            "controls_from_journal",
                                                            "latency_from_journal",
                                                            "latency_fill_us",
                                                            "latency_fill_jitter_us",
                                                            "latency_fill_sigma",
                                                            "latency_sigma",
                                                            "latency_ack_sigma",
                                                            "latency_cancel_sigma",
                                                            "markout_horizons_s",
                                                            "initial_state",
                                                            "params_from_journal",
                                                            "params_pinned",
                                                            "orders_10s",
                                                            "orders_1d",
                                                            "orders_credit_fills",
                                                            "source",
                                                            "path",
                                                            "seed",
                                                            "output_dir",
                                                            "journal_out",
                                                            "equity_bar_s",
                                                            "duration_s",
                                                            "initial_capital",
                                                            "fill_model",
                                                            "queue_conservatism",
                                                            "p_drop",
                                                            "latency_fixed_us",
                                                            "latency_jitter_us",
                                                            "latency_ack_us",
                                                            "latency_ack_jitter_us",
                                                            "latency_md_us",
                                                            "latency_md_jitter_us",
                                                            "latency_cancel_us",
                                                            "latency_cancel_jitter_us",
                                                            "order_service_us",
                                                            "md_arrival",
                                                            "balances_from_journal",
                                                            "own_orders_in_feed",
                                                            "reconcile_on_unknown_cancel",
                                                            "reorder_window_ms",
                                                            "transfer_latency_ms",
                                                            "transfer_p_fail",
                                                            "transfer_p_unknown",
                                                            "transfer_hang_ms"};

void check_backtest_keys(const GenericSection& bt) {
  for (const auto& [key, value] : bt.values) {
    if (std::find(kBacktestKeys.begin(), kBacktestKeys.end(), key) != kBacktestKeys.end()) continue;
    if (key.starts_with(kVenuesPrefix)) continue;     // read_venues() checks those
    if (key.starts_with(kBalancesPrefix)) continue;   // read_accounts() checks those
    if (key.starts_with(kPositionsPrefix)) continue;  // read_positions() checks those
    const auto line = bt.lines.find(key);
    throw ConfigError(
        "unknown key 'backtest." + key + "'", line == bt.lines.end() ? 0 : line->second, 0);
  }
}
}  // namespace

namespace {
// [[universe]] in a backtest: the [[instruments]] entries a rule of their venue matches are listed
// at their first data, the others are in the table from the start. Ids are dense and the engine
// gives the next one, so the listed ones come last. A rule's expiry_within_d does not apply: the
// configuration names what the run trades.
void defer_universe(const Config& cfg, BacktestConfig& b) {
  if (cfg.universe.empty()) return;
  const auto rule_of = [&](const Instrument& i) -> const UniverseRule* {
    for (const UniverseRule& r : cfg.universe) {
      if (i.venue.value >= b.venue_names.size() || r.venue != b.venue_names[i.venue.value])
        continue;
      UniverseRule any_expiry = r;
      any_expiry.expiry_within_ns = 0;
      if (any_expiry.matches(i, 0)) return &r;
    }
    return nullptr;
  };
  std::size_t first = b.instruments.size();
  for (const Instrument& i : b.instruments) {
    const UniverseRule* r = rule_of(i);
    if (r == nullptr) {
      if (first < b.instruments.size()) {
        throw ConfigError("backtest: [[instruments]] " + std::string(i.symbol.view()) +
                          " comes after one a [[universe]] rule lists at its first data; put the "
                          "instruments the rules match last");
      }
      continue;
    }
    if (first == b.instruments.size()) first = i.id.value;
    b.deferred_tiers.push_back(r->tier);
  }
  if (first == b.instruments.size()) return;
  if (first == 0) {
    throw ConfigError(
        "backtest: every [[instruments]] entry matches a [[universe]] rule; at least one must be "
        "in the table from the start");
  }
  b.listed_at_start = first;
  b.engine.max_instruments = std::max(b.engine.max_instruments, b.instruments.size());
}
}  // namespace

BacktestConfig BacktestConfig::from_config(const Config& cfg) {
  BacktestConfig b;
  b.engine.rng_seed = cfg.engine.rng_seed;
  b.engine.max_events_per_step = cfg.engine.max_events_per_step;
  b.engine.crossed_grace = milliseconds(cfg.engine.crossed_grace_ms);
  b.engine.max_param_age = milliseconds(cfg.strategy.max_param_age_ms);
  b.engine.markout_ms = cfg.engine.markout_ms;
  b.engine.state_file = cfg.strategy.state_file;
  b.engine.state_interval = seconds(cfg.strategy.state_interval_s);
  b.engine.checkpoint_interval = seconds(cfg.engine.checkpoint_s);
  // A replay reruns the engine's own timers from the journal; they must find the settings the
  // recorded session ran with (the ack sweep's timeout, the flatten's period and deadline).
  b.engine.ack_timeout = milliseconds(cfg.engine.ack_timeout_ms);
  b.engine.flatten_interval = milliseconds(cfg.engine.flatten_interval_ms);
  b.engine.flatten_timeout = milliseconds(cfg.engine.flatten_timeout_ms);
  b.engine.flatten_slippage_bps = cfg.engine.flatten_slippage_bps;
  b.engine.cancel_unknown_own = cfg.engine.cancel_unknown == "own";
  b.engine.base_flows = base_flows_of(cfg.engine.base_flows);
  b.engine.base_flows_settle = seconds(cfg.engine.base_flows_settle_s);
  b.engine.base_flows_from_zero = cfg.engine.base_flows_from == "zero";
  b.engine.md_on_demand = cfg.engine.md_on_demand;
  b.engine.md_release = seconds(cfg.engine.md_release_s);
  b.engine.order_slots = static_cast<std::size_t>(cfg.engine.order_slots);
  b.engine.max_instruments = static_cast<std::size_t>(cfg.engine.max_instruments);
  b.engine.expiry_pull = seconds(cfg.engine.expiry_pull_s);
  b.engine.latency_publish_interval = milliseconds(cfg.engine.latency_publish_ms);
  b.engine.spin_mode = SpinMode::Busy;
  b.engine.risk = cfg.risk_limits();
  b.engine.fill_cluster = cfg.fill_cluster_config();
  b.engine.reduce_only = cfg.risk.reduce_only;
  b.engine.reduce_only_venues = cfg.reduce_only_venues();
  b.engine.quotes = cfg.quote_params();
  b.engine.capacity = cfg.capacity_config();
  b.instruments = load_instruments(cfg);
  if (b.instruments.size() == 0) throw ConfigError("backtest: no [[instruments]] configured");
  b.accounting = cfg.accounting;
  for (const VenueSection& v : cfg.venues) b.venue_names.push_back(v.name);
  b.strategy = cfg.strategy.name;
  b.params = cfg.strategy.params;
  b.param_groups = cfg.strategy.groups;
  b.param_overrides = cfg.strategy.overrides;
  b.config_toml = cfg.effective_toml();

  const GenericSection& bt = cfg.backtest;
  const GenericSection& sm = cfg.sim;
  b.warnings = cfg.warnings;
  check_backtest_keys(bt);
  b.engine.fx = b.fx_plan(b.instruments);
  b.engine.hazard = hazard_config(cfg, b.instruments, b.venue_names);
  b.engine.windows = window_config(cfg, b.instruments, b.venue_names);
  b.engine.inputs = inputs_config(cfg);
  b.underlying = cfg.risk.underlying;
  b.factors = cfg.factors_spec();
  defer_universe(cfg, b);
  if (b.listed_at_start != 0) {
    // What the engine starts with; a listed instrument joins its underlying as it is listed.
    InstrumentTable start;
    for (const Instrument& i : b.instruments) {
      if (i.id.value < b.listed_at_start) static_cast<void>(start.add(i));
    }
    b.engine.factors = b.factor_plan(start);
  } else {
    b.engine.factors = b.factor_plan(b.instruments);
  }
  b.set_seed(static_cast<std::uint64_t>(bt.get_int("seed", sm.get_int("seed", 1))));
  b.source = bt.get_string("source", "");
  b.path = bt.get_string("path", "");
  b.output_dir = bt.get_string("output_dir", "runs/backtest");
  b.journal_out = bt.get_string("journal_out", "");
  b.equity_bar = seconds(positive(bt, "equity_bar_s", 1));
  b.duration = seconds(positive(bt, "duration_s", sm.get_int("duration_s", 60)));
  b.initial_capital = bt.get_double("initial_capital", 0.0);
  if (bt.has("markout_horizons_s"))
    b.markout_horizons = parse_horizons(bt.get_string("markout_horizons_s", ""));
  b.generator_seed_levels = static_cast<int>(positive(sm, "seed_levels", 20));

  sim::SimTransportConfig& t = b.transport;
  const auto fm = parse_fill_model(bt.get_string("fill_model", "matching"));
  if (!fm) throw ConfigError("backtest.fill_model must be matching | l2_queue | l3_queue");
  t.fill_model = *fm;
  // One value for the fill model and the strategy's estimate of it (ctx.queue_ahead).
  const double c = bt.get_double("queue_conservatism", cfg.engine.queue_conservatism);
  if (!(c >= 0.0 && c <= 1.0)) throw ConfigError("backtest.queue_conservatism must be in [0, 1]");
  t.queue_conservatism_bps = static_cast<std::int64_t>(std::llround(c * 10'000.0));
  sim::SimVenueConfig defaults;  // [backtest] latency_*, [engine] supports_replace, [risk] stp
  defaults.order_out = sim::LatencyParams{microseconds(200), microseconds(50), 0.0};
  defaults.md_in = sim::LatencyParams{};
  read_latency(bt, "", defaults);
  t.order_out = defaults.order_out;
  t.ack_in = defaults.ack_in;
  t.md_in = defaults.md_in;
  t.md_recorded_arrival = defaults.md_recorded_arrival;
  t.cancel_latency = defaults.cancel_latency;
  t.cancel_out = defaults.cancel_out;
  t.order_service = defaults.order_service;
  t.fill_latency = defaults.fill_latency;
  t.fill_in = defaults.fill_in;
  t.supports_replace = cfg.engine.supports_replace;
  t.stp = cfg.risk.stp ? sim::StpMode::CancelTaker : sim::StpMode::None;
  defaults.supports_replace = t.supports_replace;
  defaults.stp = t.stp;
  t.orders_10s = non_negative(bt, "orders_10s", 0);
  t.orders_1d = non_negative(bt, "orders_1d", 0);
  t.orders_credit_fills = bt.get_bool("orders_credit_fills", false);
  defaults.orders_10s = t.orders_10s;
  defaults.orders_1d = t.orders_1d;
  defaults.orders_credit_fills = t.orders_credit_fills;
  t.venues = read_venues(cfg, bt, defaults);
  t.accounts = read_accounts(cfg, bt);
  t.pools = cfg.pool_plan();
  t.collateral = cfg.collateral_plan();
  b.engine.pools = t.pools;
  b.engine.homes = pool_homes(cfg, b.instruments);
  for (const VenueSection& v : cfg.venues) {
    if (!v.treasury.enabled) continue;
    TreasuryConfig tc = cfg.treasury_config(v.name);
    tc.state_file.clear();  // simulated time: nothing survives the run
    b.treasuries.push_back(std::move(tc));
  }
  const std::int64_t transfer_ms = bt.get_int("transfer_latency_ms", 0);
  if (transfer_ms < 0) throw ConfigError("backtest.transfer_latency_ms must be >= 0");
  b.transfer_latency = milliseconds(transfer_ms);
  b.transfer_p_fail = bt.get_double("transfer_p_fail", 0.0);
  b.transfer_p_unknown = bt.get_double("transfer_p_unknown", 0.0);
  if (b.transfer_p_fail < 0.0 || b.transfer_p_unknown < 0.0 ||
      b.transfer_p_fail + b.transfer_p_unknown > 1.0)
    throw ConfigError(
        "backtest.transfer_p_fail and transfer_p_unknown must be 0 to 1 and add up to at most 1");
  const std::int64_t hang_ms = bt.get_int("transfer_hang_ms", 90'000);
  if (hang_ms < 0) throw ConfigError("backtest.transfer_hang_ms must be >= 0");
  b.transfer_hang = milliseconds(hang_ms);
  t.own_orders_in_feed = bt.get_bool("own_orders_in_feed", true);
  t.reconcile_on_unknown_cancel = bt.get_bool("reconcile_on_unknown_cancel", false);
  b.balances_from_journal = bt.get_bool("balances_from_journal", false);
  b.positions = read_positions(bt, b.instruments);
  if (bt.has("start_at")) {
    // Unix seconds, or a UTC time ("2026-10-20T08:00:00Z").
    const std::string text = bt.get_string("start_at", "");
    char* end = nullptr;
    const double secs = std::strtod(text.c_str(), &end);
    if (end != text.c_str() && *end == '\0' && secs > 0.0) {
      b.start_at = Timestamp{std::llround(secs * 1e9)};
    } else if (const std::optional<std::int64_t> utc = parse_utc_time(text)) {
      b.start_at = Timestamp{*utc};
    } else {
      throw ConfigError("backtest.start_at: '" + text +
                        "' is neither unix seconds nor a UTC time (2026-10-20T08:00:00Z)");
    }
  }
  b.latency_from_journal = bt.get_bool("latency_from_journal", false);
  b.params_from_journal = bt.get_bool("params_from_journal", false);
  {
    std::stringstream pinned(bt.get_string("params_pinned", ""));
    for (std::string name; std::getline(pinned, name, ',');)
      if (!name.empty()) b.params_pinned.push_back(name);
  }
  b.controls_from_journal = bt.get_bool("controls_from_journal", false);
  b.ab = cfg.ab;
  if (const std::string s = bt.get_string("initial_state", "state_file"); s == "journal") {
    b.initial_state = InitialState::Journal;
  } else if (s == "none") {
    b.initial_state = InitialState::None;
  } else if (s != "state_file") {
    throw ConfigError("backtest.initial_state: '" + s + "' is not state_file, journal or none");
  }
  const std::int64_t window = bt.get_int("reorder_window_ms", 1000);
  if (window < 0) throw ConfigError("backtest.reorder_window_ms must be >= 0");
  b.reorder_window = milliseconds(window);
  t.md.interval = milliseconds(positive(sm, "depth_update_ms", 100));
  t.md.book_ticker = sm.get_bool("book_ticker", true);
  t.venue = VenueId{0};
  // Each instrument pays its own venue's schedule; [[instruments]] maker_bps / taker_bps
  // override one instrument. The default covers instruments added outside the config. The engine
  // reports the same table to the strategy (the runner copies transport.fees at the start).
  t.fees = fee_table(cfg);
  b.engine.fees = t.fees;
  b.engine.balance = balance_config(cfg);
  b.engine.collateral = cfg.collateral_plan();
  t.initial_margin.assign(
      b.engine.balance.initial_margin.begin(),
      b.engine.balance.initial_margin.begin() + static_cast<std::ptrdiff_t>(b.instruments.size()));
  b.engine.perp = perp_config(cfg);

  sim::MarketGeneratorParams& g = b.generator;
  const Instrument& inst = b.instruments.get(InstrumentId{0});
  g.tick = inst.tick;
  g.lot = inst.lot;
  if (const std::string s = sm.get_string("start_mid", ""); !s.empty()) {
    const auto p = Price::from_decimal(s);
    if (!p || !p->is_positive())
      throw ConfigError("sim.start_mid: '" + s + "' is not a positive decimal");
    g.start_mid = *p;
  }
  g.limit_rate_per_s = sm.get_double("limit_rate_per_s", g.limit_rate_per_s);
  g.market_rate_per_s = sm.get_double("market_rate_per_s", g.market_rate_per_s);
  g.mid_step_rate_per_s = sm.get_double("mid_step_rate_per_s", g.mid_step_rate_per_s);
  g.cancel_rate_per_order_s = sm.get_double("cancel_rate_per_order_s", g.cancel_rate_per_order_s);
  // The market's shape in bps of start_mid, each replaced by its tick key when that is given.
  for (const auto& [bps_key, tick_key] : {std::pair{"spread_bps", "base_spread_ticks"},
                                          std::pair{"mid_step_bps", "mid_step_ticks"},
                                          std::pair{"depth_bps", "offset_p"}}) {
    if (sm.has(bps_key) && sm.has(tick_key)) {
      throw ConfigError(std::string("sim: set ") + bps_key + " or " + tick_key + ", not both");
    }
    if (sm.has(bps_key) && !(sm.get_double(bps_key) > 0.0))
      throw ConfigError(std::string("sim.") + bps_key + " must be > 0");
  }
  b.set_market_bps(sm.get_double("spread_bps", kDefaultSpreadBps),
                   sm.get_double("mid_step_bps", kDefaultMidStepBps),
                   sm.get_double("depth_bps", kDefaultDepthBps));
  if (sm.has("offset_p")) {
    g.offset_p = sm.get_double("offset_p", g.offset_p);
    g.depth_ticks = 0.0;
  }
  g.base_spread_ticks = static_cast<int>(sm.get_int("base_spread_ticks", g.base_spread_ticks));
  g.mid_step_ticks = static_cast<int>(sm.get_int("mid_step_ticks", g.mid_step_ticks));
  if (g.mid_step_ticks < 1) throw ConfigError("sim.mid_step_ticks must be >= 1");
  g.limit_qty_median_lots = sm.get_double("limit_qty_median_lots", g.limit_qty_median_lots);
  g.market_qty_median_lots = sm.get_double("market_qty_median_lots", g.market_qty_median_lots);
  g.regimes = sm.get_bool("regimes", g.regimes);
  g.volatile_mult = sm.get_double("volatile_mult", g.volatile_mult);
  if (!(g.offset_p > 0.0 && g.offset_p <= 1.0)) throw ConfigError("sim.offset_p must be in (0, 1]");
  if (g.base_spread_ticks < 1) throw ConfigError("sim.base_spread_ticks must be >= 1");
  return b;
}

FxPlan BacktestConfig::fx_plan(const InstrumentTable& table) {
  std::string warning;
  auto plan =
      session_fx_plan(table, accounting, venue_names, false, engine.risk.reads_totals(), &warning);
  if (!plan) throw ConfigError(plan.error());
  if (!warning.empty()) warnings.push_back(warning);
  return *plan;
}

FactorPlan BacktestConfig::factor_plan(const InstrumentTable& table) const {
  if (!factors_configured()) return {};
  auto plan = build_factor_plan(table, factors, underlying);
  if (!plan) throw ConfigError(plan.error());
  return std::move(*plan);
}

void BacktestConfig::set_market_bps(double spread_bps, double mid_step_bps, double depth_bps) {
  sim::MarketGeneratorParams& g = generator;
  const double ticks_per_bps = static_cast<double>(g.start_mid.raw) * 1e-4 /
                               static_cast<double>(g.tick.raw > 0 ? g.tick.raw : 1);
  auto ticks = [&](double bps) {
    return static_cast<int>(std::max<long long>(1, std::llround(bps * ticks_per_bps)));
  };
  g.base_spread_ticks = ticks(spread_bps / 2.0);
  g.mid_step_ticks = ticks(mid_step_bps);
  g.depth_ticks = std::max(1.0, depth_bps * ticks_per_bps);
}

bool BacktestConfig::set_setting(std::string_view key, std::string_view value) {
  if (std::find(kSweepSettings.begin(), kSweepSettings.end(), key) == kSweepSettings.end())
    return false;
  double v = 0.0;
  const char* const last = value.data() + value.size();
  const auto [end, ec] = std::from_chars(value.data(), last, v);
  if (ec != std::errc{} || end != last || !std::isfinite(v))
    throw std::invalid_argument(fmt::format("{}: '{}' is not a number", key, value));
  const auto fail = [&](std::string_view range) {
    throw std::invalid_argument(fmt::format("{} must be {}, got {}", key, range, value));
  };
  sim::SimTransportConfig& t = transport;
  if (key.ends_with("_us")) {
    if (!(v >= 0.0 && v <= 1e12) || v != std::floor(v)) fail("a whole number of microseconds >= 0");
    const Duration d = microseconds(static_cast<std::int64_t>(v));
    if (key == "latency_fixed_us") {
      t.order_out.fixed = d;
      t.ack_in.fixed = d;
    } else if (key == "latency_jitter_us") {
      t.order_out.jitter = d;
      t.ack_in.jitter = d;
    } else if (key == "latency_md_us") {
      t.md_in.fixed = d;
    } else {
      t.md_in.jitter = d;
    }
  } else if (key == "p_drop") {
    if (!(v >= 0.0 && v < 1.0)) fail("in [0, 1)");
    t.order_out.p_drop = v;
  } else if (key == "queue_conservatism") {
    if (!(v >= 0.0 && v <= 1.0)) fail("in [0, 1]");
    t.queue_conservatism_bps = std::llround(v * 10'000.0);
  } else {
    if (!(std::fabs(v) <= 10'000.0)) fail("in [-10000, 10000] bps");
    sim::FeeSchedule s = t.fees.default_schedule();
    (key == "maker_fee_bps" ? s.maker_cbps : s.taker_cbps) =
        static_cast<std::int32_t>(std::llround(v * 100.0));
    t.fees = sim::FeeModel::uniform(s);
  }
  return true;
}

BacktestConfig BacktestConfig::single_instrument(std::string_view symbol, Price tick, Qty lot) {
  BacktestConfig b;
  Instrument i{};
  i.symbol = symbol;
  i.venue = VenueId{0};
  i.flags = Instrument::kEnabled;
  i.tick = tick;
  i.lot = lot;
  i.min_qty = lot;
  if (!b.instruments.add(i)) throw ConfigError("single_instrument: invalid tick/lot/symbol");
  b.generator.tick = tick;
  b.generator.lot = lot;
  b.engine.quotes.min_requote_interval = milliseconds(50);
  return b;
}

}  // namespace fastmm::bt
