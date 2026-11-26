#pragma once
// SymbolTable (6.2): venue symbol <-> InstrumentId. Built at startup from the InstrumentTable; one
// thread may add to it afterwards (the engine's, as instruments are listed while the session runs)
// while the net threads read it without locks: an entry is written whole, then published with a
// release store of its `used` / `valid` flag, which a reader loads with acquire. Nothing is ever
// removed or moved.
//
// Lookup is an open-addressing table keyed by (VenueId, FNV-1a of the upper-cased symbol);
// venues differ in case (Binance streams are lowercase, REST/user-data payloads uppercase,
// Bybit always uppercase) so the canonical key is uppercase and lookups fold case on the fly
// without allocating.
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/strong_id.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace fastmm::venues {

[[nodiscard]] constexpr char ascii_upper(char c) noexcept {
  return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c;
}
[[nodiscard]] constexpr char ascii_lower(char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
}

// FNV-1a over the upper-cased bytes.
[[nodiscard]] constexpr std::uint64_t symbol_hash(std::string_view s) noexcept {
  std::uint64_t h = 14695981039346656037ULL;
  for (char c : s) {
    h ^= static_cast<std::uint8_t>(ascii_upper(c));
    h *= 1099511628211ULL;
  }
  return h;
}

[[nodiscard]] constexpr bool iequals_symbol(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (ascii_upper(a[i]) != ascii_upper(b[i])) return false;
  }
  return true;
}

class SymbolTable {
 public:
  // Room for the process's instrument capacity (core/capacity.hpp), with 4 hash slots per
  // instrument: a load factor of at most 0.25.
  SymbolTable()
      : slots_(std::bit_ceil(4 * max_instruments())),
        by_id_(max_instruments()),
        mask_(slots_.size() - 1) {}

  // Before any reader.
  void clear() noexcept {
    for (Slot& s : slots_) s = Slot{};
    for (Entry& e : by_id_) e = Entry{};
    count_.store(0, std::memory_order_relaxed);
  }

  // Registers every instrument of the table. Returns false on a duplicate (venue, symbol)
  // pair or if the symbol is empty; the table is then partially filled and must be cleared.
  bool build(const InstrumentTable& instruments) noexcept {
    clear();
    for (const Instrument& inst : instruments) {
      if (!add(inst.id, inst.venue, inst.symbol.view())) return false;
    }
    return true;
  }

  // One writer at a time; readers on other threads see the entry whole or not at all.
  bool add(InstrumentId id, VenueId venue, std::string_view symbol) noexcept {
    if (symbol.empty() || symbol.size() > Symbol::kCapacity || id.value >= by_id_.size())
      return false;
    if (find(venue, symbol).valid() || flag(by_id_[id.value].valid)) return false;
    const std::size_t n = count_.load(std::memory_order_relaxed);
    if (n >= by_id_.size()) return false;
    const std::uint64_t h = symbol_hash(symbol);
    std::size_t i = static_cast<std::size_t>(h) & mask_;
    while (flag(slots_[i].used)) i = (i + 1) & mask_;
    Entry& e = by_id_[id.value];
    e.venue = venue;
    e.upper.clear();
    e.lower.clear();
    for (std::size_t k = 0; k < symbol.size(); ++k) {
      e.upper.push_back(ascii_upper(symbol[k]));
      e.lower.push_back(ascii_lower(symbol[k]));
    }
    publish(e.valid);
    Slot& slot = slots_[i];
    slot.hash = h;
    slot.id = id;
    slot.venue = venue;
    publish(slot.used);
    count_.store(n + 1, std::memory_order_release);
    return true;
  }

  // Case-insensitive lookup; invalid id when unknown. Hot path: no allocation.
  [[nodiscard]] InstrumentId find(VenueId venue, std::string_view symbol) const noexcept {
    const std::uint64_t h = symbol_hash(symbol);
    std::size_t i = static_cast<std::size_t>(h) & mask_;
    for (std::size_t probes = 0; probes <= mask_; ++probes) {
      const Slot& s = slots_[i];
      if (!flag(s.used)) return InstrumentId::invalid();
      if (s.hash == h && s.venue == venue &&
          iequals_symbol(by_id_[s.id.value].upper.view(), symbol))
        return s.id;
      i = (i + 1) & mask_;
    }
    return InstrumentId::invalid();
  }

  // Canonical (uppercase) venue symbol, e.g. "BTCUSDT"; empty if unknown.
  [[nodiscard]] std::string_view venue_symbol(InstrumentId id) const noexcept {
    return contains(id) ? by_id_[id.value].upper.view() : std::string_view{};
  }
  // Lowercase form used by Binance stream names ("btcusdt@depth@100ms").
  [[nodiscard]] std::string_view lower_symbol(InstrumentId id) const noexcept {
    return contains(id) ? by_id_[id.value].lower.view() : std::string_view{};
  }
  [[nodiscard]] VenueId venue_of(InstrumentId id) const noexcept {
    return contains(id) ? by_id_[id.value].venue : VenueId::invalid();
  }
  [[nodiscard]] bool contains(InstrumentId id) const noexcept {
    return id.value < by_id_.size() && flag(by_id_[id.value].valid);
  }
  [[nodiscard]] std::size_t size() const noexcept { return count_.load(std::memory_order_acquire); }

 private:
  struct Slot {
    std::uint64_t hash = 0;
    InstrumentId id{};
    VenueId venue{};
    bool used = false;
  };
  struct Entry {
    Symbol upper{};
    Symbol lower{};
    VenueId venue{};
    bool valid = false;
  };
  // x86: a plain load and a plain store.
  [[nodiscard]] static bool flag(const bool& b) noexcept {
    return std::atomic_ref<bool>(const_cast<bool&>(b)).load(std::memory_order_acquire);
  }
  static void publish(bool& b) noexcept {
    std::atomic_ref<bool>(b).store(true, std::memory_order_release);
  }

  FixedArray<Slot> slots_;
  FixedArray<Entry> by_id_;
  std::size_t mask_;
  std::atomic<std::size_t> count_{0};
};

}  // namespace fastmm::venues
