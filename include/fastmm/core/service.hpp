#pragma once
// Engine services: what the engine does besides its kernel, each with its own state.
//
// The kernel is the dispatch, the clock, the journal, the books, the order manager, the quote
// manager, the permit table (core/permit.hpp) and the exposure ledger. A service is everything
// else that keeps state across events and acts on it at times of its own: a [[windows]] schedule,
// the base-flow watch. It reaches the kernel only through the engine's Kernel (Engine::Kernel),
// the narrow set of calls a service may make: set a permit, pull an instrument's quotes, cancel the
// orders that add to a position, add a timer, journal a record.
//
// A service is a class with any of these members; each is optional and found at compile time:
//
//   static constexpr std::uint8_t kTimerCode;     its journal code (TimerMsg::engine), if it has
//                                                 timers; unique among the engine's codes
//   template <class K> void start(K&);            once, in Engine::start, before on_start
//   template <class K> void after_start(K&);      once, in Engine::start, after on_start
//   template <class K> void before_event(K&) noexcept;
//                                                 before each event and fired timer: one compare
//                                                 while nothing is due
//   bool owns(TimerId) const noexcept;            the timer is one of its own
//   template <class K> void on_timer(K&, TimerId) noexcept;
//                                                 one of its timers fired, or a replay of that
//
// ServiceSet holds the services by value and calls them in the order of its parameters, with no
// virtual call: every call is a fold over the pack, inlined where the engine calls it. A service
// that is not configured costs its before_event's compare and nothing else.
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/timer_wheel.hpp"

#include <cstdint>
#include <tuple>
#include <utility>

namespace fastmm {

template <class... S>
class ServiceSet {
 public:
  template <class... Args>
  explicit ServiceSet(Args&&... args) : s_(std::forward<Args>(args)...) {}

  template <class T>
  [[nodiscard]] T& get() noexcept {
    return std::get<T>(s_);
  }
  template <class T>
  [[nodiscard]] const T& get() const noexcept {
    return std::get<T>(s_);
  }

  template <class K>
  void start(K& k) {
    std::apply([&](auto&... s) { (start_one(s, k), ...); }, s_);
  }
  template <class K>
  void after_start(K& k) {
    std::apply([&](auto&... s) { (after_start_one(s, k), ...); }, s_);
  }
  template <class K>
  FASTMM_FORCE_INLINE void before_event(K& k) noexcept {
    std::apply([&](auto&... s) { (before_one(s, k), ...); }, s_);
  }
  // The journal code of the service that owns the timer; 0 when none does.
  [[nodiscard]] std::uint8_t timer_code(TimerId id) const noexcept {
    std::uint8_t code = 0;
    std::apply(
        [&](const auto&... s) { static_cast<void>((((code = code_of(s, id)) != 0) || ...)); }, s_);
    return code;
  }
  // The timer fired (live) or its record was read back (replay): its service handles it. False
  // when no service has the code.
  template <class K>
  bool on_timer(K& k, std::uint8_t code, TimerId id) noexcept {
    return std::apply([&](auto&... s) { return (timer_one(s, k, code, id) || ...); }, s_);
  }

 private:
  template <class T, class K>
  static void start_one(T& s, K& k) {
    if constexpr (requires { s.start(k); }) s.start(k);
  }
  template <class T, class K>
  static void after_start_one(T& s, K& k) {
    if constexpr (requires { s.after_start(k); }) s.after_start(k);
  }
  template <class T, class K>
  FASTMM_FORCE_INLINE static void before_one(T& s, K& k) noexcept {
    if constexpr (requires { s.before_event(k); }) s.before_event(k);
  }
  template <class T>
  static std::uint8_t code_of(const T& s, TimerId id) noexcept {
    if constexpr (requires { T::kTimerCode; }) {
      return s.owns(id) ? T::kTimerCode : std::uint8_t{0};
    } else {
      return 0;
    }
  }
  template <class T, class K>
  static bool timer_one(T& s, K& k, std::uint8_t code, TimerId id) noexcept {
    if constexpr (requires { T::kTimerCode; }) {
      if (code != T::kTimerCode) return false;
      s.on_timer(k, id);
      return true;
    } else {
      return false;
    }
  }

  std::tuple<S...> s_;
};

}  // namespace fastmm
