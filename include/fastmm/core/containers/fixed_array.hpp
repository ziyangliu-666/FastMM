#pragma once
// FixedArray<T>: an array whose length is fixed when it is built, on the heap, cache-line aligned
// and value-initialised (resident before the hot loop starts). It takes the place of
// std::array<T, N> where N is a start-up capacity (core/capacity.hpp): indexing is one load of the
// pointer more, never a reallocation, and the length cannot change after construction. Copies are
// deep (start-up and control paths only).
#include "fastmm/core/config_macros.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace fastmm {

template <class T>
class FixedArray {
  static constexpr std::size_t kAlign = alignof(T) > kCacheLine ? alignof(T) : kCacheLine;

 public:
  using value_type = T;
  using iterator = T*;
  using const_iterator = const T*;

  FixedArray() noexcept = default;
  // n value-initialised elements. Throws std::bad_alloc (start-up only).
  explicit FixedArray(std::size_t n) : p_(allocate(n)), n_(n) {
    std::uninitialized_value_construct_n(p_, n_);
  }
  FixedArray(std::size_t n, const T& v) : p_(allocate(n)), n_(n) {
    std::uninitialized_fill_n(p_, n_, v);
  }
  FixedArray(const FixedArray& o)
    requires std::is_copy_constructible_v<T>
      : p_(allocate(o.n_)), n_(o.n_) {
    std::uninitialized_copy_n(o.p_, n_, p_);
  }
  FixedArray& operator=(const FixedArray& o)
    requires std::is_copy_constructible_v<T>
  {
    if (this != &o) {
      FixedArray t(o);
      swap(t);
    }
    return *this;
  }
  FixedArray(FixedArray&& o) noexcept
      : p_(std::exchange(o.p_, nullptr)), n_(std::exchange(o.n_, 0)) {}
  FixedArray& operator=(FixedArray&& o) noexcept {
    FixedArray t(std::move(o));
    swap(t);
    return *this;
  }
  ~FixedArray() { release(); }

  void swap(FixedArray& o) noexcept {
    std::swap(p_, o.p_);
    std::swap(n_, o.n_);
  }

  [[nodiscard]] std::size_t size() const noexcept { return n_; }
  [[nodiscard]] bool empty() const noexcept { return n_ == 0; }
  [[nodiscard]] T* data() noexcept { return p_; }
  [[nodiscard]] const T* data() const noexcept { return p_; }
  FASTMM_FORCE_INLINE T& operator[](std::size_t i) noexcept {
    FASTMM_ASSERT(i < n_);
    return p_[i];
  }
  FASTMM_FORCE_INLINE const T& operator[](std::size_t i) const noexcept {
    FASTMM_ASSERT(i < n_);
    return p_[i];
  }
  T* begin() noexcept { return p_; }
  T* end() noexcept { return p_ + n_; }
  const T* begin() const noexcept { return p_; }
  const T* end() const noexcept { return p_ + n_; }
  friend bool operator==(const FixedArray& a, const FixedArray& b) noexcept
    requires requires(const T& x) { x == x; }
  {
    return std::equal(a.begin(), a.end(), b.begin(), b.end());
  }
  void fill(const T& v) noexcept(std::is_nothrow_copy_assignable_v<T>) { std::fill_n(p_, n_, v); }

 private:
  static T* allocate(std::size_t n) {
    if (n == 0) return nullptr;
    // NOLINTNEXTLINE(bugprone-sizeof-expression): T may be a pointer
    return static_cast<T*>(::operator new(n * sizeof(T), std::align_val_t{kAlign}));
  }
  void release() noexcept {
    if (p_ == nullptr) return;
    std::destroy_n(p_, n_);
    // NOLINTNEXTLINE(bugprone-multi-level-implicit-pointer-conversion): T may be a pointer
    ::operator delete(p_, std::align_val_t{kAlign});
    p_ = nullptr;
    n_ = 0;
  }

  T* p_ = nullptr;
  std::size_t n_ = 0;
};

}  // namespace fastmm
