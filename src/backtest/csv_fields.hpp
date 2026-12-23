#pragma once
// Field parsing shared by the archive readers (binance_source.cpp, tardis_source.cpp). The
// files are hundreds of megabytes of ASCII, so these avoid allocating and never build a
// std::string per row.
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace fastmm::bt::csv {

// The first N fields of a line, split on ','. Left uninitialised, as a reader makes one per row.
template <std::size_t N>
class Fields {
 public:
  // The line's field count, which may exceed N; only the first min(count, N) fields are set.
  std::size_t split(std::string_view line) noexcept {
    line_ = line.data();
    n_ = 0;
    start_[0] = 0;
    const std::size_t size = line.size();
    std::size_t i = 0;
#if defined(__SSE2__)
    // 16 bytes at a time, the last block overlapping the one before it.
    while (size >= 16 && i < size) {
      const std::size_t at = i + 16 <= size ? i : size - 16;
      const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(line_ + at));
      auto commas =
          static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8(','))));
      for (commas = commas >> (i - at) << (i - at); commas != 0; commas &= commas - 1)
        end_field(at + static_cast<std::size_t>(std::countr_zero(commas)));
      i = at + 16;
    }
#endif
    for (; i < size; ++i) {
      if (line_[i] == ',') end_field(i);
    }
    end_field(size);
    return n_;
  }
  [[nodiscard]] std::string_view operator[](std::size_t i) const noexcept {
    return {line_ + start_[i], start_[i + 1] - start_[i] - 1};
  }

 private:
  void end_field(std::size_t at) noexcept {
    if (++n_ <= N) start_[n_] = at + 1;
  }
  const char* line_;
  std::size_t n_;
  std::size_t start_[N + 1];  // of each field; the next one's is one past this one's ','
};

// The value of 8 ASCII digits, false when a byte is not one.
inline bool parse_digits8(const char* p, std::uint64_t& out) noexcept {
  std::uint64_t v = 0;
  std::memcpy(&v, p, 8);
  constexpr std::uint64_t kHigh = 0xF0F0F0F0F0F0F0F0ULL;
  constexpr std::uint64_t kDigit = 0x3030303030303030ULL;
  if ((v & kHigh) != kDigit || ((v + 0x0606060606060606ULL) & kHigh) != kDigit) return false;
  if constexpr (std::endian::native == std::endian::big) v = __builtin_bswap64(v);
  v = ((v & 0x0F0F0F0F0F0F0F0FULL) * 2561) >> 8U;
  v = ((v & 0x00FF00FF00FF00FFULL) * 6553601) >> 16U;
  out = ((v & 0x0000FFFF0000FFFFULL) * 42949672960001ULL) >> 32U;
  return true;
}

inline bool parse_u64(std::string_view s, std::uint64_t& out) noexcept {
  if (s.empty()) return false;
  std::uint64_t v = 0;
  std::size_t i = 0;
  // 16 digits cannot overflow.
  for (std::uint64_t d = 0; i < 16 && i + 8 <= s.size(); i += 8) {
    if (!parse_digits8(s.data() + i, d)) return false;
    v = v * 100'000'000 + d;
  }
  for (; i < s.size(); ++i) {
    const char c = s[i];
    if (c < '0' || c > '9') return false;
    const auto d = static_cast<std::uint64_t>(c - '0');
    if (v > (UINT64_MAX - d) / 10) return false;
    v = v * 10 + d;
  }
  out = v;
  return true;
}

// Epoch times come in milliseconds (Binance futures, Binance spot before 2025), microseconds
// (Tardis, Binance spot since 2025) or nanoseconds; the digit count tells them apart for any
// date this century.
inline bool parse_epoch_ns(std::string_view s, std::int64_t& out) noexcept {
  std::uint64_t v = 0;
  if (!parse_u64(s, v)) return false;
  const std::int64_t scale = s.size() >= 19 ? 1 : (s.size() >= 16 ? 1'000 : 1'000'000);
  if (v > static_cast<std::uint64_t>(INT64_MAX / scale)) return false;
  out = static_cast<std::int64_t>(v) * scale;
  return true;
}

}  // namespace fastmm::bt::csv
