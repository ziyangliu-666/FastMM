#pragma once
// Binance USDⓈ-M futures REST response decoders (control path, allocating): exchange information,
// position risk, position mode and symbol configuration. Server time, error bodies and listenKeys
// have the same shape as on Spot (binance_rest_decoder.hpp).
//
//   GET /fapi/v1/exchangeInfo      symbols[]{symbol,status,contractType,baseAsset,quoteAsset,
//                                  marginAsset,timeInForce[],filters[]}: PRICE_FILTER.tickSize,
//                                  LOT_SIZE.{stepSize,minQty,maxQty}, MIN_NOTIONAL.notional
//   GET /fapi/v3/positionRisk      [{symbol,positionSide,positionAmt,entryPrice,...}]
//   GET /fapi/v1/positionSide/dual {"dualSidePosition":bool}
//   GET /fapi/v1/openOrders        [{...}] (counted only)
//   GET /fapi/v1/symbolConfig      [{symbol,marginType,isAutoAddMargin,leverage,maxNotionalValue}]
//   GET /fapi/v1/income            [{symbol,incomeType,income,asset,info,time,tranId,tradeId}]
//   GET /fapi/v3/account           totals and assets[] ("Account Information V3")
//   GET /fapi/v1/multiAssetsMargin {"multiAssetsMargin":bool} ("Get Current Multi-Assets Mode")
//   GET /fapi/v1/fundingInfo       [{symbol,adjustedFundingRateCap,adjustedFundingRateFloor,
//                                  fundingIntervalHours,disclaimer,updateTime}]
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/venues/binance/binance_rest_decoder.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace fastmm::venues::binance_usdm {

struct SymbolInfo {
  std::string symbol;
  std::string status;         // "TRADING"
  std::string contract_type;  // "PERPETUAL", "CURRENT_QUARTER", ...
  std::string base_asset;
  std::string quote_asset;
  std::string margin_asset;
  Price tick{};             // PRICE_FILTER.tickSize
  Qty step{};               // LOT_SIZE.stepSize
  Qty min_qty{};            // LOT_SIZE.minQty
  Qty max_qty{};            // LOT_SIZE.maxQty
  Notional min_notional{};  // MIN_NOTIONAL.notional
  bool gtx_allowed = true;  // "GTX" in timeInForce
};

struct ExchangeInfo {
  std::int64_t server_time_ms = 0;
  std::vector<binance::RateLimitRule> rate_limits;
  std::vector<SymbolInfo> symbols;
};

// A perpetual (TradFi ones included) of exchangeInfo, as a session lists it on `venue` (no id);
// false for a symbol of another contract type, or without a tick or step.
[[nodiscard]] inline bool listed_instrument(VenueId venue, const SymbolInfo& f, Instrument& inst) {
  if (!f.tick.is_positive() || !f.step.is_positive() ||
      (f.contract_type != "PERPETUAL" && f.contract_type != "TRADIFI_PERPETUAL") ||
      f.symbol.size() > Symbol::kCapacity)
    return false;
  inst = Instrument{};
  inst.venue = venue;
  inst.asset_class = AssetClass::Perpetual;
  inst.flags = Instrument::kEnabled | Instrument::kReduceOnlySupported;
  static_cast<void>(inst.symbol.assign(f.symbol));
  static_cast<void>(inst.base.assign(f.base_asset));
  static_cast<void>(inst.quote.assign(f.quote_asset));
  inst.tick = f.tick;
  inst.lot = f.step;
  inst.min_qty = f.min_qty.is_positive() ? f.min_qty : f.step;
  inst.max_qty = f.max_qty;
  inst.min_notional = f.min_notional;
  inst.status = binance::trading_status(f.status);
  return true;
}

// Decodes only the symbols in `wanted` (case-insensitive); all of them when `wanted` is empty.
std::string decode_exchange_info(std::string_view json,
                                 ExchangeInfo& out,
                                 std::span<const std::string> wanted = {});

struct PositionRecord {
  std::string symbol;
  std::string position_side;  // "BOTH" in one-way mode
  Qty qty{};                  // positionAmt, signed
  Price entry_price{};
};
std::string decode_position_risk(std::string_view json, std::vector<PositionRecord>& out);

std::string decode_position_mode(std::string_view json, bool& dual_side_position);

// GET /fapi/v1/openOrders: only how many there are.
std::string decode_open_order_count(std::string_view json, std::size_t& count);

struct SymbolConfig {
  std::string symbol;
  std::string margin_type;  // "CROSSED" | "ISOLATED"
  std::int64_t leverage = 0;
};
std::string decode_symbol_config(std::string_view json, std::vector<SymbolConfig>& out);

// GET /fapi/v3/balance: [{asset,balance,availableBalance,...}]
struct BalanceRecord {
  std::string asset;
  Notional balance{};
  Notional available{};
};
std::string decode_balance(std::string_view json, std::vector<BalanceRecord>& out);

// GET /fapi/v3/account: the margin of each asset and of the account. Field names and meaning from
// "Account Information V3" (read 2026-09-30). The totals are USDT only in single-asset mode and
// USD in multi-assets mode, where an asset's availableBalance is the account's (in USD) too.
struct FuturesMargin {
  Notional available{};     // availableBalance
  Notional max_withdraw{};  // maxWithdrawAmount (what can be transferred out)
  Notional initial{};       // initialMargin / totalInitialMargin (positions and open orders)
  Notional wallet{};        // walletBalance / totalWalletBalance
  Notional margin{};        // marginBalance / totalMarginBalance (wallet + unrealised PnL)
  Notional maintenance{};   // maintMargin / totalMaintMargin
};
struct FuturesAssetMargin {
  std::string asset;
  FuturesMargin m;
  std::int64_t update_time_ms = 0;  // updateTime
};
struct FuturesAccount {
  FuturesMargin total;
  std::vector<FuturesAssetMargin> assets;
};
std::string decode_account(std::string_view json, FuturesAccount& out);

std::string decode_multi_assets_mode(std::string_view json, bool& multi_assets);

// GET /fapi/v1/income: one row per income entry ("Get Income History"). tranId is "unique in the
// same incomeType for a user"; income is signed (negative paid).
struct IncomeRecord {
  std::string symbol;
  std::string income_type;  // "FUNDING_FEE"
  Notional income{};
  std::string asset;
  std::int64_t time_ms = 0;
  std::int64_t tran_id = 0;
};
std::string decode_income(std::string_view json, std::vector<IncomeRecord>& out);

// GET /fapi/v1/fundingInfo ("Get Funding Rate Info"): the symbols whose funding rate cap, floor or
// interval was adjusted; every other symbol pays every 8 hours. Public, IP weight 0, sharing a
// 500 per 5 minutes per IP limit with GET /fapi/v1/fundingRate.
struct FundingInfoRecord {
  std::string symbol;
  std::int64_t interval_hours = 0;  // fundingIntervalHours
};
// Only the symbols in `wanted` (case-insensitive); all of them when `wanted` is empty.
std::string decode_funding_info(std::string_view json,
                                std::vector<FundingInfoRecord>& out,
                                std::span<const std::string> wanted = {});

}  // namespace fastmm::venues::binance_usdm
