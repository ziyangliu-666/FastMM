#pragma once
// HedgeExecutor: keeps a strategy's exposure hedged with taker orders, or with post-only orders at
// the hedge's touch (docs/how-to/strategies/hedge-executor.md). A strategy owns one, configures it
// in on_start and forwards its hooks.
//
// Exposure and residual, in base units (linear contracts: quantity * contract multiplier):
//
//   residual = sum of source positions + sum of hedge positions - target
//
// The sources are the instruments whose position is the exposure (a maker's quote instrument);
// the target is what the strategy wants to hold net (0 by default). The hedges are instruments
// that can take the other side, in preference order, each with its own price tolerance.
//
// With a factor (set_factor, core/exposure.hpp) the residual is the factor's net exposure in the
// engine's ledger minus the target, in the factor's units, over every instrument that loads it: a
// beta-weighted book hedged with an index future, an option book's delta hedged with the
// perpetual. A hedge order is the residual over the hedge instrument's own loading on the factor,
// which must be positive; sources are then only what de-risking reduces, each by its loading. The
// same-underlying case is a factor whose loadings are the multipliers.
//
// Sizing comes from positions only, never from a count of fills: a restart, a replayed or
// duplicated fill and an order whose outcome arrives late all end in the same place.
//
// One order in flight at a time, across every hedge instrument and the de-risk orders: the
// residual is one number, and two orders sized from it on two venues would both fill. While an
// order is open on any hedge instrument (a previous session's included, once reconciliation
// adopts it), nothing else goes out; its end sends the next one. No order goes out while a venue
// reconciles (StrategyContext::reconciling): a position may still lack a replayed execution.
//
// A hedge is an IOC limit on the first usable hedge instrument, priced its tolerance through the
// touch, of -residual in its contracts rounded down to the lot and capped at the instrument's
// max_qty (the remainder follows when it ends). None goes out when that rounds under the lot,
// min_qty or min_notional: the remainder waits for more exposure rather than being refused.
//
// The order is then cut to what [risk] admits now (StrategyContext::risk_headroom): max_order_qty,
// max_order_notional at the order's price, and on its side the room of max_position and of
// [risk.underlying] max_net. A hedge larger than one of them goes out in pieces, each after the
// one before it ends, instead of being refused whole every time. When the limits admit nothing the
// instrument's minimums allow (the position room is used up), the order goes out whole: the engine
// refuses it and that is a failure of the instrument, as before. The exposure caps
// (max_gross_notional, max_net_notional) size it the same way, through the room the engine gives
// for one order in the instrument's own currency (RiskHeadroom::exposure_buy_notional).
//
// A hedge instrument is usable when its venue takes orders (its order and user streams are up and
// have reconciled since they came back) and is not killed, its book is valid, not older than
// Config::stale and not held by the feed-lag gate, and it is not benched. The first usable one
// takes the hedge; when its balance or margin cannot cover the order
// (StrategyContext::balance_room), the next usable one that can does. When none can, the hedge is
// held (logged and counted once per episode) until a balance report or a fill changes that.
//
// An instrument held reduce-only (StrategyContext::reduce_only: the venue takes only reducing
// orders for now, an operator, a window) takes the part of a hedge that brings its own position
// towards zero, and the next usable one the rest. It counts for can_hedge() again when the hold
// ends.
//
// Refusals that pass by themselves (passes(): a venue not reconciled, a kill switch, the rate
// limit) say nothing about the instrument: it is left alone for Config::retry while the next usable
// one takes the hedge, and nothing is counted against it.
//
// Failures: a hedge that ends with nothing filled, or that the engine refuses for another reason,
// is a failure of its instrument; the next hedge waits Config::retry. max_failures within
// failure_window bench the instrument for Config::bench while another is not benched; when it is
// the last one, the executor halts (no more hedges) until restart(). A hedge whose outcome the
// venue never reported (the ack-timeout cancel, a reconciliation drop with quantity unaccounted
// for, a generic VenueReject such as a REST timeout) holds every order for Config::uncertain_hold,
// so a fill still on its way is booked before the positions are trusted again.
//
// Bands (Config::band, flat): a residual is hedged once it is worth `band` at the hedge
// instrument's mid, and then until it is worth less than `flat`; inside the band nothing goes out.
//
// Maker mode (Config::maker): the hedge is a post-only limit at the hedge instrument's own touch
// (a buy at its best bid, a sell at its best ask, our own orders left out) for the whole residual.
// It rests while the residual keeps its sign and stays outside `flat`; when the touch on its side
// moves it is cancelled and placed again at the new touch, at most every Config::repeg; with
// Config::resize it is also placed again when its leaves are worth that much more or less than the
// residual. A post-only refusal is not a failure: the next order waits `repeg`. With
// Config::taker_after, an order that has rested that long is cancelled and the rest goes as the
// IOC above. A maker hedge left open by an earlier session (same tag) is adopted. Book tickers do
// not move ctx.book: a strategy that forwards the hedge instruments' tickers (on_book_ticker) has
// the maker hedge priced at the newer of the ticker's touch and the depth book's, and a hedge
// instrument whose ticker is fresh is not stale.
//
// De-risking (Config::derisk_after > 0): when no hedge instrument has taken the residual for that
// long (unusable, balance short or halted), the executor reduces the exposure itself: reduce-only
// IOC orders on a source whose position has the residual's sign, priced derisk_tolerance through
// its touch, each at most derisk_step (base units), one at a time and derisk_interval apart. It
// stops as soon as a hedge instrument can take the residual again, or the residual is gone. The
// strategy must not quote the side a de-risk order crosses: pulling the quotes while can_hedge() is
// false and quoting only the reducing side while held() does that.
//
// The executor has no timer of its own: the strategy calls on_timer from one of its timers (the
// retry, hold and de-risk waits end at the next call after them). Every call is noexcept and
// allocation-free. Linear instruments only: an inverse leg leaves it idle with an error.
#include "fastmm/core/enums.hpp"
#include "fastmm/core/exposure.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/oms.hpp"
#include "fastmm/core/order.hpp"
#include "fastmm/core/risk_limits.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/core/venue_health.hpp"
#include "fastmm/strategies/hooks.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace fastmm {

class HedgeExecutor {
 public:
  static constexpr std::size_t kMaxSources = 4;
  static constexpr std::size_t kMaxHedges = 4;
  static constexpr std::size_t kMaxFailures = 16;
  // A factor's exposure comes from the engine's ledger (StrategyContext::exposure, loading).
  template <class Ctx>
  static constexpr bool reads_factors = requires(const Ctx& c, InstrumentId id, FactorId f) {
    c.exposure(f);
    c.loading(id, f);
  };
  // Maker mode looks its order up and cancels it (StrategyContext::order, cancel).
  template <class Ctx>
  static constexpr bool works_orders = requires(Ctx& c, ClientOrderId id) {
    c.order(id);
    c.cancel(id);
  };

  struct Config {
    std::string_view name = "hedge";     // log prefix
    std::uint32_t tag = 0;               // user_tag of hedge orders
    std::uint32_t derisk_tag = 0;        // user_tag of de-risk orders
    Duration retry = milliseconds(200);  // after a hedge that filled nothing
    int max_failures =
        5;  // within failure_window: bench, or halt on the last one (<= kMaxFailures)
    Duration failure_window = milliseconds(60000);
    Duration uncertain_hold = milliseconds(5000);
    Duration stale{};                      // a hedge book older than this is unusable; 0: never
    Duration bench = milliseconds(60000);  // how long a failing instrument sits out
    Duration derisk_after{};               // 0: never de-risk
    Qty derisk_step{};                     // base units per de-risk order; 0: the whole residual
    Duration derisk_interval = milliseconds(1000);
    Ratio derisk_tolerance{};
    // Bands, quote currency at the hedge instrument's mid: hedge once the residual is worth `band`,
    // then until it is worth less than `flat` (0: any residual; until it rounds under the lot).
    Notional band{};
    Notional flat{};
    // Maker mode: a post-only order at the hedge's own touch instead of an IOC. It follows the
    // touch at most every `repeg`, is placed again when its leaves are `resize` off the residual
    // (0: never), and what it leaves after resting `taker_after` crosses (0: never).
    bool maker = false;
    Duration repeg = milliseconds(100);
    Notional resize{};
    Duration taker_after{};
  };

  struct Stats {
    std::uint64_t hedges_sent = 0;
    std::uint64_t hedge_failures = 0;  // ended with nothing filled, or refused for good
    std::uint64_t hedge_refusals = 0;  // refused by the engine for a reason that passes by itself
    std::uint64_t uncertain_ends = 0;  // ended without the venue saying how
    std::uint64_t halts = 0;
    std::uint64_t hedges_held = 0;  // episodes of a hedge no balance or margin could cover
    std::uint64_t failovers = 0;    // hedging moved to a later instrument in the list
    std::uint64_t benches = 0;      // instruments benched after max_failures
    std::uint64_t derisk_episodes = 0;
    std::uint64_t derisk_orders = 0;
    std::uint64_t maker_moves = 0;    // maker hedges cancelled to follow the touch or re-size
    std::uint64_t maker_crossed = 0;  // maker hedges cancelled at taker_after for an IOC
    std::uint64_t maker_refused = 0;  // maker hedges refused as crossing (post-only)
  };

  // What the last evaluation found.
  enum class State : std::uint8_t {
    Idle,         // not started, or nothing evaluated yet
    Flat,         // the residual is zero
    Waiting,      // the residual rounds under the hedge instrument's minimum
    InFlight,     // a hedge or de-risk order is open
    Reconciling,  // a venue reconciles
    Holding,      // retry backoff or uncertain hold
    Held,         // no usable instrument's balance or margin covers the hedge
    Unavailable,  // no hedge instrument is usable
    Halted,       // every hedge instrument failed max_failures times; restart() clears it
    Inside,       // the residual is inside Config::band
    Resting,      // a maker hedge rests at the touch
  };

  // Why a hedge instrument is not usable now.
  enum class Reason : std::uint8_t {
    Usable,
    Down,
    Killed,
    NoBook,
    Stale,
    Gated,
    Benched,
    Refused,
    ReduceOnly,  // usable, but only for a hedge that reduces its own position
  };

  struct Status {
    State state = State::Idle;
    Qty residual{};
    std::uint8_t active = 0;  // index of the hedge instrument hedges go to
    bool in_flight = false;
    bool held = false;
    bool halted = false;
    bool derisking = false;
    Timestamp hold_until{};  // end of the last retry or uncertain hold
  };

  // ---- setup (on_start) ---------------------------------------------------------------------

  // Forgets the legs and every state but the stats. Call before adding legs in on_start.
  void reset() noexcept {
    n_sources_ = 0;
    n_hedges_ = 0;
    ready_ = false;
    target_ = Qty{};
    factor_ = FactorId{};
    clear_state();
  }
  // Hedge the exposure of factor `f` in the engine's ledger instead of the sources' positions (a
  // context without the ledger keeps the sources). The target is then in the factor's units.
  void set_factor(FactorId f) noexcept { factor_ = f; }
  [[nodiscard]] FactorId factor() const noexcept { return factor_; }
  bool add_source(InstrumentId id) noexcept {
    if (n_sources_ == kMaxSources) return false;
    sources_[n_sources_++] = Leg{id, Ratio{}, 0};
    return true;
  }
  bool add_hedge(InstrumentId id, Ratio tolerance) noexcept {
    if (n_hedges_ == kMaxHedges) return false;
    hedges_[n_hedges_++] = Leg{id, tolerance, 0};
    return true;
  }
  // Checks the legs against the instrument table: each is configured, linear, used once, and there
  // is at least one of each. Logs the reason and stays idle when not.
  template <class Ctx>
  bool start(Ctx& ctx, const Config& cfg) noexcept {
    cfg_ = cfg;
    clear_state();
    ready_ = false;
    if (cfg_.maker && !works_orders<Ctx>) {
      FASTMM_LOG_ERROR("{}: maker mode needs a context that cancels orders; not hedging",
                       cfg_.name);
      return false;
    }
    const bool by_factor = factor_mode(ctx);
    if (factor_.valid() && !by_factor) {
      FASTMM_LOG_ERROR("{}: a factor needs a context with the exposure ledger; not hedging",
                       cfg_.name);
      return false;
    }
    if ((n_sources_ == 0 && !by_factor) || n_hedges_ == 0) {
      FASTMM_LOG_ERROR("{}: needs a source and a hedge instrument; not hedging", cfg_.name);
      return false;
    }
    const auto n = ctx.instruments().size();
    for (std::size_t i = 0; i < n_sources_ + n_hedges_; ++i) {
      const InstrumentId id = leg(i).id;
      if (id.value >= n) {
        FASTMM_LOG_ERROR("{}: instrument {} is not among the {} configured; not hedging",
                         cfg_.name,
                         id.value,
                         n);
        return false;
      }
      const Instrument& inst = ctx.instrument(id);
      if (inst.inverse() || !inst.contract_multiplier.is_positive()) {
        FASTMM_LOG_ERROR("{}: {}:{} is not a linear contract; not hedging",
                         cfg_.name,
                         ctx.venue_name(inst.venue),
                         inst.symbol.view());
        return false;
      }
      for (std::size_t j = 0; j < i; ++j) {
        if (leg(j).id == id) {
          FASTMM_LOG_ERROR("{}: {}:{} is named twice; not hedging",
                           cfg_.name,
                           ctx.venue_name(inst.venue),
                           inst.symbol.view());
          return false;
        }
      }
    }
    for (std::size_t i = 0; i < n_sources_ + n_hedges_; ++i)
      venue_of_[i] = ctx.instrument(leg(i).id).venue;
    if constexpr (reads_factors<Ctx>) {
      if (by_factor) {
        if (!ctx.exposure(factor_).valid) {
          FASTMM_LOG_ERROR(
              "{}: factor {} is not in the ledger; not hedging", cfg_.name, factor_.value);
          return false;
        }
        for (std::size_t i = 0; i < n_hedges_; ++i) {
          if (ctx.loading(hedges_[i].id, factor_).is_positive()) continue;
          const Instrument& inst = ctx.instrument(hedges_[i].id);
          FASTMM_LOG_ERROR("{}: {}:{} does not load factor {} positively; not hedging",
                           cfg_.name,
                           ctx.venue_name(inst.venue),
                           inst.symbol.view(),
                           factor_.value);
          return false;
        }
      }
    }
    ready_ = true;
    return true;
  }
  // Parameters may change while running (on_params); the legs may not.
  void set_config(const Config& cfg) noexcept { cfg_ = cfg; }
  void set_tolerance(std::size_t hedge, Ratio tolerance) noexcept {
    if (hedge < n_hedges_) hedges_[hedge].tolerance = tolerance;
  }
  // The net base position the strategy wants to hold; the residual is measured from it.
  void set_target(Qty base) noexcept { target_ = base; }
  // Clears a halt, the benches and the failure counts; hedging resumes from the positions.
  void restart() noexcept {
    halted_ = false;
    next_ns_ = 0;
    for (std::size_t i = 0; i < kMaxHedges; ++i) {
      failures_[i] = 0;
      bench_until_[i] = 0;
      refused_until_[i] = 0;
      refusal_[i] = RejectReason::None;
    }
  }

  // ---- hooks: forward the strategy's -----------------------------------------------------------

  // A fill of any leg: the residual moved. False for another instrument.
  template <class Ctx>
  bool on_fill(Ctx& ctx, const Fill& fill) noexcept {
    if (!ready_ || !(is_leg(fill.instrument) || loads_factor(ctx, fill.instrument))) return false;
    update(ctx);
    return true;
  }

  // The end of a hedge or de-risk order: counts a failure or holds, then looks again. False for
  // anything else (another instrument, or an update that is not terminal).
  template <class Ctx>
  bool on_order_update(Ctx& ctx, const OmsUpdate& u) noexcept {
    if (!ready_ || !u.terminal) return false;
    const Order& o = u.order;
    const std::int64_t now = ctx.now().ns;
    if (derisk_open_ && o.cl_ord_id == derisk_id_) {
      derisk_open_ = false;
      if (uncertain(u)) hold_uncertain(o, now);
      update(ctx);
      return true;
    }
    const int k = hedge_index(o.instrument);
    if (k < 0) return false;
    if (maker_open_ && o.cl_ord_id == maker_id_) {
      // Our own cancel ends most maker hedges: only a refusal is a failure, and a post-only one
      // only means the touch moved.
      maker_open_ = false;
      maker_cancel_ = false;
      forget_in_ticker(static_cast<std::size_t>(k), o);
      if (o.state == OrderState::Rejected && o.reject_reason == RejectReason::PostOnlyWouldCross) {
        ++stats_.maker_refused;
        next_ns_ = std::max(next_ns_, now + cfg_.repeg.ns);
      } else if (o.state == OrderState::Rejected) {
        rejected(ctx, static_cast<std::size_t>(k), o, now);
      }
    } else if (o.cum_qty.is_zero() &&
               !(cfg_.maker && o.tif == TimeInForce::Gtc && o.state == OrderState::Canceled)) {
      rejected(ctx, static_cast<std::size_t>(k), o, now);
    }
    if (uncertain(u)) hold_uncertain(o, now);
    update(ctx);
    return true;
  }

  // A hedge instrument's book: a new touch to price against.
  template <class Ctx>
  void on_book(Ctx& ctx, InstrumentId id) noexcept {
    if (ready_ && hedge_index(id) >= 0) update(ctx);
  }

  // A hedge instrument's book ticker: its touch, newer than the depth book's until the book
  // updates. False for another instrument.
  template <class Ctx>
  bool on_book_ticker(Ctx& ctx, InstrumentId id, const BookTickerMsg& m) noexcept {
    const int k = ready_ ? hedge_index(id) : -1;
    if (k < 0) return false;
    if (m.bid_px.is_positive() && m.ask_px > m.bid_px)
      ticker_[static_cast<std::size_t>(k)] =
          Ticker{m.bid_px, m.ask_px, m.bid_qty, m.ask_qty, ctx.now().ns};
    update(ctx);
    return true;
  }

  template <class Ctx>
  void on_timer(Ctx& ctx) noexcept {
    update(ctx);
  }

  // Order channels (channel != 0) of the legs' venues. Market data is covered by the books'
  // validity: the engine clears a venue's books when its channel drops, and a book resync is a
  // Resyncing followed by snapshots with no Live. Does not send: the next event does.
  template <class Ctx>
  void on_connection(Ctx&, const ConnectionStateMsg& m) noexcept {
    if (!ready_ || m.channel == 0) return;
    const std::uint32_t bit = 1U << (m.channel & 31U);
    for (std::size_t i = 0; i < n_sources_ + n_hedges_; ++i) {
      Leg& l = leg(i);
      if (venue_of_[i] != m.hdr.venue) continue;
      if (m.state == ConnState::Live) {
        l.down &= ~bit;
      } else {
        l.down |= bit;
      }
    }
  }

  // A balance report of a leg's venue: a held hedge may fit now. False for another venue.
  template <class Ctx>
  bool on_balance(Ctx& ctx, const BalanceMsg& m) noexcept {
    if (!ready_ || !involves(m.hdr.venue)) return false;
    update(ctx);
    return true;
  }

  // Looks at the positions and sends what they call for; the hooks above end here.
  template <class Ctx>
  void update(Ctx& ctx) noexcept {
    if (!ready_) return;
    const std::int64_t now = ctx.now().ns;
    if (cfg_.maker && !maker_open_) adopt(ctx);
    if (maker_open_ && keep_maker(ctx, now)) return;
    if (in_flight(ctx)) {
      state_ = State::InFlight;
      return;
    }
    if (ctx.reconciling()) {
      state_ = State::Reconciling;
      return;
    }
    if (now < next_ns_) {
      state_ = State::Holding;
      return;
    }
    const Qty residual = this->residual(ctx);
    if (halted_) {
      state_ = State::Halted;
      blocked(ctx, residual, now);
      return;
    }
    if (residual.is_zero() || inside_flat(ctx, residual)) {
      state_ = State::Flat;
      split_ = false;
      working_ = false;
      cross_ = false;
      unblock("flat");
      return;
    }
    if (under_minimum(ctx, residual)) {
      state_ = State::Waiting;
      working_ = false;
      cross_ = false;
      unblock("the residual is under the hedge minimum");
      return;
    }
    if (!working_ && cfg_.band.is_positive() && worth(ctx, residual) < cfg_.band) {
      state_ = State::Inside;
      unblock("the residual is inside the band");
      return;
    }
    std::size_t first = n_hedges_;
    for (std::size_t i = 0; i < n_hedges_; ++i) {
      if (why(ctx, i, now, residual) == Reason::Usable) {
        first = i;
        break;
      }
    }
    if (first == n_hedges_) {
      if (!unavailable_) {
        unavailable_ = true;
        const Instrument& h = ctx.instrument(hedges_[0].id);
        FASTMM_LOG_WARN("{}: no hedge instrument can take {} ({}:{} is {})",
                        cfg_.name,
                        residual,
                        ctx.venue_name(h.venue),
                        h.symbol.view(),
                        to_string(why(ctx, 0, now, residual)));
      }
      state_ = State::Unavailable;
      blocked(ctx, residual, now);
      return;
    }
    // The first usable instrument decides the size; a hedge its balance cannot cover goes to the
    // next usable instrument that can take it.
    bool cut = false;
    const std::optional<NewOrderRequest> sized = order_on(ctx, first, residual, &cut);
    if (!sized) {
      state_ = State::Waiting;
      unblock("the residual is under the hedge minimum");
      return;
    }
    NewOrderRequest req = *sized;
    std::size_t k = first;
    if (!covered(ctx, req)) {
      k = n_hedges_;
      for (std::size_t j = first + 1; j < n_hedges_; ++j) {
        if (why(ctx, j, now, residual) != Reason::Usable) continue;
        bool cut_j = false;
        const std::optional<NewOrderRequest> r = order_on(ctx, j, residual, &cut_j);
        if (r && covered(ctx, *r)) {
          req = *r;
          k = j;
          cut = cut_j;
          break;
        }
      }
    }
    if (k == n_hedges_) {
      if (!held_) {
        held_ = true;
        ++stats_.hedges_held;
        FASTMM_LOG_WARN(
            "{}: hedge {} {} @ {} held: no usable hedge venue's balance covers it ({} on {}:{}); "
            "{} unhedged until a balance report or a fill changes that",
            cfg_.name,
            req.side,
            req.qty,
            req.price,
            ctx.balance_room(req.instrument, req.side, req.price),
            ctx.venue_name(ctx.instrument(req.instrument).venue),
            ctx.instrument(req.instrument).symbol.view(),
            residual);
      }
      state_ = State::Held;
      blocked(ctx, residual, now);
      return;
    }
    if (held_) {
      held_ = false;
      FASTMM_LOG_INFO("{}: the hedge venue's balance covers the hedge again", cfg_.name);
    }
    if (k != active_) switch_to(ctx, k, now, residual);
    const auto sent = ctx.send(req);
    if (!sent && passes(sent.error())) {
      refused(ctx, k, sent.error(), now);
      update(ctx);  // the next usable instrument, or none: each is refused once at one `now`
      return;
    }
    unblock("a hedge instrument takes the residual again");
    if (!sent) {
      FASTMM_LOG_WARN("{}: hedge {} {} @ {} refused: {}",
                      cfg_.name,
                      req.side,
                      req.qty,
                      req.price,
                      sent.error());
      failed(ctx, k, now);
      return;
    }
    refusal_[k] = RejectReason::None;
    ++stats_.hedges_sent;
    state_ = State::InFlight;
    working_ = true;  // past the band: hedged until flat
    if (cfg_.maker && !cross_) {
      maker_open_ = true;
      maker_id_ = *sent;
      maker_k_ = k;
      maker_sent_ns_ = now;
      maker_move_ns_ = now;
      state_ = State::Resting;
    }
    cross_ = false;
    if (cut && !split_) {
      split_ = true;
      FASTMM_LOG_INFO(
          "{}: [risk] admits {} {} @ {} of the {} to hedge on {}:{}: it goes out in pieces",
          cfg_.name,
          req.side,
          req.qty,
          req.price,
          residual,
          ctx.venue_name(ctx.instrument(req.instrument).venue),
          ctx.instrument(req.instrument).symbol.view());
    }
  }

  // ---- state -----------------------------------------------------------------------------------

  [[nodiscard]] bool ready() const noexcept { return ready_; }
  [[nodiscard]] bool halted() const noexcept { return halted_; }
  // The last hedge the positions asked for fits no usable instrument's balance.
  [[nodiscard]] bool held() const noexcept { return held_; }
  [[nodiscard]] bool derisking() const noexcept { return derisking_; }
  [[nodiscard]] State state() const noexcept { return state_; }
  [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
  [[nodiscard]] std::size_t hedge_count() const noexcept { return n_hedges_; }
  [[nodiscard]] InstrumentId hedge_id(std::size_t i) const noexcept { return hedges_[i].id; }
  [[nodiscard]] std::size_t active() const noexcept { return active_; }
  [[nodiscard]] Qty target() const noexcept { return target_; }
  [[nodiscard]] bool is_hedge(InstrumentId id) const noexcept { return hedge_index(id) >= 0; }
  [[nodiscard]] bool is_source(InstrumentId id) const noexcept {
    for (std::size_t i = 0; i < n_sources_; ++i) {
      if (sources_[i].id == id) return true;
    }
    return false;
  }
  [[nodiscard]] bool is_leg(InstrumentId id) const noexcept {
    return is_source(id) || is_hedge(id);
  }
  // A venue of any leg.
  [[nodiscard]] bool involves(VenueId v) const noexcept {
    for (std::size_t i = 0; i < n_sources_ + n_hedges_; ++i) {
      if (venue_of_[i] == v) return true;
    }
    return false;
  }

  // Sources plus hedges minus the target, base units; with a factor, its net exposure minus the
  // target, in its units.
  template <class Ctx>
  [[nodiscard]] Qty residual(const Ctx& ctx) const noexcept {
    if constexpr (reads_factors<Ctx>) {
      if (factor_.valid()) return ctx.exposure(factor_).net - target_;
    }
    Qty r = -target_;
    for (std::size_t i = 0; i < n_sources_ + n_hedges_; ++i) {
      const InstrumentId id = leg(i).id;
      r += to_base(ctx.instrument(id), ctx.position(id).qty);
    }
    return r;
  }

  // The residual rounds under the lot or min_qty of every hedge instrument: no hedge order can
  // take it, whichever instrument is usable.
  template <class Ctx>
  [[nodiscard]] bool under_minimum(const Ctx& ctx, Qty residual) const noexcept {
    for (std::size_t i = 0; i < n_hedges_; ++i) {
      const Instrument& inst = ctx.instrument(hedges_[i].id);
      const Qty q = inst.round_qty(to_contracts(inst, in_base(ctx, inst.id, residual.abs())));
      if (q.is_positive() && q >= inst.min_qty) return false;
    }
    return true;
  }

  // Why hedge instrument `i` cannot take a hedge that adds to its position now (Reason::Usable: it
  // can).
  template <class Ctx>
  [[nodiscard]] Reason why(const Ctx& ctx, std::size_t i, std::int64_t now) const noexcept {
    const Reason r = blocker(ctx, i, now);
    return r == Reason::Usable && reduce_only(ctx, hedges_[i].id) ? Reason::ReduceOnly : r;
  }
  // The same for the hedge of `residual`, which an instrument held reduce-only takes when it, or
  // the part of it that closes the instrument's position, is an order that reduces.
  template <class Ctx>
  [[nodiscard]] Reason why(const Ctx& ctx,
                           std::size_t i,
                           std::int64_t now,
                           Qty residual) const noexcept {
    const Reason r = blocker(ctx, i, now);
    if (r != Reason::Usable || !reduce_only(ctx, hedges_[i].id)) return r;
    bool cut = false;
    return order_on(ctx, i, residual, &cut) ? Reason::Usable : Reason::ReduceOnly;
  }

  // Some hedge instrument can take a hedge that adds to its position now, and hedging is not
  // halted. A quoting strategy pulls its quotes while this is false: a fill could not be hedged,
  // and a de-risk order may be working. An instrument waiting Config::retry after a refusal still
  // counts, as one waiting after a failure does: quotes do not come off and go back at every rate
  // limit.
  template <class Ctx>
  [[nodiscard]] bool can_hedge(const Ctx& ctx) const noexcept {
    if (!ready_ || halted_) return false;
    const std::int64_t now = ctx.now().ns;
    for (std::size_t i = 0; i < n_hedges_; ++i) {
      const Reason r = why(ctx, i, now);
      if (r == Reason::Usable || r == Reason::Refused) return true;
    }
    return false;
  }

  template <class Ctx>
  [[nodiscard]] Status status(const Ctx& ctx) const noexcept {
    Status s;
    s.state = state_;
    s.residual = residual(ctx);
    s.active = static_cast<std::uint8_t>(active_);
    s.in_flight = in_flight(ctx);
    s.held = held_;
    s.halted = halted_;
    s.derisking = derisking_;
    s.hold_until = Timestamp{next_ns_};
    return s;
  }

  // ---- pure functions --------------------------------------------------------------------------

  // Contracts to base units and back (linear: qty * multiplier).
  [[nodiscard]] static constexpr Qty to_base(const Instrument& inst, Qty contracts) noexcept {
    return Qty::from_raw(mul_raw(contracts, inst.contract_multiplier));
  }
  [[nodiscard]] static constexpr Qty to_contracts(const Instrument& inst, Qty base) noexcept {
    if (!inst.contract_multiplier.is_positive()) return Qty{};
    return Qty::from_raw(detail::mul_div(base.raw, kFixedScale, inst.contract_multiplier.raw));
  }

  // The order on `inst` that brings `residual` (base units) back towards zero: an IOC of
  // -residual in contracts, rounded down to the lot and capped at max_qty, priced `tolerance`
  // through the touch and rounded towards it. None when it rounds under the lot or min_qty, its
  // notional is under min_notional, or the touch it needs is empty: a hedge the venue (or the risk
  // check) must refuse would only count as a failure.
  [[nodiscard]] static std::optional<NewOrderRequest> hedge_order(const Instrument& inst,
                                                                  Qty residual,
                                                                  Price best_bid,
                                                                  Price best_ask,
                                                                  Ratio tolerance,
                                                                  std::uint32_t tag) noexcept {
    if (residual.is_zero()) return std::nullopt;
    const Side side = residual.is_negative() ? Side::Buy : Side::Sell;
    Qty qty = inst.round_qty(to_contracts(inst, residual.abs()));
    if (inst.max_qty.is_positive() && qty > inst.max_qty) qty = inst.round_qty(inst.max_qty);
    if (!qty.is_positive() || qty < inst.min_qty) return std::nullopt;
    Price px;
    if (side == Side::Buy) {
      if (!best_ask.is_positive()) return std::nullopt;
      px = inst.round_price(best_ask + best_ask * tolerance, Side::Buy);
    } else {
      if (!best_bid.is_positive()) return std::nullopt;
      px = inst.round_price(best_bid - best_bid * tolerance, Side::Sell);
    }
    if (!px.is_positive()) return std::nullopt;
    if (inst.min_notional.is_positive() && inst.notional(px, qty) < inst.min_notional)
      return std::nullopt;
    return NewOrderRequest::limit(inst.id, side, px, qty).ioc().tag(tag);
  }

  // The maker hedge of `residual` on `inst`: a post-only limit of -residual in contracts, rounded
  // down to the lot and capped at max_qty, at the touch of its own side (`bid` for a buy, `ask` for
  // a sell). None under the lot, min_qty or min_notional, or without that touch.
  [[nodiscard]] static std::optional<NewOrderRequest> maker_order(
      const Instrument& inst, Qty residual, Price bid, Price ask, std::uint32_t tag) noexcept {
    if (residual.is_zero()) return std::nullopt;
    const Side side = residual.is_negative() ? Side::Buy : Side::Sell;
    Qty qty = inst.round_qty(to_contracts(inst, residual.abs()));
    if (inst.max_qty.is_positive() && qty > inst.max_qty) qty = inst.round_qty(inst.max_qty);
    if (!qty.is_positive() || qty < inst.min_qty) return std::nullopt;
    const Price px = side == Side::Buy ? bid : ask;
    if (!px.is_positive()) return std::nullopt;
    if (inst.min_notional.is_positive() && inst.notional(px, qty) < inst.min_notional)
      return std::nullopt;
    return NewOrderRequest::limit(inst.id, side, px, qty).post_only().tag(tag);
  }

  // The largest quantity of `inst` whose notional at `price` is at most `cap`, rounded down to the
  // lot (zero when not even one lot fits, or `price` is not positive).
  [[nodiscard]] static constexpr Qty qty_within(const Instrument& inst,
                                                Price price,
                                                Notional cap) noexcept {
    const Notional one = inst.notional(price, Qty::from_int(1));
    if (!one.is_positive() || !cap.is_positive()) return Qty{};
    Qty q = inst.round_qty(Qty::from_raw(detail::mul_div(cap.raw, kFixedScale, one.raw)));
    // The notional rounds at each step: never over the cap.
    while (q.is_positive() && inst.notional(price, q) > cap) q = q - inst.lot;
    return q;
  }

  // The largest order of `side` on `inst` at `price` that [risk] admits now: max_order_qty,
  // max_order_notional at that price, that side's room of max_position and of [risk.underlying]
  // max_net, and what max_gross_notional and max_net_notional leave for it at that price.
  // Qty::max() when none of them is set.
  [[nodiscard]] static constexpr Qty risk_room(const RiskHeadroom& h,
                                               const Instrument& inst,
                                               Side side,
                                               Price price) noexcept {
    Qty room = h.max_order_qty;
    room = std::min(room, side == Side::Buy ? h.buy_qty : h.sell_qty);
    room = std::min(room, side == Side::Buy ? h.underlying_buy_qty : h.underlying_sell_qty);
    Notional notional = h.max_order_notional;
    notional =
        std::min(notional, side == Side::Buy ? h.exposure_buy_notional : h.exposure_sell_notional);
    if (notional != Notional::max()) room = std::min(room, qty_within(inst, price, notional));
    return room;
  }

  // Cuts `r` to risk_room() when that is less and still an order the instrument takes (the lot,
  // min_qty, min_notional). True when it was cut. An order the limits leave no such room for
  // stays whole: the engine's refusal is then what the caller counts.
  [[nodiscard]] static constexpr bool fit_risk(const RiskHeadroom& h,
                                               const Instrument& inst,
                                               NewOrderRequest& r) noexcept {
    const Qty room = risk_room(h, inst, r.side, r.price);
    if (room >= r.qty) return false;
    const Qty q = inst.round_qty(room);
    if (!q.is_positive() || q < inst.min_qty) return false;
    if (inst.min_notional.is_positive() && inst.notional(r.price, q) < inst.min_notional)
      return false;
    r.qty = q;
    return true;
  }

  // A terminal update whose outcome the venue did not report: the ack timeout cancelled an order
  // the venue never acknowledged, reconciliation found it gone with quantity unaccounted for, or a
  // connector turned a request whose outcome it does not know into a generic reject.
  [[nodiscard]] static bool uncertain(const OmsUpdate& u) noexcept {
    const Order& o = u.order;
    return u.unresolved_qty.is_positive() ||
           (o.state == OrderState::Canceled && o.venue_order_id.empty() && o.cum_qty.is_zero()) ||
           (o.state == OrderState::Rejected && o.reject_reason == RejectReason::VenueReject);
  }

  // An engine refusal that ends without anything changing about the order or the instrument.
  [[nodiscard]] static constexpr bool passes(RejectReason r) noexcept {
    switch (r) {
      case RejectReason::KillSwitch:
      case RejectReason::VenueKilled:
      case RejectReason::StaleMarketData:
      case RejectReason::RateLimit:
      case RejectReason::FeedLag:
      case RejectReason::PricedOut:
      case RejectReason::NotReconciled:
      case RejectReason::HomeUnavailable:
      case RejectReason::ReduceOnly:
        return true;
      default:
        return false;
    }
  }

  [[nodiscard]] static constexpr std::string_view to_string(Reason r) noexcept {
    switch (r) {
      case Reason::Usable:
        return "usable";
      case Reason::Down:
        return "down";
      case Reason::Killed:
        return "killed";
      case Reason::NoBook:
        return "without a book";
      case Reason::Stale:
        return "stale";
      case Reason::Gated:
        return "held by the feed-lag gate";
      case Reason::Benched:
        return "benched";
      case Reason::Refused:
        return "refused for now";
      case Reason::ReduceOnly:
        return "reduce-only";
    }
    return "?";
  }
  [[nodiscard]] static constexpr std::string_view to_string(State s) noexcept {
    switch (s) {
      case State::Idle:
        return "idle";
      case State::Flat:
        return "flat";
      case State::Waiting:
        return "waiting";
      case State::InFlight:
        return "in flight";
      case State::Reconciling:
        return "reconciling";
      case State::Holding:
        return "holding";
      case State::Held:
        return "held";
      case State::Unavailable:
        return "unavailable";
      case State::Halted:
        return "halted";
      case State::Inside:
        return "inside the band";
      case State::Resting:
        return "resting";
    }
    return "?";
  }

 private:
  struct Ticker {
    Price bid{};
    Price ask{};
    Qty bid_qty{};
    Qty ask_qty{};
    std::int64_t ns = 0;  // when it arrived (engine time); 0: none
  };
  struct Leg {
    InstrumentId id{};
    Ratio tolerance{};
    std::uint32_t down = 0;  // bit per order channel of the venue that is not Live
  };

  [[nodiscard]] Leg& leg(std::size_t i) noexcept {
    return i < n_sources_ ? sources_[i] : hedges_[i - n_sources_];
  }
  [[nodiscard]] const Leg& leg(std::size_t i) const noexcept {
    return i < n_sources_ ? sources_[i] : hedges_[i - n_sources_];
  }
  [[nodiscard]] int hedge_index(InstrumentId id) const noexcept {
    for (std::size_t i = 0; i < n_hedges_; ++i) {
      if (hedges_[i].id == id) return static_cast<int>(i);
    }
    return -1;
  }

  void clear_state() noexcept {
    for (std::size_t i = 0; i < kMaxSources + kMaxHedges; ++i) venue_of_[i] = VenueId{};
    for (Leg& l : sources_) l.down = 0;
    for (Leg& l : hedges_) l.down = 0;
    next_ns_ = 0;
    for (std::size_t i = 0; i < kMaxHedges; ++i) {
      failures_[i] = 0;
      bench_until_[i] = 0;
      refused_until_[i] = 0;
      refusal_[i] = RejectReason::None;
    }
    active_ = 0;
    halted_ = false;
    held_ = false;
    unavailable_ = false;
    state_ = State::Idle;
    blocked_ = false;
    blocked_ns_ = 0;
    derisking_ = false;
    derisk_open_ = false;
    derisk_id_ = ClientOrderId{};
    next_derisk_ns_ = 0;
    derisk_stuck_ = false;
    split_ = false;
    working_ = false;
    maker_open_ = false;
    maker_cancel_ = false;
    cross_ = false;
    maker_id_ = ClientOrderId{};
    maker_k_ = 0;
    maker_sent_ns_ = 0;
    maker_move_ns_ = 0;
    ticker_ = {};
  }

  // What keeps hedge instrument `i` from any hedge now, one that reduces its position included.
  template <class Ctx>
  [[nodiscard]] Reason blocker(const Ctx& ctx, std::size_t i, std::int64_t now) const noexcept {
    const Leg& h = hedges_[i];
    const VenueId v = venue_of_[n_sources_ + i];
    if (h.down != 0) return Reason::Down;
    if (ctx.venue_killed(v)) return Reason::Killed;
    if (!takes_orders(ctx, v)) return Reason::Down;
    if (now < bench_until_[i]) return Reason::Benched;
    const auto& b = ctx.book(h.id);
    if (!b.is_valid()) return Reason::NoBook;
    if (cfg_.stale.ns > 0) {
      const Timestamp t = b.last_update();
      const std::int64_t last = std::max(t.valid() ? t.ns : 0, ticker_[i].ns);
      if (last > 0 && now - last > cfg_.stale.ns) return Reason::Stale;
    }
    if (ctx.venue_health(v).gated) return Reason::Gated;
    if (now < refused_until_[i]) return Reason::Refused;
    return Reason::Usable;
  }

  // A reduce-only hold on `id`, whoever holds it. A context without the engine (a test double)
  // has none.
  template <class Ctx>
  [[nodiscard]] static bool reduce_only(const Ctx& ctx, InstrumentId id) noexcept {
    if constexpr (requires { ctx.reduce_only(id); }) {
      return ctx.reduce_only(id);
    } else {
      return false;
    }
  }
  // `residual` (base units of `id`), or under a reduce-only hold the part of it whose hedge closes
  // the instrument's own position: zero when the hedge would add to it.
  template <class Ctx>
  [[nodiscard]] static Qty reducible(const Ctx& ctx, InstrumentId id, Qty residual) noexcept {
    if (!reduce_only(ctx, id)) return residual;
    const Qty pos = to_base(ctx.instrument(id), ctx.position(id).qty);
    if (pos.is_zero() || pos.is_negative() != residual.is_negative()) return Qty{};
    return pos.abs() < residual.abs() ? pos : residual;
  }

  // The engine sends orders to `v` now, or to a member of the pool it is the primary of. A context
  // without the engine (a test double) has only on_connection to go by.
  template <class Ctx>
  [[nodiscard]] static bool takes_orders(const Ctx& ctx, VenueId v) noexcept {
    if constexpr (requires { ctx.pool(v); }) {
      for (const VenueId m : ctx.pool(v)) {
        if (ctx.account_usable(m)) return true;
      }
      return false;
    } else {
      return true;
    }
  }

  // What [risk] admits on `id` now. A context without the risk engine (a test double) has no
  // limit.
  template <class Ctx>
  [[nodiscard]] static RiskHeadroom headroom(const Ctx& ctx, InstrumentId id) noexcept {
    if constexpr (requires { ctx.risk_headroom(id); }) {
      return ctx.risk_headroom(id);
    } else {
      return RiskHeadroom{};
    }
  }

  // The hedge of `residual` on hedge instrument `i`, priced from its book and cut to what a
  // reduce-only hold and [risk] admit (`cut` says whether [risk] did).
  template <class Ctx>
  [[nodiscard]] std::optional<NewOrderRequest> order_on(const Ctx& ctx,
                                                        std::size_t i,
                                                        Qty residual,
                                                        bool* cut) const noexcept {
    const Leg& h = hedges_[i];
    const auto& b = ctx.book(h.id);
    const Instrument& inst = ctx.instrument(h.id);
    residual = reducible(ctx, h.id, in_base(ctx, h.id, residual));
    std::optional<NewOrderRequest> r =
        cfg_.maker && !cross_
            ? maker_order(inst,
                          residual,
                          touch(ctx, h.id, Side::Buy),
                          touch(ctx, h.id, Side::Sell),
                          cfg_.tag)
            : hedge_order(
                  inst, residual, b.best_bid().price, b.best_ask().price, h.tolerance, cfg_.tag);
    if (r) *cut = fit_risk(headroom(ctx, h.id), inst, *r);
    return r;
  }

  // The best price of one side of hedge instrument `id`: its last forwarded ticker's when that is
  // newer than the depth book, unless all it shows there is our maker hedge; else the depth book's
  // without our own orders where the context can tell them (StrategyContext::best_ex_self).
  template <class Ctx>
  [[nodiscard]] Price touch(const Ctx& ctx, InstrumentId id, Side side) const noexcept {
    const auto& b = ctx.book(id);
    const int k = hedge_index(id);
    if (k >= 0) {
      const Ticker& t = ticker_[static_cast<std::size_t>(k)];
      const Timestamp u = b.last_update();
      if (t.ns > 0 && (!u.valid() || t.ns >= u.ns)) {
        const Price px = side == Side::Buy ? t.bid : t.ask;
        const Qty shown = side == Side::Buy ? t.bid_qty : t.ask_qty;
        Qty ours{};
        if constexpr (works_orders<Ctx>) {
          if (maker_open_) {
            const Order* o = ctx.order(maker_id_);
            if (o != nullptr && o->instrument == id && o->side == side && o->price == px)
              ours = o->leaves_qty();
          }
        }
        if (px.is_positive() && (!ours.is_positive() || shown > ours)) return px;
      }
    }
    if constexpr (requires { ctx.best_ex_self(id, side); }) {
      return ctx.best_ex_self(id, side).price;
    } else {
      return side == Side::Buy ? b.best_bid().price : b.best_ask().price;
    }
  }

  // The maker hedge `o` ended: the ticker no longer shows it. A side it was all of is left to the
  // depth book until the next ticker.
  void forget_in_ticker(std::size_t k, const Order& o) noexcept {
    Ticker& t = ticker_[k];
    Price& px = o.side == Side::Buy ? t.bid : t.ask;
    Qty& shown = o.side == Side::Buy ? t.bid_qty : t.ask_qty;
    if (t.ns == 0 || px != o.price) return;
    shown = shown - o.leaves_qty();
    if (!shown.is_positive()) px = Price{};
  }

  // What `residual` is worth at the mid of the hedge instrument hedges go to; Notional::max() while
  // its book is not valid, so no band holds a hedge back.
  template <class Ctx>
  [[nodiscard]] Notional worth(const Ctx& ctx, Qty residual) const noexcept {
    const InstrumentId id = hedges_[active_].id;
    const auto& b = ctx.book(id);
    if (!b.is_valid()) return Notional::max();
    const Instrument& inst = ctx.instrument(id);
    return inst.notional(b.mid(), to_contracts(inst, in_base(ctx, id, residual.abs())));
  }
  // The residual is within Config::flat.
  template <class Ctx>
  [[nodiscard]] bool inside_flat(const Ctx& ctx, Qty residual) const noexcept {
    return cfg_.flat.is_positive() && worth(ctx, residual) < cfg_.flat;
  }

  // A maker hedge is open: keeps it, or cancels it to follow the touch, re-size, cross or stop.
  // True while it stays open (resting, pending, or its cancel out); false once it has ended.
  template <class Ctx>
  bool keep_maker(Ctx& ctx, std::int64_t now) noexcept {
    if constexpr (!works_orders<Ctx>) {
      maker_open_ = false;
      return false;
    } else {
      return keep_maker_on(ctx, now);
    }
  }
  template <class Ctx>
  bool keep_maker_on(Ctx& ctx, std::int64_t now) noexcept {
    const Order* o = ctx.order(maker_id_);
    if (o == nullptr) {
      maker_open_ = false;
      maker_cancel_ = false;
      return false;
    }
    state_ = State::InFlight;
    if (maker_cancel_ || is_pending(o->state)) return true;
    const Qty residual = this->residual(ctx);
    const InstrumentId id = o->instrument;
    const Instrument& inst = ctx.instrument(id);
    const Side want = residual.is_negative() ? Side::Buy : Side::Sell;
    const bool stop = residual.is_zero() || inside_flat(ctx, residual) ||
                      under_minimum(ctx, residual) || ctx.reconciling() || halted_ ||
                      why(ctx, maker_k_, now, residual) != Reason::Usable;
    bool move = false;
    bool crosses = false;
    if (!stop && want == o->side) {
      if (cfg_.taker_after.ns > 0 && now - maker_sent_ns_ >= cfg_.taker_after.ns) {
        crosses = true;
      } else if (now - maker_move_ns_ >= cfg_.repeg.ns) {
        const Price px = touch(ctx, id, want);
        if (px.is_positive() && px != o->price) move = true;
        if (cfg_.resize.is_positive()) {
          const Qty need = inst.round_qty(
              to_contracts(inst, reducible(ctx, id, in_base(ctx, id, residual)).abs()));
          const Qty off = (o->leaves_qty() - need).abs();
          if (inst.notional(o->price, off) > cfg_.resize) move = true;
        }
      }
      if (!move && !crosses) {
        state_ = State::Resting;
        return true;
      }
    }
    if (stop) working_ = false;
    if (ctx.cancel(maker_id_)) {
      maker_cancel_ = true;
      maker_move_ns_ = now;
      cross_ = crosses;
      if (crosses) ++stats_.maker_crossed;
      if (move) ++stats_.maker_moves;
    }
    return true;
  }

  // A maker hedge an earlier session left open (an open order with our tag on a hedge
  // instrument) is taken over as the one resting.
  template <class Ctx>
  void adopt(const Ctx& ctx) noexcept {
    if constexpr (requires { ctx.oms(); }) {
      ctx.oms().for_each_open_order([&](Handle<Order>, const Order& o) {
        if (maker_open_ || o.user_tag != cfg_.tag || hedge_index(o.instrument) < 0) return;
        maker_open_ = true;
        maker_cancel_ = false;
        maker_id_ = o.cl_ord_id;
        maker_k_ = static_cast<std::size_t>(hedge_index(o.instrument));
        maker_sent_ns_ = ctx.now().ns;
        maker_move_ns_ = 0;
      });
    }
  }
  // The venue's balance or margin covers `r` (StrategyContext::balance_room).
  template <class Ctx>
  [[nodiscard]] static bool covered(const Ctx& ctx, const NewOrderRequest& r) noexcept {
    return ctx.balance_room(r.instrument, r.side, r.price) >= r.qty;
  }

  template <class Ctx>
  [[nodiscard]] bool in_flight(const Ctx& ctx) const noexcept {
    if (derisk_open_) return true;
    for (std::size_t i = 0; i < n_hedges_; ++i) {
      const InstrumentId id = hedges_[i].id;
      if (ctx.open_qty(id, Side::Buy).is_positive() || ctx.open_qty(id, Side::Sell).is_positive())
        return true;
    }
    return false;
  }

  void hold_uncertain(const Order& o, std::int64_t now) noexcept {
    ++stats_.uncertain_ends;
    const std::int64_t until = now + cfg_.uncertain_hold.ns;
    if (until > next_ns_) next_ns_ = until;
    FASTMM_LOG_WARN(
        "{}: order {} ended without the venue saying how; next order in {} ms at the earliest",
        cfg_.name,
        encode_cl_ord_id(o.cl_ord_id),
        cfg_.uncertain_hold.millis());
  }

  template <class Ctx>
  void switch_to(const Ctx& ctx, std::size_t k, std::int64_t now, Qty residual) noexcept {
    const std::size_t from = active_;
    active_ = k;
    const InstrumentId a = hedges_[from].id;
    const InstrumentId b = hedges_[k].id;
    if (k > from) {
      ++stats_.failovers;
      const Reason r = why(ctx, from, now, residual);
      FASTMM_LOG_WARN("{}: hedging moves from {}:{} to {}:{}: the first is {}",
                      cfg_.name,
                      ctx.venue_name(ctx.instrument(a).venue),
                      ctx.instrument(a).symbol.view(),
                      ctx.venue_name(ctx.instrument(b).venue),
                      ctx.instrument(b).symbol.view(),
                      r == Reason::Usable ? std::string_view{"short of balance"} : to_string(r));
    } else {
      FASTMM_LOG_WARN("{}: hedging back on {}:{} from {}:{}",
                      cfg_.name,
                      ctx.venue_name(ctx.instrument(b).venue),
                      ctx.instrument(b).symbol.view(),
                      ctx.venue_name(ctx.instrument(a).venue),
                      ctx.instrument(a).symbol.view());
    }
  }

  // Hedge instrument `k` refused an order for a reason that passes: it waits Config::retry. Logged
  // once per reason until a hedge goes out on it.
  template <class Ctx>
  void refused(const Ctx& ctx, std::size_t k, RejectReason r, std::int64_t now) noexcept {
    ++stats_.hedge_refusals;
    refused_until_[k] = now + std::max<std::int64_t>(cfg_.retry.ns, 1);
    if (refusal_[k] == r) return;
    refusal_[k] = r;
    const Instrument& inst = ctx.instrument(hedges_[k].id);
    FASTMM_LOG_WARN("{}: hedges on {}:{} are refused for now: {}; asked again every {} ms",
                    cfg_.name,
                    ctx.venue_name(inst.venue),
                    inst.symbol.view(),
                    r,
                    cfg_.retry.millis());
  }

  // Hedge `o` on instrument `k` ended with nothing filled. The venue refusing it because it takes
  // only reducing orders for now (the refusal that starts the hold) says nothing against the
  // instrument; a refusal of an order already marked reduce-only does.
  template <class Ctx>
  void rejected(Ctx& ctx, std::size_t k, const Order& o, std::int64_t now) noexcept {
    if (o.state == OrderState::Rejected && o.reject_reason == RejectReason::ReduceOnly &&
        !o.has(Order::kReduceOnly)) {
      refused(ctx, k, RejectReason::ReduceOnly, now);
    } else {
      failed(ctx, k, now);
    }
  }

  template <class Ctx>
  void failed(Ctx& ctx, std::size_t k, std::int64_t now) noexcept {
    ++stats_.hedge_failures;
    next_ns_ = now + cfg_.retry.ns;
    const auto n =
        static_cast<std::size_t>(std::clamp(cfg_.max_failures, 1, static_cast<int>(kMaxFailures)));
    std::size_t& count = failures_[k];
    fail_ns_[k][count % kMaxFailures] = now;
    ++count;
    if (halted_ || count < n) return;
    const std::int64_t oldest = fail_ns_[k][(count - n) % kMaxFailures];
    if (now - oldest > cfg_.failure_window.ns) return;
    bool other = false;
    for (std::size_t i = 0; i < n_hedges_; ++i) {
      if (i != k && now >= bench_until_[i]) other = true;
    }
    const Instrument& inst = ctx.instrument(hedges_[k].id);
    const std::string_view venue = ctx.venue_name(inst.venue);
    const std::string_view sym = inst.symbol.view();
    if (other) {
      bench_until_[k] = now + cfg_.bench.ns;
      count = 0;
      ++stats_.benches;
      FASTMM_LOG_WARN("{}: {} hedges on {}:{} filled nothing within {} ms: it sits out {} ms",
                      cfg_.name,
                      n,
                      venue,
                      sym,
                      cfg_.failure_window.millis(),
                      cfg_.bench.millis());
      return;
    }
    halted_ = true;
    ++stats_.halts;
    FASTMM_LOG_ERROR(
        "{}: {} hedges on {}:{} filled nothing within {} ms: hedging stopped with {} unhedged; "
        "restart to resume",
        cfg_.name,
        n,
        venue,
        sym,
        cfg_.failure_window.millis(),
        residual(ctx));
  }

  // ---- de-risking ----------------------------------------------------------------------------

  // No hedge instrument took the residual: after derisk_after, reduce a source instead.
  template <class Ctx>
  void blocked(Ctx& ctx, Qty residual, std::int64_t now) noexcept {
    if (cfg_.derisk_after.ns <= 0 || residual.is_zero()) return;
    if (!blocked_) {
      blocked_ = true;
      blocked_ns_ = now;
    }
    if (now - blocked_ns_ < cfg_.derisk_after.ns) return;
    if (!derisking_) {
      derisking_ = true;
      derisk_stuck_ = false;
      ++stats_.derisk_episodes;
      FASTMM_LOG_WARN(
          "{}: no hedge instrument has taken {} for {} ms: de-risking the sources in steps of at "
          "most {}",
          cfg_.name,
          residual,
          cfg_.derisk_after.millis(),
          cfg_.derisk_step);
    }
    if (now < next_derisk_ns_) return;
    derisk_step(ctx, residual, now);
  }

  // A hedge instrument takes the residual, or there is none to take.
  void unblock(std::string_view why) noexcept {
    unavailable_ = false;
    blocked_ = false;
    if (!derisking_) return;
    derisking_ = false;
    FASTMM_LOG_WARN("{}: de-risking ends: {}", cfg_.name, why);
  }

  template <class Ctx>
  void derisk_step(Ctx& ctx, Qty residual, std::int64_t now) noexcept {
    const Side side = residual.is_positive() ? Side::Sell : Side::Buy;
    for (std::size_t i = 0; i < n_sources_; ++i) {
      const Leg& s = sources_[i];
      const Instrument& inst = ctx.instrument(s.id);
      // In the residual's units: base units, or the factor's (a source that does not load the
      // factor positively is left alone).
      const Qty pos = factor_units(ctx, s.id, ctx.position(s.id).qty);
      // Only a position on the residual's side is reduced.
      if (pos.is_zero() || pos.is_negative() != residual.is_negative()) continue;
      if (s.down != 0 || ctx.venue_killed(inst.venue) || !takes_orders(ctx, inst.venue)) continue;
      const auto& b = ctx.book(s.id);
      if (!b.is_valid()) continue;
      Qty base = residual.abs();
      if (pos.abs() < base) base = pos.abs();
      if (cfg_.derisk_step.is_positive() && cfg_.derisk_step < base) base = cfg_.derisk_step;
      std::optional<NewOrderRequest> r =
          hedge_order(inst,
                      in_base(ctx, s.id, side == Side::Sell ? base : -base),
                      b.best_bid().price,
                      b.best_ask().price,
                      cfg_.derisk_tolerance,
                      cfg_.derisk_tag);
      // A reduce-only derivative order passes the engine's balance check; spot sells need base.
      if (!r) continue;
      if (!inst.is_derivative() && ctx.balance_room(s.id, r->side, r->price) < r->qty) continue;
      NewOrderRequest req = *r;
      req.reduce_only = true;
      static_cast<void>(fit_risk(headroom(ctx, s.id), inst, req));
      next_derisk_ns_ = now + cfg_.derisk_interval.ns;
      const auto sent = ctx.send(req);
      if (!sent) {
        FASTMM_LOG_WARN("{}: de-risk {}:{} {} {} @ {} refused: {}",
                        cfg_.name,
                        ctx.venue_name(inst.venue),
                        inst.symbol.view(),
                        req.side,
                        req.qty,
                        req.price,
                        sent.error());
        return;
      }
      derisk_open_ = true;
      derisk_id_ = *sent;
      derisk_stuck_ = false;
      ++stats_.derisk_orders;
      return;
    }
    if (!derisk_stuck_) {
      derisk_stuck_ = true;
      FASTMM_LOG_WARN("{}: no source can take a de-risk order for {} now", cfg_.name, residual);
    }
  }

  // Hedging a factor of the engine's ledger (set_factor, and a context that has it).
  template <class Ctx>
  [[nodiscard]] bool factor_mode(const Ctx&) const noexcept {
    if constexpr (reads_factors<Ctx>) {
      return factor_.valid();
    } else {
      return false;
    }
  }
  template <class Ctx>
  [[nodiscard]] bool loads_factor(const Ctx& ctx, InstrumentId id) const noexcept {
    if constexpr (reads_factors<Ctx>) {
      return factor_.valid() && !ctx.loading(id, factor_).is_zero();
    } else {
      return false;
    }
  }
  // `x` in the residual's units as base units of `id`, which the order helpers take: itself
  // without a factor; with one, x over the instrument's loading times its multiplier (zero when
  // the loading is not positive).
  template <class Ctx>
  [[nodiscard]] Qty in_base(const Ctx& ctx, InstrumentId id, Qty x) const noexcept {
    if constexpr (reads_factors<Ctx>) {
      if (factor_.valid()) {
        const Ratio k = ctx.loading(id, factor_);
        if (!k.is_positive()) return Qty{};
        return Qty::from_raw(
            detail::mul_div(x.raw, ctx.instrument(id).contract_multiplier.raw, k.raw));
      }
    }
    return x;
  }
  // `contracts` of `id` in the residual's units (base units, or the factor's at a positive
  // loading; zero otherwise).
  template <class Ctx>
  [[nodiscard]] Qty factor_units(const Ctx& ctx, InstrumentId id, Qty contracts) const noexcept {
    if constexpr (reads_factors<Ctx>) {
      if (factor_.valid()) {
        const Ratio k = ctx.loading(id, factor_);
        return k.is_positive() ? Qty::from_raw(ExposureLedger::scaled(k.raw, contracts.raw))
                               : Qty{};
      }
    }
    return to_base(ctx.instrument(id), contracts);
  }

  Config cfg_{};
  FactorId factor_{};
  std::array<Leg, kMaxSources> sources_{};
  std::array<Leg, kMaxHedges> hedges_{};
  std::array<VenueId, kMaxSources + kMaxHedges> venue_of_{};
  std::size_t n_sources_ = 0;
  std::size_t n_hedges_ = 0;
  Qty target_{};
  std::int64_t next_ns_ = 0;  // retry backoff or uncertain hold
  std::array<std::size_t, kMaxHedges> failures_{};
  std::array<std::array<std::int64_t, kMaxFailures>, kMaxHedges> fail_ns_{};
  std::array<std::int64_t, kMaxHedges> bench_until_{};
  std::array<std::int64_t, kMaxHedges> refused_until_{};
  std::array<RejectReason, kMaxHedges> refusal_{};  // the last one logged, None once one went out
  std::array<Ticker, kMaxHedges> ticker_{};         // on_book_ticker, per hedge instrument
  std::size_t active_ = 0;
  Stats stats_{};
  State state_ = State::Idle;
  bool ready_ = false;
  bool halted_ = false;
  bool held_ = false;
  bool unavailable_ = false;  // logged once until a hedge instrument takes the residual again
  bool split_ = false;        // a hedge cut to a [risk] limit was logged; cleared when flat
  bool working_ = false;      // the residual passed Config::band and is hedged until flat
  // maker mode
  bool maker_open_ = false;    // maker_id_ is open
  bool maker_cancel_ = false;  // ... and its cancel is out
  bool cross_ = false;         // taker_after: the next hedge is an IOC
  ClientOrderId maker_id_{};
  std::size_t maker_k_ = 0;         // its hedge instrument
  std::int64_t maker_sent_ns_ = 0;  // when it went out (taker_after)
  std::int64_t maker_move_ns_ = 0;  // when it went out or was last cancelled (repeg)
  // de-risking
  bool blocked_ = false;
  bool derisking_ = false;
  bool derisk_open_ = false;
  bool derisk_stuck_ = false;
  std::int64_t blocked_ns_ = 0;
  std::int64_t next_derisk_ns_ = 0;
  ClientOrderId derisk_id_{};
};

}  // namespace fastmm
