#pragma once
// ExposureLedger: the session's exposure per risk factor ([factors.<name>], [risk.underlying]).
//
// A factor is one dimension risk is measured in, with a name and a unit: a base asset ("BTC", in
// BTC), one contract of an instrument ("SOXL", in SOXLUSDT perpetuals), an option book's vega. An
// instrument's loading on a factor is the exposure one contract of it carries there, a raw Ratio
// (1e-8): a linear contract's multiplier on its base asset, an inverse contract's multiplier over
// its mark, an option's delta times its multiplier, a beta the configuration or the strategy sets.
// A factor's net is the sum over instruments of position times loading; its open long and open
// short are what the working orders would add in each direction if they all filled.
//
// The ledger keeps those sums as positions, open orders and loadings change: the engine calls
// on_position after each position change, on_open for each instrument the OMS marked since the
// last read (Oms::drain_open, before every risk check and every read of a view), and set_loading
// for a loading. Each
// update is exact, (new - old) times the loading, so the sums never drift from a recount. The
// pre-trade check of an order (check) is one row read and per loading a multiply and a compare.
//
// An instrument has at most kSlots loadings, held with its position and open quantities in one
// 64-byte row. A factor's row holds its sums and limit; one with a window ([factors] window_ms,
// max_change) also keeps the change of its net from fills over the window: past max_change the
// factor trips, and the engine holds the side of every instrument that would add more of it
// (QuoteManager::hold_side) for hold_ms. That is the local form of a venue's market-maker
// protection.
//
// An inverse contract's loading is its multiplier over its mark (on_mark, recomputed when the mark
// moves more than kMarkStepBps); before its first mark the loading is unknown, and while a member
// with an unknown loading has a position or open orders, an order on a limited factor is refused
// (UnderlyingMarkUnknown), as is one on the unknown instrument itself.
//
// Engine thread only. Every input is an event the engine consumes or a call a strategy makes from
// one, so a replay builds the same ledger. Sized at configure(); nothing allocates after it.
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/enums.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/fixed_string.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/result.hpp"
#include "fastmm/core/strong_id.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/core/underlying.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace fastmm {

inline constexpr std::size_t kMaxFactors = 255;
using FactorName = FixedString<16>;

// Where an option's loading on its base asset's factor comes from ([factors.<name>] options).
enum class OptionLoading : std::uint8_t {
  None = 0,   // options do not count
  Delta = 1,  // "venue_delta": the venue's delta times the multiplier, on every option ticker
  Vega = 2,   // "venue_vega": the venue's vega times the multiplier
};

// [factors.<name>], as written. [risk.underlying.<BASE>] max_net is read as one of these.
struct FactorSpec {
  std::string max_net;  // decimal, factor units; empty or "0": tracked, no limit
  std::string unit;     // "venue:SYMBOL" or "SYMBOL": one contract of it; empty: the base asset
  std::string options;  // "", "venue_delta", "venue_vega"
  std::int64_t window_ms = 0;
  std::string max_change;  // factor units over window_ms; empty: no window
  std::int64_t hold_ms = 500;
};
// The [factors] tables by name ("*": every base asset no other table names) and the loadings of
// [[instruments]] (`loadings = { SOXL = "0.021" }`), by instrument index in the configuration.
struct FactorsSpec {
  static constexpr std::string_view kWildcard = "*";
  std::map<std::string, FactorSpec> factors;
  std::map<std::size_t, std::map<std::string, std::string>> loadings;
  [[nodiscard]] bool configured() const noexcept { return !factors.empty() || !loadings.empty(); }
};

// One factor of a plan.
struct FactorDef {
  FactorName name;
  Qty max_net{};        // factor units; 0: no limit
  InstrumentId unit{};  // valid: the factor's unit is one contract of it
  OptionLoading options = OptionLoading::None;
  Duration window{};  // 0: no window
  Qty max_change{};
  Duration hold = milliseconds(500);
};
// A loading the configuration gives: `k` of factor `factor` per contract of `id`.
struct LoadingDef {
  InstrumentId id;
  std::uint16_t factor = 0;
  Ratio k{};
};

// The factors of a session and their configured loadings, built once the venues' reference data
// has loaded. A factor without a unit is a base asset: every instrument whose base names it loads
// its multiplier there (an inverse contract its multiplier over its mark, an option per `options`),
// those of the table and those listed while the session runs.
struct FactorPlan {
  std::vector<FactorDef> factors;
  std::vector<LoadingDef> loadings;
  bool wildcard = false;  // [factors."*"] / [risk.underlying."*"]
  FactorDef wildcard_def{};

  [[nodiscard]] bool active() const noexcept { return !factors.empty() || wildcard; }
  // The factor named `name` (case-insensitive), or -1.
  [[nodiscard]] int find(std::string_view name) const noexcept;
};

// Builds the plan for `table` from [factors] and the [risk.underlying] it reads as factors (a
// base asset named in both is an error). A [risk.underlying] table needs an instrument of the
// table whose base it is and that counts (not an option), as before.
[[nodiscard]] Result<FactorPlan, std::string> build_factor_plan(const InstrumentTable& table,
                                                                const FactorsSpec& spec,
                                                                const UnderlyingSpec& underlying);

// What StrategyContext::exposure returns for one factor, in factor units.
struct ExposureView {
  Qty net{};
  Qty open_long{};      // the working orders' worst case in the factor's positive direction
  Qty open_short{};     // ... and in its negative one (a magnitude)
  Qty max_net{};        // 0: no limit
  Qty window_change{};  // the net's change from fills over the window (0 without one)
  Qty max_change{};
  Timestamp held_until{};  // a tripped window holds the adding side until then
  std::int8_t held = 0;    // +1: the side that adds long is held; -1: the side that adds short
  bool known = true;       // false: a member with an unknown loading has a position or orders
  bool valid = false;      // the factor exists
};

class ExposureLedger {
 public:
  static constexpr std::size_t kSlots = 4;
  static constexpr std::uint16_t kNone = 0xFFFF;
  // An inverse contract's loading follows its mark once it moves this much.
  static constexpr std::int64_t kMarkStepBps = 1;

  // One instrument: its loadings and what the ledger last saw of it. One cache line.
  struct alignas(64) Row {
    std::array<std::uint16_t, kSlots> factor{kNone, kNone, kNone, kNone};
    std::array<std::int64_t, kSlots> k{};  // raw Ratio per contract
    std::int64_t pos = 0;                  // raw Qty, contracts
    std::int64_t buy = 0;                  // leaves of the open buys
    std::int64_t sell = 0;
  };
  static_assert(sizeof(Row) == 64);

  void configure(std::size_t instruments);
  [[nodiscard]] bool configured() const noexcept { return !rows_.empty(); }

  // ---- factors ------------------------------------------------------------------------------
  // A new factor; invalid when the name is taken or every factor is.
  FactorId add_factor(std::string_view name, Qty max_net) noexcept;
  [[nodiscard]] FactorId find(std::string_view name) const noexcept;
  [[nodiscard]] std::size_t size() const noexcept { return count_; }
  [[nodiscard]] std::string_view name(FactorId f) const noexcept {
    return f.value < count_ ? names_[f.value].view() : std::string_view{};
  }
  // A new limit (0 lifts it); false for a factor that does not exist.
  bool set_limit(FactorId f, Qty max_net) noexcept;
  [[nodiscard]] Qty limit(FactorId f) const noexcept {
    return Qty::from_raw(f.value < count_ ? factors_[f.value].max_net : 0);
  }
  // What the plan says of a factor beyond its limit: the instrument its unit is one contract of
  // (invalid: a base asset factor, which every instrument of that base loads) and how options load
  // it.
  struct Meta {
    InstrumentId unit{};
    OptionLoading options = OptionLoading::None;
  };
  void set_meta(FactorId f, const Meta& m) noexcept {
    if (f.value < count_) meta_[f.value] = m;
  }
  [[nodiscard]] Meta meta(FactorId f) const noexcept {
    return f.value < count_ ? meta_[f.value] : Meta{};
  }
  // Some factor has a limit: orders go through check().
  [[nodiscard]] bool limited() const noexcept { return limited_ != 0; }
  // The local market-maker protection of `f`: a net change of more than `max_change` from fills
  // within `window` holds the adding side for `hold`. A zero window or change turns it off.
  void set_window(FactorId f, Duration window, Qty max_change, Duration hold) noexcept;

  // ---- loadings -----------------------------------------------------------------------------
  // `k` (raw Ratio) of factor `f` per contract of `id`, from now on; 0 removes the loading. False
  // when the factor does not exist or the instrument's kSlots loadings are taken.
  bool set_loading(InstrumentId id, FactorId f, std::int64_t k) noexcept;
  [[nodiscard]] std::int64_t loading(InstrumentId id, FactorId f) const noexcept;
  [[nodiscard]] const Row& row(InstrumentId id) const noexcept { return rows_[id.value]; }
  [[nodiscard]] bool loads(InstrumentId id, FactorId f) const noexcept {
    return id.value < rows_.size() && slot_of(rows_[id.value], f.value) >= 0;
  }
  // A tripped window of a factor `id` loads holds `side`: the side that adds to the factor in the
  // direction its fills went.
  [[nodiscard]] bool holds(InstrumentId id, Side side) const noexcept {
    if (held_count_ == 0 || id.value >= rows_.size()) return false;
    const Row& r = rows_[id.value];
    for (std::size_t s = 0; s < kSlots && r.factor[s] != kNone; ++s) {
      const std::int8_t h = windows_[r.factor[s]].held;
      if (h == 0 || r.k[s] == 0) continue;
      if (((r.k[s] > 0) == (h > 0)) == (side == Side::Buy)) return true;
    }
    return false;
  }
  // An inverse contract: its loading on `f` is mult over its mark, unknown until on_mark gives one.
  bool set_inverse(InstrumentId id, FactorId f, Qty multiplier) noexcept;
  // An option whose loading on `f` follows the venue's greek (on_option).
  bool set_option(InstrumentId id, FactorId f, OptionLoading kind, Qty multiplier) noexcept;
  // Some instrument's loading follows its mark or its option ticker.
  [[nodiscard]] bool follows_marks() const noexcept { return marks_ != 0; }
  [[nodiscard]] bool follows_options() const noexcept { return options_ != 0; }
  [[nodiscard]] bool follows_mark(InstrumentId id) const noexcept {
    return id.value < dyn_.size() && dyn_[id.value].inverse != kNone;
  }
  [[nodiscard]] bool follows_option(InstrumentId id) const noexcept {
    return id.value < dyn_.size() &&
           (dyn_[id.value].delta != kNone || dyn_[id.value].vega != kNone);
  }
  // A new mark of an inverse contract.
  void on_mark(InstrumentId id, Price mark) noexcept;
  // An option ticker's greeks (OptionTickerMsg delta and vega, per unit of the underlying).
  void on_option(InstrumentId id, double delta, double vega) noexcept;
  [[nodiscard]] bool unknown(InstrumentId id) const noexcept {
    return id.value < unknown_.size() && (unknown_[id.value] & kUnknown) != 0;
  }

  // ---- what the instruments hold ------------------------------------------------------------
  // The instrument's position now (raw Qty). `fill`: a fill moved it, which a window counts.
  FASTMM_FORCE_INLINE void on_position(InstrumentId id,
                                       std::int64_t pos,
                                       bool fill,
                                       Timestamp now) noexcept {
    if (FASTMM_UNLIKELY(id.value >= rows_.size())) return;
    Row& r = rows_[id.value];
    const std::int64_t before = r.pos;
    if (before == pos) return;
    r.pos = pos;
    for (std::size_t s = 0; s < kSlots && r.factor[s] != kNone; ++s) {
      const std::int64_t d = scaled(r.k[s], pos) - scaled(r.k[s], before);
      Factor& f = factors_[r.factor[s]];
      f.net += d;
      if (FASTMM_UNLIKELY(f.windowed != 0) && fill && d != 0) window_add(r.factor[s], d, now);
    }
    if (FASTMM_UNLIKELY(unknown_rows_ != 0)) recount_unknown(id);
  }
  // The leaves of the instrument's open buys and sells now (raw Qty).
  FASTMM_FORCE_INLINE void on_open(InstrumentId id, std::int64_t buy, std::int64_t sell) noexcept {
    if (FASTMM_UNLIKELY(id.value >= rows_.size())) return;
    Row& r = rows_[id.value];
    if (r.buy == buy && r.sell == sell) return;
    for (std::size_t s = 0; s < kSlots && r.factor[s] != kNone; ++s) {
      Factor& f = factors_[r.factor[s]];
      const std::int64_t k = r.k[s];
      const std::int64_t m = k >= 0 ? k : -k;
      // Buys add long at a positive loading, short at a negative one; sells the other way.
      std::int64_t& to_buy = k >= 0 ? f.open_long : f.open_short;
      std::int64_t& to_sell = k >= 0 ? f.open_short : f.open_long;
      if (buy != r.buy) to_buy += scaled(m, buy) - scaled(m, r.buy);
      if (sell != r.sell) to_sell += scaled(m, sell) - scaled(m, r.sell);
    }
    r.buy = buy;
    r.sell = sell;
    if (FASTMM_UNLIKELY(unknown_rows_ != 0)) recount_unknown(id);
  }
  // Both at once: what an instrument holds when the ledger starts following it.
  void sync(InstrumentId id, std::int64_t pos, std::int64_t buy, std::int64_t sell) noexcept {
    on_position(id, pos, false, Timestamp{});
    on_open(id, buy, sell);
  }

  // ---- pre-trade --------------------------------------------------------------------------------
  // The limit on an order of `qty` (raw Qty: the order's quantity less the leaves a replace takes
  // over) on `id`: for each limited factor it loads, the factor's net with every open order in the
  // order's direction and the order itself filled. Like max_position, refused only when that takes
  // |net| past the limit and further from zero than it is now. MaxUnderlyingNet or
  // UnderlyingMarkUnknown; refused() names the factor.
  [[nodiscard]] FASTMM_FORCE_INLINE RejectReason check(InstrumentId id,
                                                       Side side,
                                                       std::int64_t qty) const noexcept {
    if (FASTMM_UNLIKELY(id.value >= rows_.size())) return RejectReason::None;
    const Row& r = rows_[id.value];
    for (std::size_t s = 0; s < kSlots && r.factor[s] != kNone; ++s) {
      const Factor& f = factors_[r.factor[s]];
      if (f.max_net <= 0) continue;
      if (FASTMM_UNLIKELY(f.unknown != 0 || (unknown_[id.value] & kUnknown) != 0)) {
        refused_ = r.factor[s];
        return RejectReason::UnderlyingMarkUnknown;
      }
      const std::int64_t k = r.k[s];
      const bool longward = (k >= 0) == (side == Side::Buy);
      const std::int64_t add = scaled(k, side == Side::Buy ? qty : -qty);
      const std::int64_t worst = longward ? f.net + f.open_long + add : f.net - f.open_short + add;
      if (underlying_exceeds(f.max_net, f.net, worst)) {
        refused_ = r.factor[s];
        return RejectReason::MaxUnderlyingNet;
      }
    }
    return RejectReason::None;
  }
  // The factor the last refusal named.
  [[nodiscard]] FactorId refused() const noexcept { return FactorId{refused_}; }
  // The largest order on `side` of `id` every limited factor admits, raw Qty in contracts (before
  // lot rounding); Qty::max() raw when none limits it, 0 while a loading is unknown.
  [[nodiscard]] std::int64_t room(InstrumentId id, Side side) const noexcept;

  // ---- views ----------------------------------------------------------------------------------
  [[nodiscard]] ExposureView view(FactorId f, Timestamp now) const noexcept;
  // Calls fn(id, k) for every instrument with a loading on `f` (a walk over the table).
  template <class Fn>
  void for_each_member(FactorId f, Fn&& fn) const noexcept {
    for (std::uint32_t i = 0; i < hi_; ++i) {
      const Row& r = rows_[i];
      for (std::size_t s = 0; s < kSlots && r.factor[s] != kNone; ++s) {
        if (r.factor[s] == f.value) fn(InstrumentId{i}, r.k[s]);
      }
    }
  }

  // ---- windows ----------------------------------------------------------------------------------
  // A window tripped since the last take_trips(): the engine holds the adding sides.
  [[nodiscard]] bool trips_pending() const noexcept { return trips_pending_; }
  // Calls fn(f, dir, until) for each factor that tripped (dir +1: it grew long), and clears them.
  template <class Fn>
  void take_trips(Fn&& fn) noexcept {
    trips_pending_ = false;
    for (std::uint16_t f = 0; f < count_; ++f) {
      Window& w = windows_[f];
      if (!w.pending) continue;
      w.pending = false;
      fn(FactorId{f}, w.held, w.held_until);
    }
  }
  // Some hold runs out at or before `now`.
  [[nodiscard]] bool lift_due(Timestamp now) const noexcept {
    return held_count_ != 0 && now >= next_lift_;
  }
  // Calls fn(f, dir) for each hold that ran out by `now`, and ends it.
  template <class Fn>
  void lift(Timestamp now, Fn&& fn) noexcept {
    next_lift_ = Timestamp::max();
    for (std::uint16_t f = 0; f < count_; ++f) {
      Window& w = windows_[f];
      if (w.held == 0) continue;
      if (now >= w.held_until) {
        const std::int8_t dir = w.held;
        w.held = 0;
        --held_count_;
        fn(FactorId{f}, dir);
      } else if (w.held_until < next_lift_) {
        next_lift_ = w.held_until;
      }
    }
  }
  [[nodiscard]] std::int8_t held(FactorId f) const noexcept {
    return f.value < count_ ? windows_[f.value].held : std::int8_t{0};
  }
  [[nodiscard]] std::uint64_t trips(FactorId f) const noexcept {
    return f.value < count_ ? windows_[f.value].trips : 0;
  }

  // qty contracts at k (raw Ratio), in factor units (raw).
  [[nodiscard]] static FASTMM_FORCE_INLINE std::int64_t scaled(std::int64_t k,
                                                               std::int64_t qty) noexcept {
    // qty * k / scale, truncated toward zero, without the 128-bit division mul_div falls back to
    // once qty * k passes int64 (a position of 92 contracts at a loading of 1): the whole contracts
    // and the fraction apart. Exact, as both parts round the same way.
    if (k == kFixedScale) return qty;
    const std::int64_t whole = qty / kFixedScale;
    const std::int64_t frac = qty % kFixedScale;
    std::int64_t a = 0;
    std::int64_t b = 0;
    if (FASTMM_LIKELY(!__builtin_mul_overflow(whole, k, &a) &&
                      !__builtin_mul_overflow(frac, k, &b)))
      return a + b / kFixedScale;
    return detail::mul_div<kFixedScale>(qty, k);
  }
  // `x` (a double per unit, a greek) times `multiplier` as a raw Ratio, clamped.
  [[nodiscard]] static std::int64_t ratio_of(double x, Qty multiplier) noexcept;

 private:
  static constexpr std::uint8_t kUnknown = 1;  // unknown_: the loading is not known
  static constexpr std::uint8_t kCounted = 2;  // ... and counts in its factors' `unknown`
  static constexpr std::size_t kBuckets = 8;   // a window is kept in eighths

  struct alignas(64) Factor {
    std::int64_t net = 0;
    std::int64_t open_long = 0;
    std::int64_t open_short = 0;
    std::int64_t max_net = 0;
    std::uint32_t unknown = 0;  // members with an unknown loading that hold or work something
    std::uint8_t windowed = 0;
  };
  struct Window {
    std::int64_t span_ns = 0;
    std::int64_t max_change = 0;
    std::int64_t hold_ns = 0;
    std::array<std::int64_t, kBuckets> bucket{};
    std::int64_t head_start = 0;  // ns of the newest bucket's start
    std::int64_t sum = 0;
    std::uint8_t head = 0;
    bool started = false;
    std::int8_t held = 0;
    bool pending = false;
    Timestamp held_until{};
    std::uint64_t trips = 0;
  };
  // Loadings that follow the market (cold): the factor each one is on, or kNone.
  struct Dyn {
    std::uint16_t inverse = kNone;
    std::uint16_t delta = kNone;
    std::uint16_t vega = kNone;
    std::int64_t mult = 0;  // raw Qty
    std::int64_t mark = 0;  // raw Price the inverse loading was computed at
  };

  static FASTMM_FORCE_INLINE void add_open(
      Factor& f, std::int64_t k, std::int64_t buy, std::int64_t sell, std::int64_t sign) noexcept {
    if (k >= 0) {
      f.open_long += sign * scaled(k, buy);
      f.open_short += sign * scaled(k, sell);
    } else {
      f.open_long += sign * scaled(-k, sell);
      f.open_short += sign * scaled(-k, buy);
    }
  }
  int slot_of(const Row& r, std::uint16_t f) const noexcept {
    for (std::size_t s = 0; s < kSlots && r.factor[s] != kNone; ++s) {
      if (r.factor[s] == f) return static_cast<int>(s);
    }
    return -1;
  }
  // A slot for factor `f` in the instrument's row (k 0 when new); false when all are taken.
  bool ensure_slot(InstrumentId id, std::uint16_t f) noexcept;
  // `k` for factor `f` in the instrument's row (a new slot unless k is 0), moving the factor's
  // sums from the old loading to the new one.
  bool put(InstrumentId id, std::uint16_t f, std::int64_t k) noexcept;
  void set_unknown(InstrumentId id, bool unknown) noexcept;
  void recount_unknown(InstrumentId id) noexcept;
  void window_add(std::uint16_t f, std::int64_t d, Timestamp now) noexcept;
  void recount_limited() noexcept;

  FixedArray<Row> rows_;
  FixedArray<Factor> factors_;
  FixedArray<Window> windows_;
  FixedArray<FactorName> names_;
  FixedArray<Meta> meta_;
  FixedArray<std::uint8_t> unknown_;
  FixedArray<Dyn> dyn_;
  std::uint32_t hi_ = 0;  // 1 + the highest instrument with a loading
  std::uint16_t count_ = 0;
  std::uint32_t limited_ = 0;       // factors with a limit
  std::uint32_t unknown_rows_ = 0;  // instruments with an unknown loading
  std::uint32_t marks_ = 0;         // instruments whose loading follows the mark
  std::uint32_t options_ = 0;       // ... or the option ticker
  std::uint32_t held_count_ = 0;
  Timestamp next_lift_ = Timestamp::max();
  bool trips_pending_ = false;
  mutable std::uint16_t refused_ = kNone;
};

}  // namespace fastmm
