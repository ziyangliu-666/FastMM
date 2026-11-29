#pragma once
// Net position per underlying ([risk.underlying.<BASE>], [gateway.underlying.<BASE>]): a limit on
// the signed position in one base asset, in base units, over every instrument and venue that trades
// it. Long 0.3 BTC on one venue and short 0.3 BTC on another net to zero.
//
// An instrument counts towards the underlying its `base` names (case-insensitive). Its quantity is
// converted to base units: qty * contract_multiplier for a linear contract (or spot), and
// qty * multiplier / mark for an inverse one, whose contracts are sized in the quote currency
// (Instrument::notional, in the base coin). Options do not count: their exposure in the underlying
// is a delta, which needs a model the engine does not have.
//
// UnderlyingPlan is built once, after the venues' reference data has loaded (only the venue says
// which contracts are inverse and what their multiplier is): each configured underlying's index,
// its limit, and the instruments that count towards it.
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/fixed_string.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/result.hpp"
#include "fastmm/core/strong_id.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>

namespace fastmm {

// Underlyings are indexed by a byte (1 + the index, 0 for none).
inline constexpr std::size_t kMaxUnderlyings = 255;
using UnderlyingName = FixedString<8>;

// [risk.underlying.<BASE>] (or [gateway.underlying.<BASE>]): max_net per base asset, a decimal
// string as written ("0" keeps the underlying tracked with no limit, to be set at run time).
struct UnderlyingSpec {
  std::map<std::string, std::string> max_net;
  [[nodiscard]] bool configured() const noexcept { return !max_net.empty(); }
};

// Does `inst` count towards the underlying its base names? Options do not.
[[nodiscard]] constexpr bool counts_toward_underlying(const Instrument& inst) noexcept {
  return inst.asset_class != AssetClass::Option && !inst.coin_quoted();
}

// `qty_raw` contracts of `inst` in base units (raw Qty): at `mark` for an inverse contract, which
// fails (returns false) without a positive mark; a linear one needs none.
[[nodiscard]] constexpr bool to_base_units(const Instrument& inst,
                                           std::int64_t qty_raw,
                                           Price mark,
                                           std::int64_t& out) noexcept {
  if (qty_raw == 0) {
    out = 0;
    return true;
  }
  if (inst.inverse()) {
    if (!mark.is_positive()) return false;
    out = static_cast<std::int64_t>(static_cast<Int128>(qty_raw) * inst.contract_multiplier.raw /
                                    mark.raw);
    return true;
  }
  out = inst.contract_multiplier == Qty::from_int(1)
            ? qty_raw
            : mul_raw(Qty::from_raw(qty_raw), inst.contract_multiplier);
  return true;
}

// The limit on one order: `net` is the underlying's position now, `worst` the position with every
// open order on the order's side and the order itself filled (base units, raw). Like max_position,
// an order is refused only when it takes |worst| past the limit and further from zero than the
// position is now, so an order that brings the underlying back towards zero always passes.
[[nodiscard]] constexpr bool underlying_exceeds(std::int64_t max_net,
                                                std::int64_t net,
                                                std::int64_t worst) noexcept {
  const std::int64_t abs_worst = worst < 0 ? -worst : worst;
  const std::int64_t abs_net = net < 0 ? -net : net;
  return max_net > 0 && abs_worst > max_net && abs_worst > abs_net;
}

// Inserts `id` at the end of underlying `u`'s members (the CSR arrays of UnderlyingPlan and
// RiskEngine).
inline bool add_underlying_member(FixedArray<std::uint8_t>& of,
                                  FixedArray<InstrumentId>& members,
                                  std::array<std::uint32_t, kMaxUnderlyings + 1>& begin,
                                  std::size_t count,
                                  InstrumentId id,
                                  std::size_t u) noexcept {
  if (u >= count || id.value >= of.size() || of[id.value] != 0) return false;
  const std::uint32_t total = begin[count];
  if (total >= members.size()) return false;
  const std::uint32_t at = begin[u + 1];
  for (std::uint32_t k = total; k > at; --k) members[k] = members[k - 1];
  members[at] = id;
  for (std::size_t w = u + 1; w <= count; ++w) ++begin[w];
  of[id.value] = static_cast<std::uint8_t>(u + 1);
  return true;
}

struct UnderlyingPlan {
  // The key of [risk.underlying."*"]: every base asset no other table names is an underlying of its
  // own with that max_net, the session's instruments' at start and a listed one's as it is listed.
  static constexpr std::string_view kWildcard = "*";

  std::uint8_t count = 0;  // configured underlyings, and those the wildcard made
  std::array<UnderlyingName, kMaxUnderlyings> names{};
  std::array<Qty, kMaxUnderlyings> max_net{};  // base units; 0: tracked, no limit
  // 1 + the underlying of each instrument; 0: none.
  FixedArray<std::uint8_t> of{max_instruments()};
  // The instruments of underlying u are members[begin[u] .. begin[u + 1]).
  FixedArray<InstrumentId> members{max_instruments()};
  std::array<std::uint32_t, kMaxUnderlyings + 1> begin{};
  bool wildcard = false;  // [risk.underlying."*"]
  Qty wildcard_max{};

  // An underlying may count instruments: one is configured, or the wildcard may make one.
  [[nodiscard]] bool tracks() const noexcept { return count > 0 || wildcard; }

  [[nodiscard]] bool active() const noexcept { return count > 0; }
  // The underlying `id` counts towards, or -1.
  [[nodiscard]] int underlying_of(InstrumentId id) const noexcept {
    return id.value < of.size() ? static_cast<int>(of[id.value]) - 1 : -1;
  }
  [[nodiscard]] std::span<const InstrumentId> instruments(std::size_t u) const noexcept {
    return u < count ? std::span<const InstrumentId>(members.data() + begin[u],
                                                     members.data() + begin[u + 1])
                     : std::span<const InstrumentId>{};
  }
  // The index of the underlying `name` (case-insensitive), or -1.
  [[nodiscard]] int find(std::string_view name) const noexcept;
  // The underlying an instrument listed while the session runs counts towards: the one named by
  // its base, unless it does not count (an option); -1: none.
  [[nodiscard]] int underlying_for(const Instrument& inst) const noexcept {
    return counts_toward_underlying(inst) ? find(inst.base.view()) : -1;
  }
  // As underlying_for(), and with the wildcard a base no underlying names yet becomes the next
  // underlying, with no instrument yet and the wildcard's max_net. -1: none (it does not count,
  // has no base, or every underlying is taken).
  int place(const Instrument& inst) noexcept {
    if (!counts_toward_underlying(inst)) return -1;
    if (const int u = find(inst.base.view()); u >= 0) return u;
    if (!wildcard || inst.base.empty() || inst.base.size() > UnderlyingName::kCapacity ||
        count >= kMaxUnderlyings)
      return -1;
    const std::uint8_t u = count++;
    names[u] = UnderlyingName(inst.base.view());
    max_net[u] = wildcard_max;
    begin[u + 1U] = begin[u];
    return u;
  }
  // `id` counts towards underlying `u` from now on (an instrument listed while the session runs).
  // False: no room, or it counts already.
  bool add(InstrumentId id, std::size_t u) noexcept {
    return add_underlying_member(of, members, begin, count, id, u);
  }
};

// Builds the plan for `table`. Every configured underlying needs an instrument of the table whose
// base it is and that counts (not an option); `section` names the configuration section in the
// error ("risk" or "gateway"). An unconfigured spec gives an inactive plan.
[[nodiscard]] Result<UnderlyingPlan, std::string> build_underlying_plan(
    const InstrumentTable& table, const UnderlyingSpec& spec, std::string_view section = "risk");

}  // namespace fastmm
