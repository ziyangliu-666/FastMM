#pragma once
// BucketBits: for each of B buckets, which of the slots [0, N) of a Pool belong to it, so that the
// slots of one bucket (one instrument's orders) are visited in ascending order without scanning the
// others'. A bit per slot and, per bucket, a summary bit per non-empty 64-slot word; N and B are
// given at construction (B a power of two), allocated once; set/clear and the visit do no
// allocation. Keys share a bucket when their low bits do: a visit filters by key.
#include <cstddef>
#include <cstdint>
#include <memory>

namespace fastmm {

class BucketBits {
 public:
  // At most kMaxBuckets buckets: past that, instruments share them (a visit filters by instrument)
  // rather than the bits growing with instruments times slots.
  static constexpr std::size_t kMaxBuckets = 1024;

  BucketBits(std::size_t slots, std::size_t buckets)
      : words_((slots + 63) / 64),
        summary_((words_ + 63) / 64),
        mask_(buckets - 1),
        bits_(std::make_unique<std::uint64_t[]>(buckets * words_)),
        sums_(std::make_unique<std::uint64_t[]>(buckets * summary_)) {}

  // The buckets for `keys` keys: a power of two, at most kMaxBuckets.
  [[nodiscard]] static std::size_t buckets_for(std::size_t keys) noexcept {
    std::size_t b = 1;
    while (b < keys && b < kMaxBuckets) b *= 2;
    return b;
  }

  // A key's bucket: its low bits (instrument ids are dense from 0).
  [[nodiscard]] std::size_t bucket(std::uint64_t key) const noexcept { return key & mask_; }
  void set(std::size_t b, std::uint32_t slot) noexcept {
    const std::size_t w = slot / 64;
    bits_[(b * words_) + w] |= 1ULL << (slot % 64);
    sums_[(b * summary_) + (w / 64)] |= 1ULL << (w % 64);
  }
  void clear(std::size_t b, std::uint32_t slot) noexcept {
    const std::size_t w = slot / 64;
    std::uint64_t& bits = bits_[(b * words_) + w];
    bits &= ~(1ULL << (slot % 64));
    if (bits == 0) sums_[(b * summary_) + (w / 64)] &= ~(1ULL << (w % 64));
  }
  // F(std::uint32_t slot) for each slot of bucket b, ascending. F may clear the slot it is given;
  // a slot set during the visit in a word that had none of the bucket's is not visited.
  template <class F>
  void for_each(std::size_t b, F&& f) const noexcept {
    const std::uint64_t* const bits = &bits_[b * words_];
    const std::uint64_t* const sums = &sums_[b * summary_];
    for (std::size_t s = 0; s < summary_; ++s) {
      std::uint64_t words = sums[s];
      while (words != 0) {
        const auto w =
            static_cast<std::uint32_t>((s * 64) + static_cast<std::size_t>(__builtin_ctzll(words)));
        words &= words - 1;
        std::uint64_t m = bits[w];
        while (m != 0) {
          const auto slot = (w * 64) + static_cast<std::uint32_t>(__builtin_ctzll(m));
          m &= m - 1;
          f(slot);
        }
      }
    }
  }

 private:
  std::size_t words_;    // 64-slot words per bucket
  std::size_t summary_;  // summary words per bucket
  std::size_t mask_;
  std::unique_ptr<std::uint64_t[]> bits_;
  std::unique_ptr<std::uint64_t[]> sums_;
};

}  // namespace fastmm
