// ExposureLedger and FactorPlan (core/exposure.hpp).
#include "fastmm/core/exposure.hpp"

#include "fastmm/core/fx.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <limits>
#include <optional>

namespace fastmm {

namespace {

std::optional<Qty> non_negative(const std::string& text) {
  if (text.empty()) return Qty{};
  const auto q = Qty::from_decimal(text);
  if (!q || q->raw < 0) return std::nullopt;
  return q;
}

// Does `inst` load its multiplier on the base asset factor its base names? Options do through
// `options`, coin-quoted pairs never.
bool loads_base(const Instrument& inst, const FactorDef& f) noexcept {
  if (inst.asset_class == AssetClass::Option) return f.options != OptionLoading::None;
  return counts_toward_underlying(inst);
}

}  // namespace

int FactorPlan::find(std::string_view name) const noexcept {
  for (std::size_t i = 0; i < factors.size(); ++i) {
    if (same_currency(factors[i].name.view(), name)) return static_cast<int>(i);
  }
  return -1;
}

Result<FactorPlan, std::string> build_factor_plan(const InstrumentTable& table,
                                                  const FactorsSpec& spec,
                                                  const UnderlyingSpec& underlying) {
  FactorPlan p;
  // [risk.underlying] first, in its order: each is a base asset factor with max_net.
  for (const auto& [name, text] : underlying.max_net) {
    const auto max = non_negative(text);
    if (!max)
      return fail(fmt::format(
          "[risk.underlying.{}] max_net: '{}' is not a non-negative decimal", name, text));
    if (name == FactorsSpec::kWildcard) {
      p.wildcard = true;
      p.wildcard_def.max_net = *max;
      continue;
    }
    if (name.empty() || name.size() > UnderlyingName::kCapacity)
      return fail(fmt::format("[risk.underlying.{}]: the name must be 1 to {} characters",
                              name,
                              UnderlyingName::kCapacity));
    if (p.find(name) >= 0)
      return fail(fmt::format("[risk.underlying.{}]: named twice (names ignore case)", name));
    bool members = false;
    bool options = false;
    for (const Instrument& inst : table) {
      if (!same_currency(inst.base.view(), name)) continue;
      if (counts_toward_underlying(inst)) {
        members = true;
      } else {
        options = true;
      }
    }
    if (!members)
      return fail(fmt::format("[risk.underlying.{}]: no instrument of this session has base {}{}",
                              name,
                              name,
                              options ? " other than options, which do not count" : ""));
    FactorDef d;
    d.name = FactorName(name);
    d.max_net = *max;
    p.factors.push_back(d);
  }
  for (const auto& [name, f] : spec.factors) {
    const std::string where = fmt::format("[factors.{}]", name);
    FactorDef d;
    const auto max = non_negative(f.max_net);
    if (!max)
      return fail(fmt::format("{} max_net: '{}' is not a non-negative decimal", where, f.max_net));
    d.max_net = *max;
    if (f.options == "venue_delta") {
      d.options = OptionLoading::Delta;
    } else if (f.options == "venue_vega") {
      d.options = OptionLoading::Vega;
    } else if (!f.options.empty() && f.options != "none") {
      return fail(fmt::format(
          "{} options: '{}' is not one of none, venue_delta, venue_vega", where, f.options));
    }
    const auto change = non_negative(f.max_change);
    if (!change)
      return fail(
          fmt::format("{} max_change: '{}' is not a non-negative decimal", where, f.max_change));
    if (f.window_ms < 0 || f.hold_ms < 0)
      return fail(fmt::format("{}: window_ms and hold_ms must not be negative", where));
    if ((f.window_ms > 0) != change->is_positive())
      return fail(fmt::format("{}: window_ms and max_change go together", where));
    d.window = milliseconds(f.window_ms);
    d.max_change = *change;
    d.hold = milliseconds(f.hold_ms);
    if (name == FactorsSpec::kWildcard) {
      if (p.wildcard)
        return fail(
            std::string("[factors.\"*\"] and [risk.underlying.\"*\"] both name every base asset"));
      if (!f.unit.empty())
        return fail(std::string("[factors.\"*\"] makes base asset factors: it takes no unit"));
      p.wildcard = true;
      p.wildcard_def = d;
      continue;
    }
    if (name.empty() || name.size() > FactorName::kCapacity)
      return fail(
          fmt::format("{}: the name must be 1 to {} characters", where, FactorName::kCapacity));
    if (p.find(name) >= 0)
      return fail(fmt::format(
          "{}: named twice (names ignore case; [risk.underlying.{}] names it too?)", where, name));
    d.name = FactorName(name);
    if (!f.unit.empty()) {
      if (d.options != OptionLoading::None)
        return fail(fmt::format(
            "{}: options load a base asset's factor; a factor with a unit takes none", where));
      // "SYMBOL" or "venue:SYMBOL"; the venue part is not checked here (the table has no names),
      // so the symbol must be unique.
      const std::string_view u = f.unit;
      const std::size_t colon = u.rfind(':');
      const std::string_view symbol = colon == std::string_view::npos ? u : u.substr(colon + 1);
      for (const Instrument& inst : table) {
        if (inst.symbol.view() != symbol) continue;
        if (d.unit.valid())
          return fail(fmt::format(
              "{} unit: {} names more than one instrument; give one only once", where, f.unit));
        d.unit = inst.id;
      }
      if (!d.unit.valid())
        return fail(fmt::format("{} unit: {} is not an instrument of this session", where, f.unit));
    }
    if (p.factors.size() >= kMaxFactors)
      return fail(fmt::format("[factors]: at most {}", kMaxFactors));
    p.factors.push_back(d);
  }
  // [[instruments]] loadings.
  for (const auto& [index, map] : spec.loadings) {
    if (index >= table.size()) continue;  // not in this table (listed later)
    const InstrumentId id{static_cast<std::uint32_t>(index)};
    for (const auto& [name, text] : map) {
      const int f = p.find(name);
      if (f < 0)
        return fail(fmt::format("[[instruments]] {} loadings: {} is not a [factors] table",
                                table.get(id).symbol.view(),
                                name));
      const auto k = Ratio::from_decimal(text);
      if (!k)
        return fail(fmt::format("[[instruments]] {} loadings.{}: '{}' is not a decimal",
                                table.get(id).symbol.view(),
                                name,
                                text));
      p.loadings.push_back(LoadingDef{id, static_cast<std::uint16_t>(f), *k});
    }
  }
  // At most ExposureLedger::kSlots loadings per instrument, the automatic ones included.
  for (const Instrument& inst : table) {
    std::size_t n = 0;
    for (std::size_t f = 0; f < p.factors.size(); ++f) {
      const FactorDef& d = p.factors[f];
      bool on =
          d.unit == inst.id || (!d.unit.valid() && same_currency(d.name.view(), inst.base.view()) &&
                                loads_base(inst, d));
      for (const LoadingDef& l : p.loadings) on = on || (l.id == inst.id && l.factor == f);
      n += on ? 1U : 0U;
    }
    if (n > ExposureLedger::kSlots)
      return fail(fmt::format(
          "{}: loads {} factors; at most {}", inst.symbol.view(), n, ExposureLedger::kSlots));
  }
  return p;
}

// ---- ExposureLedger ---------------------------------------------------------------------------

void ExposureLedger::configure(std::size_t instruments) {
  rows_ = FixedArray<Row>(instruments);
  unknown_ = FixedArray<std::uint8_t>(instruments, 0);
  dyn_ = FixedArray<Dyn>(instruments);
  factors_ = FixedArray<Factor>(kMaxFactors);
  windows_ = FixedArray<Window>(kMaxFactors);
  names_ = FixedArray<FactorName>(kMaxFactors);
  meta_ = FixedArray<Meta>(kMaxFactors);
  count_ = 0;
  hi_ = 0;
  limited_ = 0;
  unknown_rows_ = 0;
  marks_ = 0;
  options_ = 0;
  held_count_ = 0;
  next_lift_ = Timestamp::max();
  trips_pending_ = false;
}

FactorId ExposureLedger::add_factor(std::string_view name, Qty max_net) noexcept {
  if (count_ >= kMaxFactors || count_ >= factors_.size() || name.empty() ||
      name.size() > FactorName::kCapacity || find(name).valid())
    return FactorId{};
  const std::uint16_t f = count_++;
  names_[f] = FactorName(name);
  factors_[f] = Factor{};
  windows_[f] = Window{};
  meta_[f] = Meta{};
  factors_[f].max_net = max_net.raw > 0 ? max_net.raw : 0;
  recount_limited();
  return FactorId{f};
}

FactorId ExposureLedger::find(std::string_view name) const noexcept {
  for (std::uint16_t f = 0; f < count_; ++f) {
    if (same_currency(names_[f].view(), name)) return FactorId{f};
  }
  return FactorId{};
}

bool ExposureLedger::set_limit(FactorId f, Qty max_net) noexcept {
  if (f.value >= count_ || max_net.raw < 0) return false;
  factors_[f.value].max_net = max_net.raw;
  recount_limited();
  return true;
}

void ExposureLedger::recount_limited() noexcept {
  limited_ = 0;
  for (std::uint16_t f = 0; f < count_; ++f) limited_ += factors_[f].max_net > 0 ? 1U : 0U;
}

void ExposureLedger::set_window(FactorId f,
                                Duration window,
                                Qty max_change,
                                Duration hold) noexcept {
  if (f.value >= count_) return;
  Window& w = windows_[f.value];
  const bool on = window.ns > 0 && max_change.is_positive();
  w.span_ns = on ? window.ns : 0;
  w.max_change = on ? max_change.raw : 0;
  w.hold_ns = hold.ns > 0 ? hold.ns : 0;
  w.bucket = {};
  w.sum = 0;
  w.head = 0;
  w.head_start = 0;
  factors_[f.value].windowed = on ? 1 : 0;
}

bool ExposureLedger::put(InstrumentId id, std::uint16_t f, std::int64_t k) noexcept {
  Row& r = rows_[id.value];
  if (slot_of(r, f) < 0 && (k == 0 || !ensure_slot(id, f))) return k == 0;
  const auto i = static_cast<std::size_t>(slot_of(r, f));
  Factor& row = factors_[f];
  const std::int64_t old = r.k[i];
  row.net += scaled(k, r.pos) - scaled(old, r.pos);
  add_open(row, old, r.buy, r.sell, -1);
  add_open(row, k, r.buy, r.sell, 1);
  r.k[i] = k;
  return true;
}

bool ExposureLedger::ensure_slot(InstrumentId id, std::uint16_t f) noexcept {
  Row& r = rows_[id.value];
  if (slot_of(r, f) >= 0) return true;
  std::size_t used = 0;
  while (used < kSlots && r.factor[used] != kNone) ++used;
  if (used == kSlots) return false;
  r.factor[used] = f;
  r.k[used] = 0;
  hi_ = std::max(hi_, id.value + 1);
  // The row's quantities count from now on at k 0; an unknown loading counts its holdings.
  if ((unknown_[id.value] & kCounted) != 0) ++factors_[f].unknown;
  return true;
}

bool ExposureLedger::set_loading(InstrumentId id, FactorId f, std::int64_t k) noexcept {
  if (id.value >= rows_.size() || f.value >= count_) return false;
  Row& r = rows_[id.value];
  const int s = slot_of(r, f.value);
  // A loading set by hand ends the one that followed the market on this factor.
  Dyn& d = dyn_[id.value];
  if (d.inverse == f.value) {
    d.inverse = kNone;
    --marks_;
    set_unknown(id, false);
  }
  if (d.delta == f.value || d.vega == f.value) {
    if (d.delta == f.value) d.delta = kNone;
    if (d.vega == f.value) d.vega = kNone;
    if (d.delta == kNone && d.vega == kNone) --options_;
  }
  if (k != 0 || s < 0) return put(id, f.value, k);
  // Removal: take the loading's sums out, then close the gap in the slots.
  static_cast<void>(put(id, f.value, 0));
  if ((unknown_[id.value] & kCounted) != 0) --factors_[f.value].unknown;
  for (auto i = static_cast<std::size_t>(s); i + 1 < kSlots; ++i) {
    r.factor[i] = r.factor[i + 1];
    r.k[i] = r.k[i + 1];
  }
  r.factor[kSlots - 1] = kNone;
  r.k[kSlots - 1] = 0;
  return true;
}

std::int64_t ExposureLedger::loading(InstrumentId id, FactorId f) const noexcept {
  if (id.value >= rows_.size()) return 0;
  const Row& r = rows_[id.value];
  const int s = slot_of(r, f.value);
  return s < 0 ? 0 : r.k[static_cast<std::size_t>(s)];
}

bool ExposureLedger::set_inverse(InstrumentId id, FactorId f, Qty multiplier) noexcept {
  if (id.value >= rows_.size() || f.value >= count_ || !multiplier.is_positive()) return false;
  // No loading until the first mark: what the instrument holds counts as unknown instead.
  if (!ensure_slot(id, f.value)) return false;
  static_cast<void>(put(id, f.value, 0));
  Dyn& d = dyn_[id.value];
  if (d.inverse == kNone) ++marks_;
  d.inverse = f.value;
  d.mult = multiplier.raw;
  d.mark = 0;
  hi_ = std::max(hi_, id.value + 1);
  set_unknown(id, true);
  return true;
}

bool ExposureLedger::set_option(InstrumentId id,
                                FactorId f,
                                OptionLoading kind,
                                Qty multiplier) noexcept {
  if (id.value >= rows_.size() || f.value >= count_ || kind == OptionLoading::None) return false;
  // k 0 until the first ticker: an option without greeks adds nothing yet.
  if (!ensure_slot(id, f.value)) return false;
  Dyn& d = dyn_[id.value];
  if (d.delta == kNone && d.vega == kNone) ++options_;
  if (kind == OptionLoading::Delta) {
    d.delta = f.value;
  } else {
    d.vega = f.value;
  }
  d.mult = multiplier.raw > 0 ? multiplier.raw : kFixedScale;
  return true;
}

void ExposureLedger::on_mark(InstrumentId id, Price mark) noexcept {
  if (id.value >= dyn_.size() || !mark.is_positive()) return;
  Dyn& d = dyn_[id.value];
  if (d.inverse == kNone) return;
  if (d.mark > 0) {
    const std::int64_t move = mark.raw > d.mark ? mark.raw - d.mark : d.mark - mark.raw;
    if (static_cast<Int128>(move) * 10'000 < static_cast<Int128>(d.mark) * kMarkStepBps) return;
  }
  d.mark = mark.raw;
  // mult / mark contracts of base per contract, as a raw Ratio.
  const auto k = static_cast<std::int64_t>(static_cast<Int128>(d.mult) * kFixedScale / mark.raw);
  static_cast<void>(put(id, d.inverse, k));
  set_unknown(id, false);
}

std::int64_t ExposureLedger::ratio_of(double x, Qty multiplier) noexcept {
  if (!std::isfinite(x)) return 0;
  const double v = x * static_cast<double>(multiplier.raw);  // x * mult * 1e8 / 1e8 * 1e8
  constexpr double kMax = static_cast<double>(std::numeric_limits<std::int64_t>::max()) / 4.0;
  if (v >= kMax) return std::numeric_limits<std::int64_t>::max() / 4;
  if (v <= -kMax) return -(std::numeric_limits<std::int64_t>::max() / 4);
  return static_cast<std::int64_t>(std::llround(v));
}

void ExposureLedger::on_option(InstrumentId id, double delta, double vega) noexcept {
  if (id.value >= dyn_.size()) return;
  const Dyn& d = dyn_[id.value];
  const Qty mult = Qty::from_raw(d.mult);
  if (d.delta != kNone) static_cast<void>(put(id, d.delta, ratio_of(delta, mult)));
  if (d.vega != kNone) static_cast<void>(put(id, d.vega, ratio_of(vega, mult)));
}

void ExposureLedger::set_unknown(InstrumentId id, bool unknown) noexcept {
  std::uint8_t& u = unknown_[id.value];
  const bool was = (u & kUnknown) != 0;
  if (was == unknown) return;
  if (unknown) {
    u |= kUnknown;
    ++unknown_rows_;
  } else {
    u &= static_cast<std::uint8_t>(~kUnknown);
    --unknown_rows_;
  }
  recount_unknown(id);
}

void ExposureLedger::recount_unknown(InstrumentId id) noexcept {
  std::uint8_t& u = unknown_[id.value];
  const Row& r = rows_[id.value];
  const bool want = (u & kUnknown) != 0 && (r.pos != 0 || r.buy != 0 || r.sell != 0);
  const bool counted = (u & kCounted) != 0;
  if (want == counted) return;
  for (std::size_t s = 0; s < kSlots && r.factor[s] != kNone; ++s) {
    std::uint32_t& n = factors_[r.factor[s]].unknown;
    n = want ? n + 1 : n - 1;
  }
  u = static_cast<std::uint8_t>(want ? (u | kCounted) : (u & ~kCounted));
}

std::int64_t ExposureLedger::scaled_any(std::int64_t k, std::int64_t qty) noexcept {
  // qty * k / scale without the 128-bit division mul_div falls back to once qty * k passes int64
  // (a position of 92 contracts at a loading of 1): the whole contracts and the fraction apart.
  // Exact, as both parts round the same way.
  const std::int64_t whole = qty / kFixedScale;
  const std::int64_t frac = qty % kFixedScale;
  std::int64_t a = 0;
  std::int64_t b = 0;
  if (FASTMM_LIKELY(!__builtin_mul_overflow(whole, k, &a) && !__builtin_mul_overflow(frac, k, &b)))
    return a + b / kFixedScale;
  return detail::mul_div<kFixedScale>(qty, k);
}

std::int64_t ExposureLedger::room(InstrumentId id, Side side) const noexcept {
  constexpr std::int64_t kAll = std::numeric_limits<std::int64_t>::max();
  if (id.value >= rows_.size()) return kAll;
  const Row& r = rows_[id.value];
  std::int64_t best = kAll;
  for (std::size_t s = 0; s < kSlots && r.factor[s] != kNone; ++s) {
    const Factor& f = factors_[r.factor[s]];
    if (f.max_net <= 0) continue;
    if (f.unknown != 0 || (unknown_[id.value] & kUnknown) != 0) return 0;
    const std::int64_t k = r.k[s];
    if (k == 0) continue;
    const bool longward = (k > 0) == (side == Side::Buy);
    // The same arithmetic as max_position, in the factor's direction the order moves it.
    const std::int64_t q = longward ? f.net : -f.net;
    const std::int64_t o = longward ? f.open_long : f.open_short;
    std::int64_t room = f.max_net - q - o;
    if (q < 0) room = std::max(room, -2 * q - o);
    if (room <= 0) return 0;
    const std::int64_t ak = k < 0 ? -k : k;
    const Int128 c = static_cast<Int128>(room) * kFixedScale / ak;
    best = std::min<std::int64_t>(best, c >= kAll ? kAll : static_cast<std::int64_t>(c));
  }
  return best;
}

ExposureView ExposureLedger::view(FactorId f, Timestamp now) const noexcept {
  ExposureView v;
  if (f.value >= count_) return v;
  const Factor& r = factors_[f.value];
  const Window& w = windows_[f.value];
  v.valid = true;
  v.net = Qty::from_raw(r.net);
  v.open_long = Qty::from_raw(r.open_long);
  v.open_short = Qty::from_raw(r.open_short);
  v.max_net = Qty::from_raw(r.max_net);
  v.known = r.unknown == 0;
  if (r.windowed != 0) {
    // What the buckets still inside the window at `now` hold.
    std::int64_t sum = 0;
    const std::int64_t width = w.span_ns / static_cast<std::int64_t>(kBuckets);
    for (std::size_t b = 0; b < kBuckets; ++b) {
      const std::size_t i = (w.head + kBuckets - b) % kBuckets;
      const std::int64_t start = w.head_start - static_cast<std::int64_t>(b) * width;
      if (now.ns - start < w.span_ns) sum += w.bucket[i];
    }
    v.window_change = Qty::from_raw(sum);
    v.max_change = Qty::from_raw(w.max_change);
  }
  v.held = w.held;
  v.held_until = w.held != 0 ? w.held_until : Timestamp{};
  return v;
}

void ExposureLedger::window_add(std::uint16_t f, std::int64_t d, Timestamp now) noexcept {
  Window& w = windows_[f];
  const std::int64_t width =
      std::max<std::int64_t>(w.span_ns / static_cast<std::int64_t>(kBuckets), 1);
  if (!w.started || now.ns - w.head_start >= w.span_ns + width) {
    w.started = true;
    // First fill, or the whole window has passed since the last one.
    w.bucket = {};
    w.sum = 0;
    w.head = 0;
    w.head_start = now.ns;
  }
  while (now.ns - w.head_start >= width) {
    w.head = static_cast<std::uint8_t>((w.head + 1) % kBuckets);
    w.sum -= w.bucket[w.head];
    w.bucket[w.head] = 0;
    w.head_start += width;
  }
  w.bucket[w.head] += d;
  w.sum += d;
  const std::int64_t abs = w.sum < 0 ? -w.sum : w.sum;
  if (abs <= w.max_change) return;
  // Tripped: the side that adds more in the direction the fills went is held for `hold`. The
  // window starts again, so the next trip takes another max_change.
  const std::int8_t dir = w.sum > 0 ? std::int8_t{1} : std::int8_t{-1};
  ++w.trips;
  if (w.held == 0) ++held_count_;
  w.held = dir;
  w.held_until = Timestamp{now.ns + w.hold_ns};
  if (w.held_until < next_lift_) next_lift_ = w.held_until;
  w.pending = true;
  trips_pending_ = true;
  w.bucket = {};
  w.sum = 0;
}

}  // namespace fastmm
