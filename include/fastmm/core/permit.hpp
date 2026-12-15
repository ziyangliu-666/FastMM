#pragma once
// The permit table: one answer to "may this instrument quote, and may its orders add to the
// position", where the engine had a field and a test per mechanism.
//
// A permit is one of four levels, loosest first: Quote (nothing in the way), Hold (no new quote and
// no requote; what rests stays), ReduceOnly (an order that takes the position away from zero is
// refused) and Pull (no quote; the scope's quotes are cancelled when the pull begins). Each
// mechanism is a holder (PermitHolder) that holds one level over a scope: the session, a venue (the
// instruments whose venue it is) or one instrument. A holder holds at most one level per scope;
// setting Quote releases it.
//
// The table keeps, per instrument, the levels some holder holds over it through any of the three
// scopes, as one byte (kHoldBit, kReduceBit, kPullBit), recomputed when a holder changes, never on
// read. The hot path reads that byte: quoting is blocked while Hold or Pull is in it, risk refuses
// an adding order while ReduceOnly is. The levels are kept apart rather than as their maximum
// because Pull and ReduceOnly answer different questions: a pulled instrument's strategy may still
// send an order that adds (a hedge), a reduce-only one may still quote the side that reduces.
//
// What blocks a side for the status file (core/quote_diag.hpp) is the blocker(): the holder of the
// tightest level, the first in PermitHolder's order among equals, and the scope it holds it over.
//
// Engine thread only. Changing a holder is O(instruments) for the session and a venue, O(1) for an
// instrument, and never allocates; the table is sized once, for every instrument the session may
// list.
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/strong_id.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace fastmm {

enum class Permit : std::uint8_t { Quote = 0, Hold = 1, ReduceOnly = 2, Pull = 3 };

// Who holds a permit. The order is the order the status file reports blockers in, among holders of
// one level.
enum class PermitHolder : std::uint8_t {
  Kill = 0,      // Pull: the kill switch (session), a venue's kill switch (venue)
  Operator,      // Pull: fastmm-ctl pull, a flatten, [engine] quoting_enabled = false
  Lease,         // Pull: the sentinel's lease is not held (ControlCommand::Lease)
  Params,        // Pull: no parameter update within max_param_age_ms
  Input,         // Pull or Hold: an [[inputs]] key went stale (on_stale; core/input_service.hpp)
  Status,        // Pull: the venue does not trade the instrument (Instrument::status)
  Tier,          // Pull: the instrument's tier takes no orders (Tier::Known, Tier::Watched)
  Window,        // Pull: an open [[windows]] window with action = "pull"
  HandOver,      // Hold: the session handed its orders to a successor
  Reconcile,     // Hold: a venue's orders are being reconciled, or not yet since the start
  ReduceOnly,    // ReduceOnly: fastmm-ctl reduce-only, [risk] reduce_only
  WindowReduce,  // ReduceOnly: an open [[windows]] window with action = "reduce_only"
  Retire,        // ReduceOnly: the instrument is being retired (ctx.retire, an expiry)
  StatusReduce,  // ReduceOnly: the venue takes only reducing orders (TradingStatus::ReduceOnly)
  Strategy,      // any: the strategy's own (ctx.set_permit)
};
inline constexpr std::size_t kPermitHolders = 15;
static_assert(static_cast<std::size_t>(PermitHolder::Strategy) + 1 == kPermitHolders);

[[nodiscard]] constexpr std::string_view to_string(PermitHolder h) noexcept {
  switch (h) {
    case PermitHolder::Kill:
      return "kill";
    case PermitHolder::Operator:
      return "operator";
    case PermitHolder::Lease:
      return "lease";
    case PermitHolder::Params:
      return "params";
    case PermitHolder::Input:
      return "input";
    case PermitHolder::Status:
      return "status";
    case PermitHolder::Tier:
      return "tier";
    case PermitHolder::Window:
      return "window";
    case PermitHolder::HandOver:
      return "hand_over";
    case PermitHolder::Reconcile:
      return "reconcile";
    case PermitHolder::ReduceOnly:
      return "reduce_only";
    case PermitHolder::WindowReduce:
      return "window_reduce_only";
    case PermitHolder::Retire:
      return "retire";
    case PermitHolder::StatusReduce:
      return "status_reduce_only";
    case PermitHolder::Strategy:
      return "strategy";
  }
  return "?";
}
[[nodiscard]] constexpr std::string_view to_string(Permit p) noexcept {
  switch (p) {
    case Permit::Quote:
      return "quote";
    case Permit::Hold:
      return "hold";
    case Permit::ReduceOnly:
      return "reduce_only";
    case Permit::Pull:
      return "pull";
  }
  return "?";
}

enum class PermitScope : std::uint8_t { Session = 0, Venue = 1, Instrument = 2 };

class PermitTable {
 public:
  // The effective byte's bits, one per level above Quote.
  static constexpr std::uint8_t kHoldBit = 1;
  static constexpr std::uint8_t kReduceBit = 2;
  static constexpr std::uint8_t kPullBit = 4;
  static constexpr std::uint8_t kNoQuote = kHoldBit | kPullBit;
  using HolderMask = std::uint16_t;
  static_assert(kPermitHolders <= 16, "a HolderMask has a bit per holder");
  [[nodiscard]] static constexpr HolderMask bit(PermitHolder h) noexcept {
    return static_cast<HolderMask>(1U << static_cast<unsigned>(h));
  }

  struct Blocker {
    Permit level = Permit::Quote;
    PermitHolder holder = PermitHolder::Kill;
    PermitScope scope = PermitScope::Session;
  };

  PermitTable() : PermitTable(0) {}
  // Room for instrument ids below `instruments`.
  explicit PermitTable(std::size_t instruments)
      : cold_(std::make_unique<Cold>(instruments)), cell_(cold_->cells.data()) {}

  // The instrument trades on `venue`: the session's and the venue's holders apply to it from now.
  FASTMM_NOINLINE void place(InstrumentId id, VenueId venue) noexcept {
    Cold& c = *cold_;
    if (id.value >= c.cells.size()) return;
    cell_[id.value].venue = venue.value;
    cell_[id.value].eff |= kPlaced;
    if (id.value >= c.placed) c.placed = id.value + 1U;
    refresh(id.value);
  }

  // `holder` holds `level` over the scope from now (Quote: releases it). True when that changed
  // what the holder holds there.
  FASTMM_NOINLINE bool set(PermitHolder holder, Permit level) noexcept {
    Cold& c = *cold_;
    if (!assign(c.session, holder, level)) return false;
    session_eff_ = levels(c.session);
    for (std::uint32_t i = 0; i < c.placed; ++i) refresh(i);
    return true;
  }
  FASTMM_NOINLINE bool set(PermitHolder holder, Permit level, VenueId v) noexcept {
    Cold& c = *cold_;
    if (v.value >= kMaxVenues) return false;
    if (!assign(c.venues[v.value], holder, level)) return false;
    for (std::uint32_t i = 0; i < c.placed; ++i) {
      if (cell_[i].venue == v.value) refresh(i);
    }
    return true;
  }
  FASTMM_NOINLINE bool set(PermitHolder holder, Permit level, InstrumentId id) noexcept {
    Cold& c = *cold_;
    if (id.value >= c.cells.size()) return false;
    Masks& m = c.insts[id.value];
    if (!assign(m, holder, level)) return false;
    cell_[id.value].own = static_cast<HolderMask>(m[0] | m[1] | m[2]);
    refresh(id.value);
    return true;
  }
  // Releases what `holder` holds over every venue and every instrument (not the session).
  FASTMM_NOINLINE void release_scoped(PermitHolder holder) noexcept {
    const Cold& c = *cold_;
    for (std::size_t v = 0; v < kMaxVenues; ++v) {
      if (holder_level(c.venues[v], holder) != Permit::Quote)
        static_cast<void>(set(holder, Permit::Quote, VenueId{static_cast<std::uint8_t>(v)}));
    }
    for (std::uint32_t i = 0; i < c.placed; ++i) {
      if (holder_level(c.insts[i], holder) != Permit::Quote)
        static_cast<void>(set(holder, Permit::Quote, InstrumentId{i}));
    }
  }

  // ---- reads ---------------------------------------------------------------------------------
  [[nodiscard]] std::size_t capacity() const noexcept { return cold_->cells.size(); }
  // The levels held over the session alone, and over the instrument through any scope.
  [[nodiscard]] std::uint8_t session() const noexcept { return session_eff_; }
  // The hot reads: the caller checks the id.
  [[nodiscard]] std::uint8_t effective(InstrumentId id) const noexcept {
    return static_cast<std::uint8_t>(cell_[id.value].eff & ~kPlaced);
  }
  [[nodiscard]] bool quotes(InstrumentId id) const noexcept {
    return (cell_[id.value].eff & kNoQuote) == 0;
  }
  [[nodiscard]] bool reduce_only_unchecked(InstrumentId id) const noexcept {
    return (cell_[id.value].eff & kReduceBit) != 0;
  }
  // The holders in `mask` that hold anything over the instrument itself (its own scope only).
  [[nodiscard]] HolderMask held_own(InstrumentId id, HolderMask mask) const noexcept {
    return static_cast<HolderMask>(cell_[id.value].own & mask);
  }
  [[nodiscard]] bool reduce_only(InstrumentId id) const noexcept {
    return id.value < capacity() && reduce_only_unchecked(id);
  }
  // What `holder` holds over the scope.
  [[nodiscard]] Permit held(PermitHolder holder) const noexcept {
    return holder_level(cold_->session, holder);
  }
  [[nodiscard]] Permit held(PermitHolder holder, VenueId v) const noexcept {
    return v.value < kMaxVenues ? holder_level(cold_->venues[v.value], holder) : Permit::Quote;
  }
  [[nodiscard]] Permit held(PermitHolder holder, InstrumentId id) const noexcept {
    return id.value < capacity() ? holder_level(cold_->insts[id.value], holder) : Permit::Quote;
  }
  // The venues over which `holder` holds anything.
  [[nodiscard]] VenueMask venues_held(PermitHolder holder) const noexcept {
    VenueMask out = 0;
    for (std::size_t v = 0; v < kMaxVenues; ++v) {
      if (holder_level(cold_->venues[v], holder) != Permit::Quote) out |= VenueMask{1} << v;
    }
    return out;
  }
  // Instruments ReduceOnly holds, through any scope.
  [[nodiscard]] std::uint32_t reduce_count() const noexcept { return reduce_count_; }

  // The tightest level over the instrument that blocks quoting (Pull, then Hold) and who holds it;
  // level Quote when nothing does. ReduceOnly is not a blocker: the side that reduces may quote.
  [[nodiscard]] Blocker blocker(InstrumentId id) const noexcept {
    Blocker b;
    if (id.value >= capacity()) return b;
    const Cold& c = *cold_;
    const std::uint8_t v = cell_[id.value].venue;
    for (const Permit level : {Permit::Pull, Permit::Hold}) {
      const std::size_t k = static_cast<std::size_t>(level) - 1;
      const HolderMask s = c.session[k];
      const HolderMask ve = v < kMaxVenues ? c.venues[v][k] : 0;
      const HolderMask in = c.insts[id.value][k];
      const HolderMask all = static_cast<HolderMask>(s | ve | in);
      if (all == 0) continue;
      const auto first = static_cast<unsigned>(__builtin_ctz(all));
      const HolderMask f = static_cast<HolderMask>(1U << first);
      b.level = level;
      b.holder = static_cast<PermitHolder>(first);
      b.scope = (s & f) != 0    ? PermitScope::Session
                : (ve & f) != 0 ? PermitScope::Venue
                                : PermitScope::Instrument;
      return b;
    }
    return b;
  }

 private:
  // In a cell's eff: the instrument was placed (its venue may be any id, the invalid one included).
  static constexpr std::uint8_t kPlaced = 0x80;
  // A scope's holders, a mask per level above Quote (index level - 1).
  using Masks = std::array<HolderMask, 3>;
  // An instrument's word the hot path reads: the levels over it through any scope, its venue, and
  // the union of its own scope's holders.
  struct Cell {
    std::uint8_t eff;
    std::uint8_t venue;
    HolderMask own;
  };
  static_assert(sizeof(Cell) == 4);
  // Everything the hot path does not read, away from the engine's hot flags.
  struct Cold {
    explicit Cold(std::size_t n) : cells(n, Cell{0, 0, 0}), venues(kMaxVenues), insts(n) {}
    FixedArray<Cell> cells;
    Masks session{};
    FixedArray<Masks> venues;
    FixedArray<Masks> insts;
    std::uint32_t placed = 0;  // ids below it may be placed
  };

  [[nodiscard]] static Permit holder_level(const Masks& m, PermitHolder h) noexcept {
    for (std::size_t k = 3; k-- > 0;) {
      if ((m[k] & bit(h)) != 0) return static_cast<Permit>(k + 1);
    }
    return Permit::Quote;
  }
  static bool assign(Masks& m, PermitHolder h, Permit level) noexcept {
    if (holder_level(m, h) == level) return false;
    for (HolderMask& x : m) x = static_cast<HolderMask>(x & ~bit(h));
    if (level != Permit::Quote) {
      HolderMask& x = m[static_cast<std::size_t>(level) - 1];
      x = static_cast<HolderMask>(x | bit(h));
    }
    return true;
  }
  [[nodiscard]] static std::uint8_t levels(const Masks& m) noexcept {
    return static_cast<std::uint8_t>((m[0] != 0 ? kHoldBit : 0) | (m[1] != 0 ? kReduceBit : 0) |
                                     (m[2] != 0 ? kPullBit : 0));
  }
  void refresh(std::uint32_t i) noexcept {
    const Cold& k = *cold_;
    Cell& c = cell_[i];
    if ((c.eff & kPlaced) == 0) return;
    const std::uint8_t was = c.eff;
    const std::uint8_t now =
        static_cast<std::uint8_t>(kPlaced | session_eff_ | levels(k.insts[i]) |
                                  (c.venue < kMaxVenues ? levels(k.venues[c.venue]) : 0));
    c.eff = now;
    if (((was ^ now) & kReduceBit) != 0) {
      if ((now & kReduceBit) != 0) {
        ++reduce_count_;
      } else {
        --reduce_count_;
      }
    }
  }

  std::unique_ptr<Cold> cold_;
  // The hot part: 24 bytes an engine keeps among its hot flags.
  Cell* cell_;
  std::uint32_t reduce_count_ = 0;
  std::uint8_t session_eff_ = 0;
};

}  // namespace fastmm
