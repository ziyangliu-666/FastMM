#pragma once
// The process's instrument capacity: how many instruments the engine, the risk checks, the
// connectors and the tools around them are built for. Each component reads it once, when it is
// constructed, and sizes its per-instrument tables to it (FixedArray); its bound checks use its own
// sizes from then on, so a component built earlier never sees an index past them.
//
// The capacity only grows: every InstrumentTable raises it to its own size as instruments are added
// (a configuration's [[instruments]], a journal's table, a gateway's reply), so every component
// built after its table has room for each id in it. It starts at kDefaultMaxInstruments, which
// keeps a session of fewer instruments as large as before. Instrument ids are dense from 0 and some
// tables keep them in 16 bits: kInstrumentLimit is the ceiling.
#include <atomic>
#include <cstddef>

namespace fastmm {

inline constexpr std::size_t kInstrumentLimit = std::size_t{1} << 16;
inline constexpr std::size_t kDefaultMaxInstruments = 256;

namespace detail {
inline std::atomic<std::size_t> g_max_instruments{kDefaultMaxInstruments};
}  // namespace detail

// Instruments a component built now has room for: ids [0, max_instruments()).
[[nodiscard]] inline std::size_t max_instruments() noexcept {
  return detail::g_max_instruments.load(std::memory_order_relaxed);
}
// Raises the capacity to at least n (at most kInstrumentLimit); never lowers it.
inline void reserve_instruments(std::size_t n) noexcept {
  n = n < kInstrumentLimit ? n : kInstrumentLimit;
  std::size_t cur = detail::g_max_instruments.load(std::memory_order_relaxed);
  while (cur < n &&
         !detail::g_max_instruments.compare_exchange_weak(cur, n, std::memory_order_relaxed)) {
  }
}

// Tests: the capacity for one scope, a lower one included, put back after.
class ScopedInstrumentCapacity {
 public:
  explicit ScopedInstrumentCapacity(std::size_t n) noexcept
      : prev_(detail::g_max_instruments.exchange(n)) {}
  ScopedInstrumentCapacity(const ScopedInstrumentCapacity&) = delete;
  ScopedInstrumentCapacity& operator=(const ScopedInstrumentCapacity&) = delete;
  ~ScopedInstrumentCapacity() { detail::g_max_instruments.store(prev_); }

 private:
  std::size_t prev_;
};

}  // namespace fastmm
