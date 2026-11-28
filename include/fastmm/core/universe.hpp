#pragma once
// [[universe]]: rules a venue lists instruments by while the session runs, instead of naming each
// one in [[instruments]]. A connector that discovers instruments (VenueCaps::discovery) reads the
// venue's instrument list every refresh_s and hands the engine each instrument a rule of its venue
// matches that its table does not hold yet (InstrumentListMsg, cause kDiscovered), at the rule's
// tier. A backtest lists an [[instruments]] entry a rule matches when its market data begins.
//
//   [[universe]]
//   venue = "binance"      # a [venues.<name>] table
//   match = "*USDT"        # the venue's symbol: * any run of characters, ? one; case-insensitive
//   asset_class = "spot"   # optional: spot, perpetual, future, option
//   base = "BTC"           # optional: the base asset
//   quote = "USDT"         # optional: the quote asset
//   expiry_within_d = 30   # optional: expiring within this many days (options, futures)
//   tier = "watched"       # where a listed instrument starts: known (default), watched, quoted
//   refresh_s = 60         # how often the venue's list is read (the venue's shortest rule wins)
#include "fastmm/core/enums.hpp"
#include "fastmm/core/instrument.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace fastmm {

// `text` against `pattern`: `*` any run of characters (none included), `?` one character, anything
// else itself, ASCII case ignored. Linear in the input's length times the pattern's at worst.
[[nodiscard]] constexpr bool glob_match(std::string_view pattern, std::string_view text) noexcept {
  const auto lower = [](char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  };
  std::size_t p = 0;
  std::size_t t = 0;
  std::size_t star = std::string_view::npos;
  std::size_t resume = 0;
  while (t < text.size()) {
    if (p < pattern.size() && (pattern[p] == '?' || lower(pattern[p]) == lower(text[t]))) {
      ++p;
      ++t;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star = p++;
      resume = t;
    } else if (star != std::string_view::npos) {
      p = star + 1;
      t = ++resume;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}

struct UniverseRule {
  static constexpr std::int64_t kDefaultRefreshS = 60;
  static constexpr std::int64_t kMinRefreshS = 10;

  std::string venue;  // [venues.<name>]
  std::string match = "*";
  std::optional<AssetClass> asset_class;
  std::string base;                   // empty: any
  std::string quote;                  // empty: any
  std::int64_t expiry_within_ns = 0;  // 0: any expiry, or none
  Tier tier = Tier::Known;
  std::int64_t refresh_s = kDefaultRefreshS;

  // Whether the rule takes `inst` (its venue aside) at wall time `now_ns`: the symbol matches, the
  // asset class, base and quote are the rule's, and with expiry_within_ns it expires after `now_ns`
  // and within that window.
  [[nodiscard]] bool matches(const Instrument& inst, std::int64_t now_ns) const noexcept {
    if (!glob_match(match, inst.symbol.view())) return false;
    if (asset_class && inst.asset_class != *asset_class) return false;
    if (!base.empty() && !iequals(base, inst.base.view())) return false;
    if (!quote.empty() && !iequals(quote, inst.quote.view())) return false;
    if (expiry_within_ns > 0 &&
        (inst.expiry_ns <= now_ns || inst.expiry_ns - now_ns > expiry_within_ns))
      return false;
    return true;
  }

 private:
  [[nodiscard]] static bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
      const auto l = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
      if (l(a[i]) != l(b[i])) return false;
    }
    return true;
  }
};

// "spot", "perpetual" (or "perp"), "future", "option", "fx", "equity" as [[instruments]] spells
// them; nullopt for anything else.
[[nodiscard]] constexpr std::optional<AssetClass> parse_asset_class(std::string_view s) noexcept {
  if (s == "spot") return AssetClass::Spot;
  if (s == "perpetual" || s == "perp") return AssetClass::Perpetual;
  if (s == "future" || s == "futures") return AssetClass::Future;
  if (s == "option") return AssetClass::Option;
  if (s == "fx") return AssetClass::Fx;
  if (s == "equity") return AssetClass::Equity;
  return std::nullopt;
}

}  // namespace fastmm
