#pragma once
// Seqlocked<T>: single-writer, many-reader publication of a trivially copyable snapshot.
// The writer never blocks; readers retry while a write is in progress (odd sequence) or
// the sequence changed underneath them. Used for top-of-book/position/latency observers.
#include "fastmm/core/config_macros.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>

// Under ThreadSanitizer the copies are serialised by a spinlock. The optimistic copy is racy by
// design (a torn copy is detected through the sequence and discarded), which TSan cannot know, so
// it would report every concurrent store()/load(). Other builds are lock-free as documented.
#if defined(__SANITIZE_THREAD__)
#define FASTMM_SEQLOCK_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define FASTMM_SEQLOCK_TSAN 1
#endif
#endif

namespace fastmm {

template <class T>
class Seqlocked {
  static_assert(std::is_trivially_copyable_v<T>, "seqlock payload must be memcpy-able");

 public:
  Seqlocked() noexcept : seq_(0), data_{} {}
  explicit Seqlocked(const T& init) noexcept : seq_(0), data_(init) {}

  // Writer side (one thread only).
  void store(const T& v) noexcept {
#ifdef FASTMM_SEQLOCK_TSAN
    const CopyGuard guard(copy_lock_);
#endif
    const std::uint32_t s = seq_.load(std::memory_order_relaxed);
    seq_.store(s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(&data_, &v, sizeof(T));  // memcpy: readers may observe a torn copy; they retry
    std::atomic_thread_fence(std::memory_order_release);
    seq_.store(s + 2, std::memory_order_relaxed);
  }

  // Reader side: single attempt. Returns false if a write was in flight.
  [[nodiscard]] bool try_load(T& out) const noexcept {
    std::uint32_t version = 0;
    return try_load(out, version);
  }
  // Same, and on success reports the version() of the snapshot that was copied.
  [[nodiscard]] bool try_load(T& out, std::uint32_t& version) const noexcept {
    const std::uint32_t s1 = seq_.load(std::memory_order_acquire);
    if (s1 & 1U) return false;
#ifdef FASTMM_SEQLOCK_TSAN
    const CopyGuard guard(copy_lock_);
#endif
    std::memcpy(&out, &data_, sizeof(T));
    std::atomic_thread_fence(std::memory_order_acquire);
    const std::uint32_t s2 = seq_.load(std::memory_order_relaxed);
    version = s1 >> 1;
    return s1 == s2;
  }

  // Reader side: spins until a consistent copy is obtained.
  [[nodiscard]] T load() const noexcept {
    T out;
    while (!try_load(out)) {
      __builtin_ia32_pause();
    }
    return out;
  }

  // Number of completed store() calls (a store in progress is not counted yet).
  [[nodiscard]] std::uint32_t version() const noexcept {
    return seq_.load(std::memory_order_acquire) >> 1;
  }

 private:
#ifdef FASTMM_SEQLOCK_TSAN
  class CopyGuard {
   public:
    explicit CopyGuard(std::atomic_flag& flag) noexcept : flag_(flag) {
      while (flag_.test_and_set(std::memory_order_acquire)) __builtin_ia32_pause();
    }
    ~CopyGuard() { flag_.clear(std::memory_order_release); }
    CopyGuard(const CopyGuard&) = delete;
    CopyGuard& operator=(const CopyGuard&) = delete;

   private:
    std::atomic_flag& flag_;
  };
  mutable std::atomic_flag copy_lock_ = ATOMIC_FLAG_INIT;
#endif
  alignas(kCacheLine) std::atomic<std::uint32_t> seq_;
  T data_;
};

// SeqlockedRows<T>: the same for a table whose capacity is fixed when it is made (one row per
// instrument of a runtime instrument table). The writer fills rows in place between begin_write()
// and end_write(count); a reader copies the first `count` into a vector and retries while a write
// is in progress. The rows are allocated once, by the constructor; nothing allocates afterwards on
// the writer's side.
template <class T>
class SeqlockedRows {
  static_assert(std::is_trivially_copyable_v<T>, "seqlock payload must be memcpy-able");

 public:
  explicit SeqlockedRows(std::size_t capacity)
      : rows_(std::make_unique<T[]>(capacity)), capacity_(capacity) {}
  SeqlockedRows(const SeqlockedRows&) = delete;
  SeqlockedRows& operator=(const SeqlockedRows&) = delete;

  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  // Writer side (one thread only): capacity() rows to fill, then end_write() with how many hold.
  [[nodiscard]] T* begin_write() noexcept {
#ifdef FASTMM_SEQLOCK_TSAN
    while (copy_lock_.test_and_set(std::memory_order_acquire)) __builtin_ia32_pause();
#endif
    const std::uint32_t s = seq_.load(std::memory_order_relaxed);
    seq_.store(s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    return rows_.get();
  }
  void end_write(std::size_t count) noexcept {
    count_.store(std::min(count, capacity_), std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    seq_.store(seq_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
#ifdef FASTMM_SEQLOCK_TSAN
    copy_lock_.clear(std::memory_order_release);
#endif
  }

  // Reader side: single attempt into `out` (resized to the rows held). False while a write was in
  // flight.
  [[nodiscard]] bool try_load(std::vector<T>& out) const {
    const std::uint32_t s1 = seq_.load(std::memory_order_acquire);
    if (s1 & 1U) return false;
#ifdef FASTMM_SEQLOCK_TSAN
    while (copy_lock_.test_and_set(std::memory_order_acquire)) __builtin_ia32_pause();
#endif
    const std::size_t n = std::min(count_.load(std::memory_order_relaxed), capacity_);
    out.resize(n);
    if (n != 0) std::memcpy(out.data(), rows_.get(), n * sizeof(T));
#ifdef FASTMM_SEQLOCK_TSAN
    copy_lock_.clear(std::memory_order_release);
#endif
    std::atomic_thread_fence(std::memory_order_acquire);
    return s1 == seq_.load(std::memory_order_relaxed);
  }
  // Spins until a consistent copy is obtained.
  void load(std::vector<T>& out) const {
    while (!try_load(out)) __builtin_ia32_pause();
  }

 private:
#ifdef FASTMM_SEQLOCK_TSAN
  mutable std::atomic_flag copy_lock_ = ATOMIC_FLAG_INIT;
#endif
  alignas(kCacheLine) std::atomic<std::uint32_t> seq_{0};
  std::atomic<std::size_t> count_{0};
  std::unique_ptr<T[]> rows_;
  std::size_t capacity_ = 0;
};

}  // namespace fastmm
