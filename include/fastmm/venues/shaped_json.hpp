#pragma once
// Decoding helpers for JSON messages of a known shape: a flat object without whitespace or string
// escapes, as Binance writes its bookTicker. A decoder built on them handles the frames that have
// that shape and returns "not mine" for anything else, so the general parser (simdjson) stays the
// reference and sees every frame the fast one declines. Nothing here allocates or throws.
//
//   for_each_member(p, end, f)  {"k":v,...} -> f(key, value, quoted) per member
//   decimal(text, floor, raw)   "123.45" -> 12345000000 (1e-8 units), as Fixed::from_decimal for
//                               [0-9]{1,11}(.[0-9]{0,8})?; false for anything else (signs, more
//                               fraction digits), which the caller then parses the general way
//   uint(text, out)             "1801512" -> 1801512, at most 19 digits
//
// The vector loads read past a value into the frame's simdjson padding (up to 32 bytes from a
// value's start) and up to 16 bytes before it (`floor`, the frame start, bounds those). With SSE4.1
// (x86-64-v2, the release baseline) a decimal is classified and converted in one 16-byte register;
// without it the same checks run on 8-byte words or bytes.
#include "fastmm/core/fixed_point.hpp"

#if defined(__SSE4_1__)
#include <smmintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace fastmm::venues::shaped {

namespace detail {

// 8 ASCII digits, the first in the lowest byte (little-endian load) -> their value.
[[nodiscard]] inline std::uint64_t digits8(std::uint64_t v) noexcept {
  v = ((v & 0x0F0F0F0F0F0F0F0FULL) * 2561) >> 8U;
  v = ((v & 0x00FF00FF00FF00FFULL) * 6553601) >> 16U;
  return ((v & 0x0000FFFF0000FFFFULL) * 42949672960001ULL) >> 32U;
}

[[nodiscard]] inline std::uint64_t load8(const char* p) noexcept {
  std::uint64_t v = 0;
  std::memcpy(&v, p, 8);
  return v;
}

constexpr std::uint64_t kZeros = 0x3030303030303030ULL;

// The n (1..8) digits ending just before `end`, read as 8 bytes with the ones before the digits
// replaced by '0' (0 digits: 0). The caller checks they are digits.
[[nodiscard]] inline std::uint64_t tail8(const char* end, std::size_t n) noexcept {
  if (n == 0) return 0;
  std::uint64_t v = load8(end - 8);
  const unsigned drop = static_cast<unsigned>(8 - n) * 8U;
  if (drop != 0) v = ((v >> drop) << drop) | (kZeros & ~(~0ULL << drop));
  return digits8(v);
}

}  // namespace detail

// Where an object's quotes are, one bit per byte, found 16 bytes at a time with independent loads.
// The member walk then takes the quotes in order from a register instead of scanning for each.
inline constexpr std::size_t kMaxShapedBytes = 512;

class QuoteIndex {
 public:
  // False when the text is longer than kMaxShapedBytes or holds a backslash or a byte at or below
  // ' ' (an escape, whitespace: not the shape). Reads up to 15 bytes past the text.
  [[nodiscard]] bool build(const char* p, std::size_t n) noexcept {
    if (n > kMaxShapedBytes) return false;
    words_ = (n + 63) / 64;
    std::uint64_t bad = 0;
    for (std::size_t w = 0; w < words_; ++w) {
      std::uint64_t quote = 0;
      std::uint64_t close = 0;
      std::uint64_t other = 0;
      for (std::size_t c = 0; c < 4 && w * 64 + c * 16 < n; ++c) {
        std::uint32_t q = 0;
        std::uint32_t z = 0;
        std::uint32_t b = 0;
        scan16(p + w * 64 + c * 16, q, z, b);
        quote |= static_cast<std::uint64_t>(q) << (c * 16);
        close |= static_cast<std::uint64_t>(z) << (c * 16);
        other |= static_cast<std::uint64_t>(b) << (c * 16);
      }
      const std::size_t left = n - w * 64;
      const std::uint64_t keep = left >= 64 ? ~0ULL : (1ULL << left) - 1;
      mask_[w] = quote & keep;
      close_[w] = close & keep;
      bad |= other & keep;
    }
    word_ = 0;
    bits_ = mask_[0];
    return bad == 0;
  }
  // The next quote's offset, or kMaxShapedBytes when there is none.
  [[nodiscard]] std::size_t pop() noexcept {
    while (bits_ == 0) {
      if (++word_ >= words_) return kMaxShapedBytes;
      bits_ = mask_[word_];
    }
    const std::size_t at = word_ * 64 + static_cast<std::size_t>(std::countr_zero(bits_));
    bits_ &= bits_ - 1;
    return at;
  }
  // Whether a '}' lies in [a, b).
  [[nodiscard]] bool close_in(std::size_t a, std::size_t b) const noexcept {
    for (std::size_t w = a / 64; w * 64 < b && w < words_; ++w) {
      std::uint64_t m = close_[w];
      if (w == a / 64) m &= ~0ULL << (a % 64);
      if (w == b / 64) m &= (1ULL << (b % 64)) - 1;
      if (m != 0) return true;
    }
    return false;
  }

 private:
  static void scan16(const char* p,
                     std::uint32_t& quote,
                     std::uint32_t& close,
                     std::uint32_t& bad) noexcept {
#if defined(__SSE2__)
    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
    quote = static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8('"'))));
    close = static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8('}'))));
    // Bytes at or below ' ' (space, tab, CR, LF, controls), compared unsigned, and backslashes.
    const __m128i low = _mm_cmpeq_epi8(_mm_max_epu8(v, _mm_set1_epi8(' ')), _mm_set1_epi8(' '));
    bad = static_cast<std::uint32_t>(
        _mm_movemask_epi8(_mm_or_si128(low, _mm_cmpeq_epi8(v, _mm_set1_epi8('\\')))));
#else
    quote = 0;
    close = 0;
    bad = 0;
    for (unsigned k = 0; k < 16; ++k) {
      const auto c = static_cast<unsigned char>(p[k]);
      quote |= static_cast<std::uint32_t>(c == '"') << k;
      close |= static_cast<std::uint32_t>(c == '}') << k;
      bad |= static_cast<std::uint32_t>(c == '\\' || c <= ' ') << k;
    }
#endif
  }
  std::uint64_t mask_[kMaxShapedBytes / 64];
  std::uint64_t close_[kMaxShapedBytes / 64];
  std::size_t words_ = 0;
  std::size_t word_ = 0;
  std::uint64_t bits_ = 0;
};

// Calls f(key, value, quoted) for each member of the flat object at p ('{', ending before end);
// returns the byte after its '}', or nullptr when the text is not a flat object without
// whitespace or escapes. An unquoted value is checked only for not opening an array or object;
// the caller parses the ones it uses. Reads up to 15 bytes past end.
template <class F>
[[nodiscard]] const char* for_each_member(const char* p, const char* end, F&& f) noexcept {
  const auto n = static_cast<std::size_t>(end - p);
  if (n < 2 || *p != '{') return nullptr;
  if (p[1] == '}') return p + 2;
  QuoteIndex ix;
  if (!ix.build(p, n)) return nullptr;
  std::size_t pos = 1;  // where the next member starts
  std::size_t k0 = ix.pop();
  while (true) {
    const std::size_t k1 = ix.pop();
    if (k0 != pos || k1 + 2 >= n || p[k1 + 1] != ':') return nullptr;
    const std::string_view key(p + k0 + 1, k1 - k0 - 1);
    const std::size_t v = k1 + 2;
    std::size_t after = 0;  // the ',' or '}' after the value
    if (p[v] == '"') {
      const std::size_t v0 = ix.pop();
      const std::size_t v1 = ix.pop();
      if (v0 != v || v1 >= n) return nullptr;
      f(key, std::string_view(p + v + 1, v1 - v - 1), true);
      after = v1 + 1;
      k0 = ix.pop();
    } else {
      // It ends at the ',' before the next key or, the last one, at the object's '}'.
      k0 = ix.pop();
      if (k0 < n && p[k0 - 1] == ',' && !ix.close_in(v, k0 - 1)) {
        after = k0 - 1;
      } else {
        after = v;
        while (after < n && p[after] != ',' && p[after] != '}') ++after;
        if (k0 < after) return nullptr;
      }
      if (after == v || after >= n || p[v] == '{' || p[v] == '[') return nullptr;
      f(key, std::string_view(p + v, after - v), false);
    }
    if (after >= n) return nullptr;
    if (p[after] == '}') return p + after + 1;
    if (p[after] != ',') return nullptr;
    pos = after + 1;
  }
}

// "<1..11 digits>[.<0..8 digits>]" -> raw 1e-8 units, exactly as Fixed::from_decimal. `floor` is
// the lowest address the loads may touch (the frame start); the text must start 16 bytes above it
// and have 32 readable bytes from its start (the frame's padding).
[[nodiscard]] inline bool decimal(std::string_view text,
                                  const char* floor,
                                  std::int64_t& raw) noexcept {
  if constexpr (std::endian::native != std::endian::little) {
    return false;
  } else {
    const char* s = text.data();
    const std::size_t n = text.size();
    if (n == 0 || n > 20 || s - floor < 16) return false;
    // One bit per byte: which are digits, which are dots.
    std::uint32_t digit = 0;
    std::uint32_t dot = 0;
#if defined(__SSE4_1__)
    if (n <= 16) {
      // One load classifies the bytes; with at most 8 integer digits they are then gathered
      // right-aligned into bytes 0..7, the fraction left-aligned into 8..15, and multiply-added
      // into two 8-digit numbers.
      const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
      const __m128i d = _mm_sub_epi8(v, _mm_set1_epi8('0'));
      digit = static_cast<std::uint32_t>(
          _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_min_epu8(d, _mm_set1_epi8(9)), d)));
      const std::uint32_t all = (1U << n) - 1U;
      dot = static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8('.')))) &
            all;
      const auto n_int =
          dot != 0 ? static_cast<unsigned>(std::countr_zero(dot)) : static_cast<unsigned>(n);
      const std::size_t n_frac = dot != 0 ? n - n_int - 1 : 0;
      if (((digit | dot) & all) != all || (dot & (dot - 1)) != 0 || n_int == 0 || n_frac > 8)
        return false;
    }
    if (n <= 16 && (dot != 0 ? std::countr_zero(dot) : static_cast<int>(n)) <= 8) {
      const auto n_int =
          dot != 0 ? static_cast<unsigned>(std::countr_zero(dot)) : static_cast<unsigned>(n);
      const __m128i d =
          _mm_sub_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s)), _mm_set1_epi8('0'));
      __m128i idx =
          _mm_add_epi8(_mm_setr_epi8(-8, -7, -6, -5, -4, -3, -2, -1, 1, 2, 3, 4, 5, 6, 7, 8),
                       _mm_set1_epi8(static_cast<char>(n_int)));
      // Bytes before the text or past its end read as 0 (pshufb zeroes on a set high bit).
      idx = _mm_or_si128(idx, _mm_cmpgt_epi8(idx, _mm_set1_epi8(static_cast<char>(n - 1))));
      const __m128i x = _mm_shuffle_epi8(d, idx);
      const __m128i p2 = _mm_maddubs_epi16(
          x, _mm_setr_epi8(10, 1, 10, 1, 10, 1, 10, 1, 10, 1, 10, 1, 10, 1, 10, 1));
      const __m128i p4 = _mm_madd_epi16(p2, _mm_setr_epi16(100, 1, 100, 1, 100, 1, 100, 1));
      const __m128i p8 = _mm_madd_epi16(_mm_packus_epi32(p4, p4),
                                        _mm_setr_epi16(10000, 1, 10000, 1, 10000, 1, 10000, 1));
      const auto ip = static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm_cvtsi128_si32(p8)));
      const auto fp =
          static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm_extract_epi32(p8, 1)));
      raw = static_cast<std::int64_t>(ip * static_cast<std::uint64_t>(kFixedScale) + fp);
      return true;
    }
    digit = 0;  // 9..11 integer digits or a longer text: the general steps below
    dot = 0;
#endif
#if defined(__SSE2__)
    for (unsigned half = 0; half < 2; ++half) {
      const __m128i v =
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + std::size_t{16} * half));
      const __m128i d = _mm_sub_epi8(v, _mm_set1_epi8('0'));
      const __m128i is_digit = _mm_cmpeq_epi8(_mm_min_epu8(d, _mm_set1_epi8(9)), d);
      digit |= static_cast<std::uint32_t>(_mm_movemask_epi8(is_digit)) << (16 * half);
      dot |= static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8('.'))))
             << (16 * half);
    }
#else
    for (std::size_t k = 0; k < n; ++k) {
      digit |= static_cast<std::uint32_t>(s[k] >= '0' && s[k] <= '9') << k;
      dot |= static_cast<std::uint32_t>(s[k] == '.') << k;
    }
#endif
    // Checks combine into one flag so that four values in a row overlap instead of branching.
    const std::uint32_t all = (1U << n) - 1U;
    dot &= all;
    const std::size_t n_int = dot != 0 ? static_cast<std::size_t>(std::countr_zero(dot)) : n;
    const std::size_t n_frac = dot != 0 ? n - n_int - 1 : 0;
    bool ok = ((digit | dot) & all) == all && (dot & (dot - 1)) == 0 && n_int != 0 && n_int <= 11 &&
              n_frac <= 8;
    const char* int_end = s + n_int;
    std::uint64_t ip = detail::tail8(int_end, n_int < 8 ? n_int : 8);
    if (n_int > 8) {
      ip += detail::tail8(int_end - 8, n_int - 8 < 8 ? n_int - 8 : 8) * 100'000'000ULL;
      constexpr auto kMaxInt = static_cast<std::uint64_t>(INT64_MAX / kFixedScale);
      ok = ok && ip <= kMaxInt;
    }
    // The fraction's 8 bytes, those after it (the closing quote and beyond) made '0'.
    std::uint64_t v = detail::load8(int_end + 1);
    const auto keep = static_cast<unsigned>(n_frac < 8 ? n_frac : 8) * 8U;
    if (keep != 64) v = (v & ~(~0ULL << keep)) | (detail::kZeros & (~0ULL << keep));
    const std::uint64_t fp = detail::digits8(v);
    const std::uint64_t mag = ip * static_cast<std::uint64_t>(kFixedScale);
    ok = ok && mag <= static_cast<std::uint64_t>(INT64_MAX) - fp;
    if (!ok) return false;
    raw = static_cast<std::int64_t>(mag + fp);
    return true;
  }
}

// Unsigned decimal integer of 1..19 digits. Up to 16 digits read as two 8-digit groups at once,
// with 16 readable bytes from the text's start (the frame's padding).
[[nodiscard]] inline bool uint(std::string_view text, std::uint64_t& out) noexcept {
  const std::size_t n = text.size();
  if (n == 0 || n > 19) return false;
#if defined(__SSE4_1__)
  if (n <= 16) {
    const __m128i d = _mm_sub_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(text.data())),
                                   _mm_set1_epi8('0'));
    const auto digit = static_cast<std::uint32_t>(
        _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_min_epu8(d, _mm_set1_epi8(9)), d)));
    const std::uint32_t all = (1U << n) - 1U;
    if ((digit & all) != all) return false;
    // Right-align the digits into the 16 bytes; the bytes before them read as 0.
    const __m128i idx = _mm_add_epi8(
        _mm_setr_epi8(-16, -15, -14, -13, -12, -11, -10, -9, -8, -7, -6, -5, -4, -3, -2, -1),
        _mm_set1_epi8(static_cast<char>(n)));
    const __m128i x = _mm_shuffle_epi8(d, idx);
    const __m128i p2 =
        _mm_maddubs_epi16(x, _mm_setr_epi8(10, 1, 10, 1, 10, 1, 10, 1, 10, 1, 10, 1, 10, 1, 10, 1));
    const __m128i p4 = _mm_madd_epi16(p2, _mm_setr_epi16(100, 1, 100, 1, 100, 1, 100, 1));
    const __m128i p8 = _mm_madd_epi16(_mm_packus_epi32(p4, p4),
                                      _mm_setr_epi16(10000, 1, 10000, 1, 10000, 1, 10000, 1));
    const auto hi = static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm_cvtsi128_si32(p8)));
    const auto lo =
        static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm_extract_epi32(p8, 1)));
    out = hi * 100'000'000ULL + lo;
    return true;
  }
#endif
  std::uint64_t v = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + static_cast<std::uint64_t>(c - '0');
  }
  out = v;
  return true;
}

}  // namespace fastmm::venues::shaped
