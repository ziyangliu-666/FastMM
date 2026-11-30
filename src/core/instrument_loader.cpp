// Builds the InstrumentTable from [[instruments]] with exact decimal parsing.
#include "fastmm/config/config.hpp"

#include <fmt/format.h>

#include <cstdlib>
#include <ctime>

namespace fastmm {

namespace {

template <class F>
F decimal_or_throw(const std::string& s,
                   const InstrumentSection& i,
                   const char* what,
                   F def = F{}) {
  if (s.empty()) return def;
  const auto v = F::from_decimal(s);
  if (!v)
    throw ConfigError(
        fmt::format("instrument {}: {} '{}' is not a valid decimal", i.symbol, what, s));
  return *v;
}

AssetClass parse_asset_class(const std::string& s, const InstrumentSection& i) {
  if (s == "spot") return AssetClass::Spot;
  if (s == "perpetual" || s == "perp") return AssetClass::Perpetual;
  if (s == "future" || s == "futures") return AssetClass::Future;
  if (s == "option") return AssetClass::Option;
  if (s == "fx") return AssetClass::Fx;
  if (s == "equity") return AssetClass::Equity;
  throw ConfigError(fmt::format("instrument {}: unknown asset_class '{}'", i.symbol, s));
}

// "YYYY-MM-DD" or "YYYY-MM-DDTHH:MM:SSZ" -> ns since epoch (UTC).
std::int64_t parse_expiry(const std::string& s, const InstrumentSection& i) {
  if (s.empty()) return 0;
  tm t{};
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
  const int n = std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &sec);
  if (n < 3) throw ConfigError(fmt::format("instrument {}: bad expiry '{}'", i.symbol, s));
  t.tm_year = y - 1900;
  t.tm_mon = mo - 1;
  t.tm_mday = d;
  t.tm_hour = h;
  t.tm_min = mi;
  t.tm_sec = sec;
  const time_t secs = timegm(&t);
  return static_cast<std::int64_t>(secs) * 1'000'000'000;
}

}  // namespace

InstrumentTable load_instruments(const Config& cfg) {
  InstrumentTable table;
  for (const InstrumentSection& i : cfg.instruments) {
    Instrument inst{};
    const VenueId venue = cfg.venue_id(i.venue);
    if (!venue.valid())
      throw ConfigError(fmt::format("instrument {}: unknown venue '{}'", i.symbol, i.venue));
    inst.venue = venue;
    if (!inst.symbol.assign(i.symbol))
      throw ConfigError(fmt::format("instrument symbol '{}' is too long", i.symbol));
    static_cast<void>(inst.base.assign(i.base));
    static_cast<void>(inst.quote.assign(i.quote));
    inst.asset_class = parse_asset_class(i.asset_class, i);
    inst.flags = static_cast<std::uint8_t>(i.enabled ? Instrument::kEnabled : 0);
    inst.price_decimals = static_cast<std::uint8_t>(i.price_decimals);
    inst.tick = decimal_or_throw<Price>(i.tick, i, "tick");
    inst.lot = decimal_or_throw<Qty>(i.lot, i, "lot");
    inst.min_qty = decimal_or_throw<Qty>(i.min_qty, i, "min_qty", inst.lot);
    inst.max_qty = decimal_or_throw<Qty>(i.max_qty, i, "max_qty");
    inst.min_notional = decimal_or_throw<Notional>(i.min_notional, i, "min_notional");
    inst.contract_multiplier =
        decimal_or_throw<Qty>(i.contract_multiplier, i, "contract_multiplier", Qty::from_int(1));
    inst.expiry_ns = parse_expiry(i.expiry, i);
    inst.strike = decimal_or_throw<Price>(i.strike, i, "strike");
    if (i.option_type == "call") {
      inst.option_type = OptionType::Call;
    } else if (i.option_type == "put") {
      inst.option_type = OptionType::Put;
    } else if (!i.option_type.empty()) {
      throw ConfigError(fmt::format("instrument {}: option_type must be call|put", i.symbol));
    }
    if (!inst.tick.is_positive())
      throw ConfigError(fmt::format("instrument {}: tick must be > 0", i.symbol));
    if (!inst.lot.is_positive())
      throw ConfigError(fmt::format("instrument {}: lot must be > 0", i.symbol));
    if (!inst.contract_multiplier.is_positive()) {
      throw ConfigError(fmt::format("instrument {}: contract_multiplier must be > 0", i.symbol));
    }
    auto r = table.add(inst);
    if (!r) {
      const char* why = r.error() == InstrumentError::DuplicateSymbol ? "duplicate symbol"
                        : r.error() == InstrumentError::TableFull     ? "too many instruments"
                                                                      : "invalid instrument";
      throw ConfigError(fmt::format("instrument {}@{}: {}", i.symbol, i.venue, why));
    }
  }
  return table;
}

FeeTable fee_table(const Config& cfg,
                   const InstrumentTable* table,
                   const std::vector<std::string>* venue_names) {
  FeeTable t;
  if (!cfg.venues.empty())
    t.set_default(FeeRates::from_bps(cfg.venues[0].fees.maker_bps, cfg.venues[0].fees.taker_bps));
  const auto rates = [&](const InstrumentSection& is) {
    const VenueSection* v = cfg.venue(is.venue);
    const FeesSection vf = v != nullptr ? v->fees : FeesSection{};
    return FeeRates::from_bps(is.maker_bps.value_or(vf.maker_bps),
                              is.taker_bps.value_or(vf.taker_bps));
  };
  // Each venue's own, for the instruments listed on it later.
  for (std::size_t k = 0; k < (venue_names != nullptr ? venue_names->size() : cfg.venues.size());
       ++k) {
    const VenueSection* v = venue_names != nullptr ? cfg.venue((*venue_names)[k]) : &cfg.venues[k];
    if (v != nullptr)
      t.set_venue(VenueId{static_cast<std::uint8_t>(k)},
                  FeeRates::from_bps(v->fees.maker_bps, v->fees.taker_bps));
  }
  if (table == nullptr) {
    for (std::size_t k = 0; k < cfg.instruments.size() && k < max_instruments(); ++k)
      t.set_instrument(InstrumentId{static_cast<std::uint32_t>(k)}, rates(cfg.instruments[k]));
    return t;
  }
  for (const Instrument& inst : *table) {
    std::string_view venue;
    if (venue_names != nullptr && inst.venue.value < venue_names->size()) {
      venue = (*venue_names)[inst.venue.value];
    } else if (inst.venue.value < cfg.venues.size()) {
      venue = cfg.venues[inst.venue.value].name;
    }
    for (const InstrumentSection& is : cfg.instruments) {
      if (is.venue == venue && is.symbol == inst.symbol.view()) {
        t.set_instrument(inst.id, rates(is));
        break;
      }
    }
    if (!t.has_override(inst.id)) {
      if (const VenueSection* v = cfg.venue(venue))
        t.set_instrument(inst.id, FeeRates::from_bps(v->fees.maker_bps, v->fees.taker_bps));
    }
  }
  return t;
}

BalanceConfig balance_config(const Config& cfg,
                             const InstrumentTable* table,
                             const std::vector<std::string>* venue_names) {
  BalanceConfig b;
  b.check = cfg.risk.check_balance;
  const auto rate = [](const InstrumentSection& is) {
    if (is.initial_margin.empty()) return Ratio{};
    const auto r = Ratio::from_decimal(is.initial_margin);
    if (!r || r->raw < 0 || r->raw > kFixedScale)
      throw ConfigError(
          fmt::format("instrument {}@{}: initial_margin '{}' must be a decimal in [0, 1]",
                      is.symbol,
                      is.venue,
                      is.initial_margin));
    return *r;
  };
  if (table == nullptr) {
    for (std::size_t k = 0; k < cfg.instruments.size() && k < max_instruments(); ++k)
      b.initial_margin[k] = rate(cfg.instruments[k]);
    return b;
  }
  for (const Instrument& inst : *table) {
    std::string_view venue;
    if (venue_names != nullptr && inst.venue.value < venue_names->size()) {
      venue = (*venue_names)[inst.venue.value];
    } else if (inst.venue.value < cfg.venues.size()) {
      venue = cfg.venues[inst.venue.value].name;
    }
    for (const InstrumentSection& is : cfg.instruments) {
      if (is.venue == venue && is.symbol == inst.symbol.view()) {
        b.initial_margin[inst.id.value] = rate(is);
        break;
      }
    }
  }
  return b;
}

PerpConfig perp_config(const Config& cfg) {
  PerpConfig p;
  p.venue_mark = cfg.accounting.mark != "mid";
  p.stale_mark = milliseconds(cfg.accounting.stale_mark_ms);
  p.stale_funding = milliseconds(cfg.accounting.stale_funding_ms);
  return p;
}

}  // namespace fastmm
