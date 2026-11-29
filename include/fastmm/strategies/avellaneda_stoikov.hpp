#pragma once
// Avellaneda-Stoikov (2008) market making (8.6).
//
//   reservation  r = m - q * gamma * sigma^2 * tau
//   half spread  delta = gamma * sigma^2 * tau / 2 + (1 / gamma) * ln(1 + gamma / kappa)
//   quotes       bid = r - delta, ask = r + delta   (rounded to tick, floored at min ticks)
//
// where q is inventory in units of quote_qty, sigma^2 the EWMA variance of mid changes per
// second (price units), tau the time left in the horizon (seconds; 1 for infinite horizon)
// and kappa the order-arrival decay (fixed or estimated as 1 / EWMA|trade - mid|).
//
// DOCUMENTED EXCEPTION to the no-double rule: the formula above is evaluated in double on
// an already-converted mid, then rounded back to the tick grid. This is the only place a
// strategy uses floating point; it never touches Price/Qty arithmetic elsewhere.
#include "fastmm/core/book/book_view.hpp"
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/oms.hpp"
#include "fastmm/core/quote_manager.hpp"
#include "fastmm/strategies/quoting.hpp"
#include "fastmm/strategies/strategy.hpp"

#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

namespace fastmm {

struct AvellanedaStoikovParams {
  FASTMM_PARAMS(AvellanedaStoikovParams)
  FASTMM_PARAM(double, gamma, 0.1, 1e-6, 100.0, "risk aversion")
  FASTMM_PARAM(double, kappa, 1.5, 1e-6, 1e6, "order arrival decay (per price unit)")
  FASTMM_PARAM(bool, estimate_kappa, false, 0, 1, "estimate kappa from trade distances to mid")
  FASTMM_PARAM(double, sigma_window_s, 60.0, 0.1, 86400.0, "EWMA window for mid variance, seconds")
  FASTMM_PARAM(double, horizon_s, 60.0, 0.1, 86400.0, "quoting horizon T, seconds (rolling)")
  FASTMM_PARAM(bool, infinite_horizon, true, 0, 1, "use tau = 1 instead of the rolling horizon")
  FASTMM_PARAM(Qty, quote_qty, 0.01_qty, 0_qty, 1000000000_qty, "quantity per side (base units)")
  FASTMM_PARAM(Qty,
               max_inventory,
               0.1_qty,
               0_qty,
               1000000000_qty,
               "stop quoting the side that would exceed this (0 = no cap)")
  FASTMM_PARAM(int, min_half_spread_ticks, 1, 0, 1000000, "floor for the half spread")
  FASTMM_PARAM(int, requote_threshold_ticks, 1, 0, 1000000, "ignore mid moves smaller than this")
  FASTMM_PARAM(
      double, sigma_init, 0.0, 0.0, 1e12, "initial sigma (price units / sqrt(s)); 0 = 1 tick")
};

class AvellanedaStoikov : public StrategyBase<AvellanedaStoikovParams, ParamScope::PerInstrument> {
 public:
  static constexpr std::string_view name() noexcept { return "avellaneda_stoikov"; }

  struct State {
    double var = 0.0;        // EWMA variance per second (price units^2)
    double mean_dist = 0.0;  // EWMA |trade px - mid| for kappa estimation
    double kappa_est = 0.0;
    Price last_mid{};    // previous mid sample for the variance estimate (every book update)
    Price quoted_mid{};  // mid of the last requote; cleared to force the next one
    Timestamp last_ts{};
    Timestamp start_ts{};
    bool have_var = false;
  };

  template <class Ctx>
  void on_start(Ctx& ctx) noexcept {
    for (auto& s : st_) s = State{};
    start_ = ctx.now();
  }

  template <class Ctx, class Book>
  void on_book(Ctx& ctx, InstrumentId id, const Book& book) noexcept {
    if (!book.is_valid()) {
      ctx.pull_quotes(id);
      return;
    }
    const Instrument& inst = ctx.instrument(id);
    const Price mid = book.mid();
    State& s = st_[id.value];
    const Timestamp now = ctx.now();
    update_variance(s, mid, now, inst);
    if (s.quoted_mid.is_positive() &&
        (mid - s.quoted_mid).abs() < inst.ticks(params(id).requote_threshold_ticks)) {
      return;
    }
    requote(ctx, id, mid, inst, now);
  }

  // Quoting was paused or resumed (control pull, kill switch, reconciliation). Forget the quoted
  // mids, and when quoting is back requote at once, even if the mid has not moved.
  template <class Ctx>
  void on_quoting(Ctx& ctx, bool enabled) noexcept {
    for (const Instrument& inst : ctx.instruments()) {
      st_[inst.id.value].quoted_mid = Price{};
      if (!enabled) continue;
      const auto& book = ctx.book(inst.id);
      if (book.is_valid()) requote(ctx, inst.id, book.mid(), inst, ctx.now());
    }
  }

  // The engine pulls a venue's quotes when a connection drops. Forget the last quoted mid so the
  // next book update requotes even if the mid has not moved, and requote at once when the venue
  // is Live again (otherwise a quiet book could leave the strategy unquoted indefinitely).
  template <class Ctx>
  void on_connection(Ctx& ctx, const ConnectionStateMsg& m) noexcept {
    for (const Instrument& inst : ctx.instruments()) {
      if (inst.venue != m.hdr.venue) continue;
      st_[inst.id.value].quoted_mid = Price{};
      if (m.state == ConnState::Live) on_book(ctx, inst.id, ctx.book(inst.id));
    }
  }

  template <class Ctx>
  void on_trade(Ctx& ctx, InstrumentId id, const TradeMsg& t) noexcept {
    if (!params(id).estimate_kappa) return;
    const auto& book = ctx.book(id);
    if (!book.is_valid()) return;
    State& s = st_[id.value];
    const double d = std::fabs((t.price - book.mid()).to_double());
    const double alpha = 0.05;
    s.mean_dist = s.mean_dist == 0.0 ? d : (1.0 - alpha) * s.mean_dist + alpha * d;
    if (s.mean_dist > 0.0) s.kappa_est = 1.0 / s.mean_dist;  // MLE of an exponential decay
  }

  template <class Ctx>
  void on_fill(Ctx& ctx, const Fill& fill) noexcept {
    // Inventory changed: requote at once (the quoted mid stays the gate for book updates).
    const InstrumentId id = fill.instrument;
    const auto& book = ctx.book(id);
    if (!book.is_valid()) return;
    ctx.set_quotes(
        id, compute_quotes(id, book.mid(), ctx.position(id).qty, ctx.instrument(id), ctx.now()));
  }

  // Deterministic quoting function (exposed for tests).
  [[nodiscard]] DesiredQuotes compute_quotes(InstrumentId id,
                                             Price mid,
                                             Qty position,
                                             const Instrument& inst,
                                             Timestamp now) const noexcept {
    const AvellanedaStoikovParams& p = params(id);
    DesiredQuotes q;
    if (p.quote_qty.is_zero()) return q;
    const State& s = st_[id.value];
    const double m = mid.to_double();
    const double tick = inst.tick.to_double();
    const double sigma2 =
        s.have_var ? s.var : (p.sigma_init > 0.0 ? p.sigma_init * p.sigma_init : tick * tick);
    const double tau = p.infinite_horizon ? 1.0 : horizon_left(now, p.horizon_s);
    const double gamma = p.gamma;
    const double kappa = (p.estimate_kappa && s.kappa_est > 0.0) ? s.kappa_est : p.kappa;
    const double qinv = static_cast<double>(position.raw) / static_cast<double>(p.quote_qty.raw);
    const double r = m - qinv * gamma * sigma2 * tau;
    double delta = gamma * sigma2 * tau / 2.0 + std::log(1.0 + gamma / kappa) / gamma;
    const double min_delta = static_cast<double>(p.min_half_spread_ticks) * tick;
    if (delta < min_delta) delta = min_delta;
    const Qty qty = inst.round_qty(p.quote_qty);
    // A parameter or a variance estimate can make these NaN or out of range; the side whose
    // price does not convert is not quoted.
    const std::optional<Price> bid = Price::from_double_checked(r - delta);
    const std::optional<Price> ask = Price::from_double_checked(r + delta);
    if (bid && inventory_allows(Side::Buy, position, p.quote_qty, p.max_inventory))
      q.bid(inst.round_price(*bid, Side::Buy), qty);
    if (ask && inventory_allows(Side::Sell, position, p.quote_qty, p.max_inventory))
      q.ask(inst.round_price(*ask, Side::Sell), qty);
    q.uncross(inst.tick);
    return q;
  }
  [[nodiscard]] const State& state(InstrumentId id) const noexcept { return st_[id.value]; }

 private:
  template <class Ctx>
  void requote(
      Ctx& ctx, InstrumentId id, Price mid, const Instrument& inst, Timestamp now) noexcept {
    // Remember the mid only if the quotes were taken; while quoting is disabled they are ignored.
    const bool taken = ctx.set_quotes(id, compute_quotes(id, mid, ctx.position(id).qty, inst, now));
    st_[id.value].quoted_mid = taken ? mid : Price{};
  }
  void update_variance(State& s, Price mid, Timestamp now, const Instrument& inst) noexcept {
    if (s.last_ts.valid() && s.last_mid.is_positive() && now > s.last_ts) {
      const double dt = static_cast<double>((now - s.last_ts).ns) / 1e9;
      const double dm = (mid - s.last_mid).to_double();
      const double inst_var = dm * dm / dt;  // variance rate
      const double alpha = 1.0 - std::exp(-dt / params(inst.id).sigma_window_s);
      s.var = s.have_var ? (1.0 - alpha) * s.var + alpha * inst_var : inst_var;
      s.have_var = true;
    }
    s.last_ts = now;
    s.last_mid = mid;
  }
  [[nodiscard]] double horizon_left(Timestamp now, double h) const noexcept {
    const double elapsed = static_cast<double>((now - start_).ns) / 1e9;
    const double left = h - std::fmod(elapsed, h);
    return left < 0.05 * h ? 0.05 * h : left;
  }

  Timestamp start_{};
  FixedArray<State> st_{max_instruments()};
};

static_assert(StrategyLike<AvellanedaStoikov>);
static_assert(verify_strategy<AvellanedaStoikov>());

}  // namespace fastmm
