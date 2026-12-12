#pragma once
// Control-path decoders for Binance REST bodies (allocation allowed; never on the hot path):
//   GET /api/v3/exchangeInfo  -> per-symbol filters (rest-api.md "Exchange information",
//                                filters.md PRICE_FILTER / LOT_SIZE / NOTIONAL / MIN_NOTIONAL)
//   GET /api/v3/time          -> serverTime
//   GET /api/v3/account / account.status -> balances[]{asset,free,locked}, updateTime
//                                (rest-api.md / web-socket-api.md "Account information")
//   GET /api/v3/account/commission -> the account's fee rates on one symbol (rest-api.md
//                                "Query Commission Rates", faqs/commission_faq.md)
//   GET /api/v3/rateLimit/order -> the account's ORDERS windows (rest-api.md "Query Unfilled
//                                Order Count")
//   {"code":..,"msg":..}      -> error envelope (errors.md)
//   POST /api/v3/userDataStream -> listenKey (legacy; the sim exchange)
#include "fastmm/core/enums.hpp"
#include "fastmm/core/fees.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/instrument.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace fastmm::venues::binance {

struct SymbolFilters {
  std::string symbol;
  std::string status;  // "TRADING"
  std::string base_asset;
  std::string quote_asset;
  Price tick{};                   // PRICE_FILTER.tickSize
  Qty step{};                     // LOT_SIZE.stepSize
  Qty min_qty{};                  // LOT_SIZE.minQty
  Qty max_qty{};                  // LOT_SIZE.maxQty
  Notional min_notional{};        // NOTIONAL.minNotional or MIN_NOTIONAL.minNotional
  Notional max_notional{};        // NOTIONAL.maxNotional (0 = none)
  bool post_only_allowed = true;  // "LIMIT_MAKER" in orderTypes
};

// exchangeInfo `status` (enums.md "Symbol status": PRE_TRADING, TRADING, POST_TRADING,
// END_OF_DAY, HALT, AUCTION_MATCH, BREAK): END_OF_DAY is closed, the others but TRADING halted.
[[nodiscard]] constexpr TradingStatus trading_status(std::string_view status) noexcept {
  if (status == "TRADING") return TradingStatus::Trading;
  if (status == "END_OF_DAY") return TradingStatus::Closed;
  return TradingStatus::Halted;
}

// The instrument a symbol of exchangeInfo is on `venue`, as a session lists it (no id).
[[nodiscard]] inline Instrument listed_instrument(VenueId venue, const SymbolFilters& f) noexcept {
  Instrument inst{};
  inst.venue = venue;
  inst.asset_class = AssetClass::Spot;
  inst.flags = Instrument::kEnabled;
  static_cast<void>(inst.symbol.assign(f.symbol));
  static_cast<void>(inst.base.assign(f.base_asset));
  static_cast<void>(inst.quote.assign(f.quote_asset));
  inst.tick = f.tick;
  inst.lot = f.step;
  inst.min_qty = f.min_qty.is_positive() ? f.min_qty : f.step;
  inst.max_qty = f.max_qty;
  inst.min_notional = f.min_notional;
  inst.max_notional = f.max_notional;
  inst.status = trading_status(f.status);
  return inst;
}

struct RateLimitRule {
  std::string type;      // REQUEST_WEIGHT | ORDERS | RAW_REQUESTS
  std::string interval;  // SECOND | MINUTE | DAY
  int interval_num = 1;
  std::int64_t limit = 0;
  std::int64_t count = -1;  // GET /api/v3/rateLimit/order: the account's count; -1: not given
  [[nodiscard]] std::int64_t window_ns() const noexcept {
    std::int64_t s = interval_num;
    if (interval == "MINUTE") s *= 60;
    if (interval == "HOUR") s *= 3600;
    if (interval == "DAY") s *= 86400;
    return s * 1'000'000'000;
  }
};

struct ExchangeInfo {
  std::int64_t server_time_ms = 0;
  std::vector<RateLimitRule> rate_limits;
  std::vector<SymbolFilters> symbols;
};

// The rates a fill on the symbol pays: standard, special and tax commission added up
// (commission_faq.md "How is the commission calculated?"), maker and taker each plus the larger of
// the buyer and seller rates. `side_dependent` when buyer and seller differ, which one maker/taker
// pair cannot express. The BNB discount is left out: a commission paid in BNB is not booked
// (FeeAsset::Other). 1 cbps = 1e-6: finer rates are rounded to the nearest cbps.
struct CommissionRates {
  std::string symbol;
  FeeRates rates;
  bool side_dependent = false;
};

// One asset of the account: free (spendable) and locked (held by open orders), in the asset.
struct AccountBalance {
  std::string asset;
  Notional free{};
  Notional locked{};
};

// Returns an error description or empty on success.
std::string decode_exchange_info(std::string_view json, ExchangeInfo& out);
std::string decode_commission(std::string_view json, CommissionRates& out);
// The balances of GET /api/v3/account (the bare object) or of an account.status response (the
// object under "result"). `update_time_ms`: updateTime, 0 when absent.
std::string decode_account_balances(std::string_view json,
                                    std::vector<AccountBalance>& out,
                                    std::int64_t& update_time_ms);
// GET /api/v3/rateLimit/order: the account's ORDERS windows, each with its limit and count.
std::string decode_order_rate_limits(std::string_view json, std::vector<RateLimitRule>& out);
std::string decode_server_time(std::string_view json, std::int64_t& server_time_ms);
// True when the body is a {"code":..,"msg":..} error envelope.
bool decode_rest_error(std::string_view json, int& code, std::string& msg);
std::string decode_listen_key(std::string_view json, std::string& listen_key);
// The end of an IP ban, epoch ms, from a -1003 message or a 418 body ("Way too many requests;
// IP(1.2.3.4) banned until 1797330123456. Please use the websocket ..."); 0 when it names none.
[[nodiscard]] constexpr std::int64_t banned_until_ms(std::string_view text) noexcept {
  constexpr std::string_view kTag = "banned until ";
  const std::size_t at = text.find(kTag);
  if (at == std::string_view::npos) return 0;
  std::int64_t ms = 0;
  std::size_t digits = 0;
  for (std::size_t i = at + kTag.size(); i < text.size() && text[i] >= '0' && text[i] <= '9';
       ++i, ++digits) {
    if (digits == 15) return 0;  // not an epoch ms
    ms = ms * 10 + (text[i] - '0');
  }
  return digits >= 12 ? ms : 0;
}

}  // namespace fastmm::venues::binance
