#pragma once
// RingBuffer<T, N>: single-threaded circular FIFO with power-of-two capacity.
// push() overwrites the oldest element when full (the "recently terminal" use case);
// try_push() refuses instead.
#include "fastmm/core/config_macros.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace fastmm {

template <class T, std::size_t N>
class RingBuffer {
  static_assert(std::has_single_bit(N));
  static_assert(std::is_trivially_copyable_v<T>);

 public:
  [[nodiscard]] std::size_t size() const noexcept { return tail_ - head_; }
  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return N; }
  [[nodiscard]] bool empty() const noexcept { return head_ == tail_; }
  [[nodiscard]] bool full() const noexcept { return size() == N; }
  void clear() noexcept { head_ = tail_ = 0; }

  void push(const T& v) noexcept {
    if (full()) ++head_;
    buf_[tail_ & (N - 1)] = v;
    ++tail_;
  }
  // push() of T{args...}, built where it goes rather than copied there.
  template <class... A>
  T& emplace(A&&... args) noexcept {
    if (full()) ++head_;
    T* e = ::new (static_cast<void*>(&buf_[tail_ & (N - 1)])) T{std::forward<A>(args)...};
    ++tail_;
    return *e;
  }
  bool try_push(const T& v) noexcept {
    if (full()) return false;
    buf_[tail_ & (N - 1)] = v;
    ++tail_;
    return true;
  }
  bool pop(T& out) noexcept {
    if (empty()) return false;
    out = buf_[head_ & (N - 1)];
    ++head_;
    return true;
  }
  void pop() noexcept {
    FASTMM_ASSERT(!empty());
    ++head_;
  }
  [[nodiscard]] T& front() noexcept { return buf_[head_ & (N - 1)]; }
  [[nodiscard]] const T& front() const noexcept { return buf_[head_ & (N - 1)]; }
  [[nodiscard]] T& back() noexcept { return buf_[(tail_ - 1) & (N - 1)]; }
  // i == 0 is the oldest element.
  [[nodiscard]] const T& operator[](std::size_t i) const noexcept {
    return buf_[(head_ + i) & (N - 1)];
  }
  [[nodiscard]] T& operator[](std::size_t i) noexcept { return buf_[(head_ + i) & (N - 1)]; }

  // Positions count pushes from 0: the element pushed at position `pos` stays reachable through
  // at_pos(pos) until it is overwritten (an index can map keys to positions).
  [[nodiscard]] std::uint64_t head_pos() const noexcept { return head_; }
  [[nodiscard]] std::uint64_t next_pos() const noexcept { return tail_; }
  [[nodiscard]] T* at_pos(std::uint64_t pos) noexcept {
    return pos - head_ < size() ? &buf_[pos & (N - 1)] : nullptr;
  }
  [[nodiscard]] const T* at_pos(std::uint64_t pos) const noexcept {
    return pos - head_ < size() ? &buf_[pos & (N - 1)] : nullptr;
  }

  // Linear scan (newest first); returns nullptr if absent.
  template <class Pred>
  [[nodiscard]] const T* find_if(Pred&& p) const noexcept {
    for (std::size_t i = size(); i > 0; --i) {
      const T& e = (*this)[i - 1];
      if (p(e)) return &e;
    }
    return nullptr;
  }
  template <class Pred>
  [[nodiscard]] T* find_if(Pred&& p) noexcept {
    for (std::size_t i = size(); i > 0; --i) {
      T& e = (*this)[i - 1];
      if (p(e)) return &e;
    }
    return nullptr;
  }

 private:
  std::uint64_t head_ = 0;
  std::uint64_t tail_ = 0;
  T buf_[N];
};

// FixedRing<T>: a FIFO with RingBuffer's try_push/pop, whose capacity (rounded up to a power of
// two) is given when it is built, on the heap. For queues as long as the process's instrument
// capacity (core/capacity.hpp).
template <class T>
class FixedRing {
  static_assert(std::is_trivially_copyable_v<T>);

 public:
  FixedRing() = default;
  explicit FixedRing(std::size_t n)
      : buf_(std::make_unique<T[]>(std::bit_ceil(n < 1 ? std::size_t{1} : n))),
        mask_(std::bit_ceil(n < 1 ? std::size_t{1} : n) - 1) {}

  [[nodiscard]] std::size_t size() const noexcept { return tail_ - head_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return mask_ + 1; }
  [[nodiscard]] bool empty() const noexcept { return head_ == tail_; }
  [[nodiscard]] bool full() const noexcept { return size() == capacity(); }
  void clear() noexcept { head_ = tail_ = 0; }
  bool try_push(const T& v) noexcept {
    if (full()) return false;
    buf_[tail_ & mask_] = v;
    ++tail_;
    return true;
  }
  void pop() noexcept {
    FASTMM_ASSERT(!empty());
    ++head_;
  }
  [[nodiscard]] T& front() noexcept { return buf_[head_ & mask_]; }
  [[nodiscard]] const T& front() const noexcept { return buf_[head_ & mask_]; }

 private:
  std::unique_ptr<T[]> buf_;
  std::size_t mask_ = 0;
  std::uint64_t head_ = 0;
  std::uint64_t tail_ = 0;
};

}  // namespace fastmm
