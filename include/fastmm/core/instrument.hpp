#pragma once
// Instrument: the single definition of a tradable contract (5.3 / 5.15). 128 bytes: the
// first cache line holds everything the hot path reads (tick, lot, limits, multiplier),
// the second holds cold reference data (symbol, expiry, strike).
//
// All asset-class differences live here (contract_multiplier, option fields) so strategies
// never branch on asset class; they call inst.notional()/pnl_per_tick().
#include "fastmm/core/capacity.hpp"
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/enums.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/fixed_string.hpp"
#include "fastmm/core/result.hpp"
#include "fastmm/core/strong_id.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include <vector>

namespace fastmm {

using Symbol = FixedString<20>;

struct alignas(kCacheLine) Instrument {
  enum Flags : std::uint8_t {
    kEnabled = 1U << 0,
    // Priced in one currency and settled in another (Deribit's BTC perpetual: USD against BTC):
    // notional is qty * multiplier / price and PnL moves with 1 / price, in the base coin.
    kInverse = 1U << 1,
    kReduceOnlySupported = 1U << 2,
    // An option whose premium is in its underlying coin (Deribit's BTC options, 0.0065 BTC): its
    // model value is the USD price divided by the forward. Valued linearly in that premium; not
    // kInverse.
    kCoinQuoted = 1U << 3,
  };

  // ---- hot line (64 bytes) -------------------------------------------------------------
  InstrumentId id{};                           // 4
  VenueId venue{};                             // 1
  AssetClass asset_class{};                    // 1
  std::uint8_t flags = 0;                      // 1
  std::uint8_t price_decimals = 8;             // 1  venue formatting hint
  Price tick{};                                // 8
  Qty lot{};                                   // 8
  Qty min_qty{};                               // 8
  Qty max_qty{};                               // 8
  Notional min_notional{};                     // 8
  Qty contract_multiplier = Qty::from_int(1);  // 8   units of underlying per contract
  Notional max_notional{};                     // 8 -> 64
  // ---- cold line (64 bytes) ------------------------------------------------------------
  std::int64_t expiry_ns = 0;  // 8   (0 = perpetual / spot)
  Price strike{};              // 8 -> 16
  Symbol symbol{};             // 21
  FixedString<8> base{};       // 9
  FixedString<8> quote{};      // 9 -> 55
  // Byte 119 (the cold line's 55): option_type in the low nibble and, from journal format 6, the
  // trading status in the high one (zero, Trading, in older journals: their byte 119 is
  // option_type, at most 2).
  OptionType option_type : 4 = OptionType::None;  // 119, low nibble
  // Whether the venue takes orders on it: the venue's at start-up, then each InstrumentRulesMsg's.
  TradingStatus status : 4 = TradingStatus::Trading;  // 119, high nibble -> 56
  std::uint8_t cold_pad_[8] = {};                     // -> 64

  [[nodiscard]] constexpr bool enabled() const noexcept { return (flags & kEnabled) != 0; }
  [[nodiscard]] constexpr bool inverse() const noexcept { return (flags & kInverse) != 0; }
  [[nodiscard]] constexpr bool coin_quoted() const noexcept { return (flags & kCoinQuoted) != 0; }
  [[nodiscard]] constexpr bool trading() const noexcept { return status == TradingStatus::Trading; }

  // Passive rounding: bids down, asks up.
  [[nodiscard]] constexpr Price round_price(Price p, Side side) const noexcept {
    return round_to_tick(p, tick, side);
  }
  [[nodiscard]] constexpr Qty round_qty(Qty q) const noexcept { return round_to_lot(q, lot); }
  // n ticks as a price distance (tick * n).
  [[nodiscard]] constexpr Price ticks(std::int64_t n) const noexcept { return tick * n; }
  [[nodiscard]] constexpr bool valid_price(Price p) const noexcept {
    return p.is_positive() && on_tick(p, tick);
  }
  [[nodiscard]] constexpr bool valid_qty(Qty q) const noexcept {
    return q.is_positive() && on_lot(q, lot) && q >= min_qty && (max_qty.is_zero() || q <= max_qty);
  }
  // Notional in the settlement currency: price * qty * multiplier for a linear contract, and
  // qty * multiplier / price (base coin) for an inverse one, whose contract size is quoted in the
  // quote currency. Zero for an inverse contract at a non-positive price.
  [[nodiscard]] constexpr Notional notional(Price p, Qty q) const noexcept {
    if (inverse()) {
      if (!p.is_positive()) return Notional{};
      return Notional::from_raw(
          static_cast<std::int64_t>(static_cast<Int128>(q.raw) * contract_multiplier.raw / p.raw));
    }
    const Notional n = mul(p, q);
    if (contract_multiplier == Qty::from_int(1)) return n;
    return Notional::from_raw(mul_raw(n, contract_multiplier));
  }
  // PnL change (settlement ccy) for one tick move on one contract. An inverse contract's tick
  // value depends on the price (multiplier * tick / price^2), so this is zero for one: use
  // inverse_pnl() instead.
  [[nodiscard]] constexpr Notional pnl_per_tick() const noexcept {
    if (inverse()) return Notional{};
    return Notional::from_raw(mul_raw(tick, contract_multiplier));
  }
  // PnL in the base coin of moving `qty` contracts from `from` to `to`:
  // qty * multiplier * (1/from - 1/to). Zero unless both prices are positive.
  [[nodiscard]] constexpr Notional inverse_pnl(Price from, Price to, Qty qty) const noexcept {
    if (!from.is_positive() || !to.is_positive()) return Notional{};
    const Int128 num = static_cast<Int128>(qty.raw) * contract_multiplier.raw * (to.raw - from.raw);
    const Int128 den = static_cast<Int128>(from.raw) * to.raw;
    return Notional::from_raw(static_cast<std::int64_t>(num / den));
  }
  // The currency PnL, fees and notional are denominated in: the base coin for an inverse
  // contract, the quote currency otherwise. Empty when the instrument does not name it.
  [[nodiscard]] constexpr std::string_view settlement_ccy() const noexcept {
    return inverse() ? base.view() : quote.view();
  }
  [[nodiscard]] constexpr bool is_derivative() const noexcept {
    return asset_class == AssetClass::Perpetual || asset_class == AssetClass::Future ||
           asset_class == AssetClass::Option;
  }
};
static_assert(sizeof(Instrument) == 128 && offsetof(Instrument, cold_pad_) == 120);
static_assert(alignof(Instrument) == 64);
static_assert(std::is_trivially_copyable_v<Instrument>);

// Instruments do not all settle in the same currency: an inverse contract settles in its base
// coin, a linear one in its quote currency. PnL totals and [risk] max_loss are one currency-less
// Notional, so a table that mixes them adds unrelated numbers; callers refuse such a table (see
// docs/explanation/risk-model.md).
struct SettlementMix {
  const Instrument* first = nullptr;  // first enabled instrument
  const Instrument* other = nullptr;  // first enabled instrument that settles in another currency
  [[nodiscard]] bool mixed() const noexcept { return other != nullptr; }
};

enum class InstrumentError : std::uint8_t {
  TableFull,
  DuplicateSymbol,
  InvalidTick,
  InvalidLot,
  EmptySymbol,
};

// Dense-by-id table built at startup; symbol lookup is a sorted array keyed by (venue, symbol).
// Ids are the insertion index. Adding an instrument raises the process's capacity to the table's
// size (core/capacity.hpp), so the components built for the table have room for every id in it.
class InstrumentTable {
 public:
  struct Key {
    VenueId venue;
    Symbol symbol;
    constexpr auto operator<=>(const Key&) const noexcept = default;
  };

  InstrumentTable() = default;
  // A table that refuses (TableFull) more than `capacity` instruments.
  explicit InstrumentTable(std::size_t capacity) noexcept
      : capacity_(std::min(capacity, kInstrumentLimit)) {}

  // Start-up only: the arrays grow as instruments are added.
  Result<InstrumentId, InstrumentError> add(const Instrument& inst) noexcept {
    if (inst.symbol.empty()) return fail(InstrumentError::EmptySymbol);
    if (!inst.tick.is_positive()) return fail(InstrumentError::InvalidTick);
    if (!inst.lot.is_positive()) return fail(InstrumentError::InvalidLot);
    if (by_id_.size() >= capacity_) return fail(InstrumentError::TableFull);
    const InstrumentId id{static_cast<std::uint32_t>(by_id_.size())};
    const Key key{inst.venue, inst.symbol};
    const auto at = std::lower_bound(
        by_symbol_.begin(), by_symbol_.end(), key, [](const Entry& e, const Key& k) {
          return e.key < k;
        });
    if (at != by_symbol_.end() && at->key == key) return fail(InstrumentError::DuplicateSymbol);
    by_symbol_.insert(at, Entry{key, id});
    by_id_.push_back(inst);
    by_id_.back().id = id;
    reserve_instruments(by_id_.size());
    return id;
  }

  [[nodiscard]] std::size_t size() const noexcept { return by_id_.size(); }
  // The most instruments add() takes.
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] bool contains(InstrumentId id) const noexcept { return id.value < by_id_.size(); }
  [[nodiscard]] const Instrument& get(InstrumentId id) const noexcept {
    FASTMM_ASSERT(contains(id));
    return by_id_[id.value];
  }
  [[nodiscard]] Instrument& get(InstrumentId id) noexcept {
    FASTMM_ASSERT(contains(id));
    return by_id_[id.value];
  }
  [[nodiscard]] const Instrument& operator[](InstrumentId id) const noexcept { return get(id); }
  [[nodiscard]] const Instrument* find(VenueId venue, std::string_view symbol) const noexcept {
    const Key key{venue, Symbol(symbol)};
    const auto at = std::lower_bound(
        by_symbol_.begin(), by_symbol_.end(), key, [](const Entry& e, const Key& k) {
          return e.key < k;
        });
    return at != by_symbol_.end() && at->key == key ? &by_id_[at->id.value] : nullptr;
  }
  [[nodiscard]] const Instrument* begin() const noexcept { return by_id_.data(); }
  [[nodiscard]] const Instrument* end() const noexcept { return by_id_.data() + by_id_.size(); }
  [[nodiscard]] const Instrument* data() const noexcept { return by_id_.data(); }
  // Two instruments settle alike when they name the same settlement currency, linear or inverse
  // (Deribit's inverse BTC-PERPETUAL and its BTC-quoted options both settle in BTC); an unnamed
  // currency only matches another unnamed one of the same kind.
  [[nodiscard]] SettlementMix settlement_mix() const noexcept {
    SettlementMix m;
    for (const Instrument& inst : *this) {
      if (!inst.enabled()) continue;
      if (m.first == nullptr) {
        m.first = &inst;
      } else if (inst.settlement_ccy() != m.first->settlement_ccy() ||
                 (inst.settlement_ccy().empty() && inst.inverse() != m.first->inverse())) {
        m.other = &inst;
        break;
      }
    }
    return m;
  }
  void clear() noexcept {
    by_id_.clear();
    by_symbol_.clear();
  }

 private:
  struct Entry {
    Key key;
    InstrumentId id;
  };
  std::size_t capacity_ = kInstrumentLimit;
  std::vector<Instrument> by_id_;
  std::vector<Entry> by_symbol_;  // sorted by key
};

}  // namespace fastmm
