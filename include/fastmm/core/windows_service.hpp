#pragma once
// [[windows]] as an engine service (core/service.hpp): which windows are open, when the next one
// opens or closes, and the permits the open ones hold (core/permit.hpp): PermitHolder::Window at
// Pull over each instrument a "pull" window covers, PermitHolder::WindowReduce at ReduceOnly over
// each one a "reduce_only" window covers. The rules are in core/windows.hpp.
//
// Before each event and fired timer: one compare until the next instant a window opens or closes.
// A one-shot timer at that instant makes the look happen even without events; it fires early only
// if the clock jumps, and then waits again.
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/permit.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/core/timer_wheel.hpp"
#include "fastmm/core/windows.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

namespace fastmm {

class WindowsService {
 public:
  static constexpr std::uint8_t kTimerCode = 9;  // TimerMsg::engine (Engine::kWindowTimer)

  WindowsService(const WindowsConfig& cfg, std::size_t instruments)
      : cfg_(&cfg), pull_(instruments), hold_(instruments) {
    edge_.fill(kNoEdge);
  }

  // The windows open at the start are open before on_start: it sees their pulls and holds.
  template <class K>
  void start(K& k) noexcept {
    if (cfg_->any()) step(k);
  }
  template <class K>
  FASTMM_FORCE_INLINE void before_event(K& k) noexcept {
    if (FASTMM_UNLIKELY(k.now() >= next_)) step(k);
  }
  [[nodiscard]] bool owns(TimerId id) const noexcept { return timer_.valid() && id == timer_; }
  // The look ran before this (before_event); a timer that fired before the edge waits again.
  template <class K>
  void on_timer(K& k, TimerId id) noexcept {
    if (timer_.valid() && timer_ == id) arm(k);
  }

  // The windows open now, bit per window in the configuration's order, and the next instant (UTC
  // seconds) each may open or close (kNoEdge: never).
  [[nodiscard]] std::uint32_t open() const noexcept { return open_; }
  [[nodiscard]] std::int64_t edge(std::size_t i) const noexcept {
    return i < kMaxWindows ? edge_[i] : kNoEdge;
  }
  [[nodiscard]] const std::array<std::int64_t, kMaxWindows>& edges() const noexcept {
    return edge_;
  }

 private:
  // Which windows are open now, when each next opens or closes, and the timer for the first of
  // those; the permits follow the windows that opened or closed.
  template <class K>
  FASTMM_NOINLINE void step(K& k) noexcept {
    const std::int64_t s = floor_div(k.now().ns, 1'000'000'000);
    const std::vector<WindowRule>& rules = cfg_->rules;
    std::uint32_t open = 0;
    std::int64_t next = kNoEdge;
    for (std::size_t i = 0; i < rules.size() && i < kMaxWindows; ++i) {
      if (rules[i].active(s)) open |= 1U << i;
      edge_[i] = rules[i].next_edge(s);
      next = std::min(next, edge_[i]);
    }
    next_ = next >= std::numeric_limits<std::int64_t>::max() / 1'000'000'000
                ? Timestamp::max()
                : Timestamp{next * 1'000'000'000};
    arm(k);
    if (open != open_) apply(k, open);
  }
  template <class K>
  void arm(K& k) noexcept {
    if (timer_.valid()) k.cancel_timer(timer_);
    timer_ = TimerId{};
    if (next_ == Timestamp::max()) return;
    // An invalid id (timer pool full) leaves the look before each event and timer.
    timer_ = k.add_timer(Duration{std::max<std::int64_t>(next_.ns - k.now().ns, 0)});
  }
  template <class K>
  void apply(K& k, std::uint32_t open) noexcept {
    const std::vector<WindowRule>& rules = cfg_->rules;
    const std::uint32_t changed = open ^ open_;
    open_ = open;
    ++k.stats().window_switches;
    pull_.fill(false);
    hold_.fill(false);
    const std::size_t cap = pull_.size();
    for (std::size_t i = 0; i < rules.size() && i < kMaxWindows; ++i) {
      const WindowRule& w = rules[i];
      if ((changed >> i) & 1U) {
        FASTMM_LOG_INFO(
            "window {} {}: {} {}",
            std::string_view(w.name),
            ((open >> i) & 1U) != 0 ? "opens" : "closes",
            to_string(w.action),
            w.whole_session() ? std::string_view("the session") : std::string_view("its scope"));
      }
      if (((open >> i) & 1U) == 0) continue;
      FixedArray<bool>& mark = w.action == WindowAction::Pull ? pull_ : hold_;
      for (const Instrument& inst : k.instruments()) {
        if (inst.id.value >= cap) continue;
        if (w.whole_session() || (w.venues & venue_mask(inst.venue)) != 0)
          mark[inst.id.value] = true;
      }
      for (const InstrumentId id : w.instruments) {
        if (id.value < cap) mark[id.value] = true;
      }
    }
    for (const Instrument& inst : k.instruments()) {
      const std::uint32_t i = inst.id.value;
      if (i >= cap) continue;
      // A pull that begins pulls the instrument's quotes; a reduce-only that begins cancels its
      // orders that add to the position (Engine::set_permit).
      k.set_permit(PermitHolder::Window, pull_[i] ? Permit::Pull : Permit::Quote, inst.id);
      k.set_permit(
          PermitHolder::WindowReduce, hold_[i] ? Permit::ReduceOnly : Permit::Quote, inst.id);
    }
    // At once rather than with the next latency publication: the status shows the change.
    k.publish_status();
  }

  const WindowsConfig* cfg_;
  std::uint32_t open_ = 0;
  Timestamp next_ = Timestamp::max();
  std::array<std::int64_t, kMaxWindows> edge_{};
  // apply's scratch: the instruments the open windows pull and hold.
  FixedArray<bool> pull_;
  FixedArray<bool> hold_;
  TimerId timer_{};
};

}  // namespace fastmm
