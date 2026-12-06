#pragma once
// RiskLimits: the pre-trade limits a session runs with ([risk] in the configuration), and
// RiskHeadroom, what they still admit (RiskEngine::headroom, StrategyContext::risk_headroom).
// Separate from risk.hpp so a message can carry them (core/messages.hpp: ControlLimitsMsg, the
// operator's `limits` command) without pulling in the whole risk engine.
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/time.hpp"

#include <cstdint>
#include <limits>
#include <string_view>
#include <type_traits>

namespace fastmm {

struct RiskLimits {
  Qty max_order_qty{};            // 0 = unlimited
  Notional max_order_notional{};  // 0 = unlimited
  Qty max_position{};             // absolute, predicted (position + same-side open); 0 = unlimited
  std::uint32_t max_open_orders = 0;  // per instrument; 0 = unlimited
  std::int64_t price_collar_bps = 0;  // vs mid; 0 = disabled
  std::int64_t fat_finger_bps = 0;    // vs last trade; 0 = disabled
  Duration stale_md{};                // reject if book older than this; 0 = disabled
  // Portfolio exposure at the last marks, over every instrument; 0 = unlimited. Gross is the sum
  // of |position|, net the signed sum: a hedged pair is small in net and large in gross.
  Notional max_gross_notional{};
  Notional max_net_notional{};
  Notional max_loss{};               // trip when net pnl <= -max_loss; 0 = disabled
  std::uint32_t orders_per_sec = 0;  // token bucket rate; 0 = unlimited
  std::uint32_t burst = 0;           // bucket capacity (defaults to orders_per_sec)
  bool stp = true;                   // self-trade prevention against our own resting orders
  // Feed-lag gate (core/venue_health.hpp): while a venue's market data arrives more than this
  // much later than its baseline, its quotes are pulled and orders that could rest there without
  // reducing the position are refused (FeedLag); 0 = off.
  std::uint32_t max_feed_lag_ms = 0;

  // A limit that reads the portfolio totals ([accounting] converts them).
  [[nodiscard]] constexpr bool reads_totals() const noexcept {
    return max_loss.is_positive() || max_gross_notional.is_positive() ||
           max_net_notional.is_positive();
  }
};
static_assert(std::is_trivially_copyable_v<RiskLimits> && sizeof(RiskLimits) == 96);

// Calls f(key, before, after) for each [risk] key whose value differs between `a` and `b`, in the
// order of the configuration reference, with the values as [risk] writes them: Qty or Notional,
// an integer (stale_md_ms in milliseconds) or a bool.
template <class F>
constexpr void for_each_changed_limit(const RiskLimits& a, const RiskLimits& b, F&& f) {
  const auto cmp = [&f](std::string_view key, auto x, auto y) {
    if (x != y) f(key, x, y);
  };
  cmp("max_order_qty", a.max_order_qty, b.max_order_qty);
  cmp("max_order_notional", a.max_order_notional, b.max_order_notional);
  cmp("max_position", a.max_position, b.max_position);
  cmp("max_open_orders", std::int64_t{a.max_open_orders}, std::int64_t{b.max_open_orders});
  cmp("price_collar_bps", a.price_collar_bps, b.price_collar_bps);
  cmp("fat_finger_bps", a.fat_finger_bps, b.fat_finger_bps);
  cmp("stale_md_ms", a.stale_md.millis(), b.stale_md.millis());
  cmp("max_loss", a.max_loss, b.max_loss);
  cmp("max_gross_notional", a.max_gross_notional, b.max_gross_notional);
  cmp("max_net_notional", a.max_net_notional, b.max_net_notional);
  cmp("orders_per_sec", std::int64_t{a.orders_per_sec}, std::int64_t{b.orders_per_sec});
  cmp("burst", std::int64_t{a.burst}, std::int64_t{b.burst});
  cmp("stp", a.stp, b.stp);
  cmp("max_feed_lag_ms", std::int64_t{a.max_feed_lag_ms}, std::int64_t{b.max_feed_lag_ms});
}

// How much more each limit admits for one instrument now: the largest order (or number of orders)
// that passes that limit's check at this instant, the others aside. What check_new would use next:
// a request of exactly a room passes that check and one lot more is refused. kUnlimited where the
// limit is off. Notionals are in the reporting currency ([accounting]) where the check converts.
struct RiskHeadroom {
  static constexpr std::int64_t kUnlimited = std::numeric_limits<std::int64_t>::max();
  std::int64_t order_tokens = kUnlimited;  // orders the rate limiter admits now (orders_per_sec)
  std::int64_t open_orders = kUnlimited;   // more open orders on the instrument (max_open_orders)
  Qty max_order_qty = Qty::max();          // per order (max_order_qty)
  Notional max_order_notional = Notional::max();  // per order (max_order_notional)
  // Largest buy / sell passing max_position (position plus open orders on that side), rounded
  // down to the lot.
  Qty buy_qty = Qty::max();
  Qty sell_qty = Qty::max();
  // Largest buy / sell of this instrument every limited factor it loads admits ([factors] and
  // [risk.underlying] max_net: the factor's net plus its open orders in the order's direction, over
  // every instrument), the tightest of them, in this instrument's contracts, rounded down to the
  // lot; zero while a loading of the factor is unknown (an inverse contract without a mark).
  Qty underlying_buy_qty = Qty::max();
  Qty underlying_sell_qty = Qty::max();
  // Exposure an order may open: max_gross_notional minus the gross exposure, and per direction
  // the net room of max_net_notional.
  Notional gross_notional = Notional::max();
  Notional net_buy_notional = Notional::max();
  Notional net_sell_notional = Notional::max();
  // The same two caps as the notional of one order on this instrument, in its settlement
  // currency (the engine converts with the rate the check uses): the largest buy / sell notional
  // that passes both. max() when neither cap is on. On the side that reduces the position, the
  // part that closes it (after the open orders on that side, at the book's mid) is added to the
  // gross room, as the caps never refuse it. Only that part while the currency's rate is unknown,
  // where an order that opens exposure is refused (FxRateUnknown).
  Notional exposure_buy_notional = Notional::max();
  Notional exposure_sell_notional = Notional::max();
  // max_loss plus the net PnL it is measured against; the kill switch trips at zero or below.
  Notional loss_budget = Notional::max();
  // Largest buy / sell at the book's mid the account's balance on the venue covers ([risk]
  // check_balance, core/balance_book.hpp), rounded down to the lot; unlimited until the venue
  // reports the balance the side draws on.
  Qty balance_buy_qty = Qty::max();
  Qty balance_sell_qty = Qty::max();
};

}  // namespace fastmm
