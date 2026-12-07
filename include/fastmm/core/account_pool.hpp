#pragma once
// PoolPlan: several exchange accounts behind one venue ([venues.<member>] pool_of = "<primary>").
//
// A venue's instruments, books, tickers and positions belong to its primary; the members are
// further accounts on the same exchange that take orders for those instruments, each with its own
// keys, balances and order-count windows. The engine routes a new order to one member
// (NewOrderRequest::account, else by balance and remaining window), the order keeps the member it
// went to, and every event of it carries that member's venue id. A member has no instruments of
// its own and no market data.
//
// Built by Config::pool_plan() from the configuration and carried in EngineConfig::pools and
// sim::SimTransportConfig::pools; a configuration without pools leaves it inactive.
#include "fastmm/core/strong_id.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace fastmm {

// The accounts of one pool, the primary first (StrategyContext::pool). A pool can hold every
// account a session has (kMaxVenues): 64 bytes.
struct PoolMembers {
  static constexpr std::size_t kMax = kMaxVenues;
  std::array<VenueId, kMax> venue{};
  std::uint8_t count = 0;

  [[nodiscard]] std::size_t size() const noexcept { return count; }
  [[nodiscard]] bool empty() const noexcept { return count == 0; }
  [[nodiscard]] const VenueId* begin() const noexcept { return venue.data(); }
  [[nodiscard]] const VenueId* end() const noexcept { return venue.data() + count; }
  [[nodiscard]] VenueId operator[](std::size_t i) const noexcept { return venue[i]; }
  [[nodiscard]] bool contains(VenueId v) const noexcept {
    for (std::size_t i = 0; i < count; ++i) {
      if (venue[i] == v) return true;
    }
    return false;
  }
};

static_assert(sizeof(PoolMembers) == 64);

// Each of `N` venues a pool of its own.
template <std::size_t N>
constexpr std::array<PoolMembers, N> pool_alone() noexcept {
  std::array<PoolMembers, N> t{};
  for (std::size_t v = 0; v < N; ++v) {
    t[v].venue[0] = VenueId{static_cast<std::uint8_t>(v)};
    t[v].count = 1;
  }
  return t;
}

struct PoolPlan {
  static constexpr std::size_t kVenues = kMaxVenues;
  static constexpr std::size_t kMaxMembers = PoolMembers::kMax;  // primary included
  using Table = std::array<PoolMembers, kVenues>;

  // primary_of[v]: the primary of member v; invalid where v is not a member.
  std::array<VenueId, kVenues> primary_of{};
  bool active = false;

  PoolPlan() = default;
  PoolPlan(const PoolPlan& o)
      : primary_of(o.primary_of),
        active(o.active),
        by_primary_(o.by_primary_ ? std::make_unique<Table>(*o.by_primary_) : nullptr) {}
  PoolPlan& operator=(const PoolPlan& o) {
    if (this != &o) *this = PoolPlan(o);
    return *this;
  }
  PoolPlan(PoolPlan&&) noexcept = default;
  PoolPlan& operator=(PoolPlan&&) noexcept = default;
  ~PoolPlan() = default;

  // Makes `member` an account of `primary`'s pool. False when either id is out of range, the two
  // are equal, `member` already belongs to a pool or has members, `primary` is itself a member, or
  // the pool is full.
  bool add(VenueId member, VenueId primary) {
    if (!member.valid() || !primary.valid() || member == primary) return false;
    if (member.value >= kVenues || primary.value >= kVenues) return false;
    if (primary_of[member.value].valid() || primary_of[primary.value].valid()) return false;
    if (members(member).size() > 1) return false;  // a primary cannot join another pool
    if (members(primary).size() >= kMaxMembers) return false;
    if (!by_primary_) by_primary_ = std::make_unique<Table>(kAlone);
    primary_of[member.value] = primary;
    PoolMembers& m = (*by_primary_)[primary.value];
    m = PoolMembers{};
    m.venue[m.count++] = primary;
    for (std::size_t v = 0; v < kVenues; ++v) {
      if (primary_of[v] == primary) m.venue[m.count++] = VenueId{static_cast<std::uint8_t>(v)};
    }
    active = true;
    return true;
  }
  // The venue whose instruments `v` takes orders for: its primary, or `v` itself.
  [[nodiscard]] VenueId primary(VenueId v) const noexcept {
    return v.value < kVenues && primary_of[v.value].valid() ? primary_of[v.value] : v;
  }
  [[nodiscard]] bool is_member(VenueId v) const noexcept {
    return v.value < kVenues && primary_of[v.value].valid();
  }
  // `primary` has members (or is one).
  [[nodiscard]] bool pooled(VenueId primary) const noexcept {
    if (!active || primary.value >= kVenues) return false;
    return primary_of[primary.value].valid() || (*by_primary_)[primary.value].size() > 1;
  }
  // The accounts of `primary`'s pool, `primary` first; just `primary` where it has none; none for
  // an id out of range.
  [[nodiscard]] const PoolMembers& members(VenueId primary) const noexcept {
    static constexpr PoolMembers kNone{};
    if (primary.value >= kVenues) return kNone;
    return by_primary_ ? (*by_primary_)[primary.value] : kAlone[primary.value];
  }
  // The most accounts any pool holds (1 without pools): what a table with a column per account of
  // a pool needs.
  [[nodiscard]] std::size_t widest() const noexcept {
    std::size_t w = 1;
    if (by_primary_) {
      for (const PoolMembers& m : *by_primary_) w = std::max(w, m.size());
    }
    return w;
  }
  // `account` may take orders for `primary`'s instruments: it is the primary or one of its members.
  [[nodiscard]] bool admits(VenueId primary, VenueId account) const noexcept {
    return account == primary || (account.value < kVenues && primary_of[account.value] == primary);
  }

 private:
  static constexpr Table kAlone = pool_alone<kVenues>();
  // by_primary_[p]: the accounts of p's pool in members() order, p first; just p where p has no
  // members. Off the plan, which every engine and simulated venue carries a copy of, and made by
  // the first add(); members() reads one entry and hands out a reference to it.
  std::unique_ptr<Table> by_primary_;
};

// CollateralPlan: the venues whose balances are one ([accounts.<name>] collateral = "unified", or
// [venues.<x>] account and collateral). An exchange account that trades several markets with one
// set of keys is a venue per market here; with unified collateral, as on Bybit's unified account,
// OKX's multi-currency and portfolio margin, Binance's portfolio margin or Hyperliquid's unified
// account, those venues draw on the same rows: a spot buy and a perpetual's margin take from one
// USDT. Each venue of such an account names the account's first venue as its domain; a venue
// with collateral of its own is its own domain. Built by Config::collateral_plan(), carried in
// BalanceConfig::collateral and sim::SimTransportConfig.
struct CollateralPlan {
  // domain[v]: the venue whose rows venue v's balances are; invalid where v keeps its own.
  std::array<VenueId, kMaxVenues> domain{};
  bool active = false;

  // `v` shares the rows of `domain` (the account's first venue).
  bool share(VenueId v, VenueId domain_venue) noexcept {
    if (!v.valid() || !domain_venue.valid() || v.value >= kMaxVenues ||
        domain_venue.value >= kMaxVenues)
      return false;
    if (v != domain_venue) domain[v.value] = domain_venue;
    active = true;
    return true;
  }
  // The venue whose rows `v`'s balances are: its domain, or `v` itself.
  [[nodiscard]] VenueId of(VenueId v) const noexcept {
    return v.value < kMaxVenues && domain[v.value].valid() ? domain[v.value] : v;
  }
  [[nodiscard]] bool same(VenueId a, VenueId b) const noexcept { return of(a) == of(b); }
};

}  // namespace fastmm
