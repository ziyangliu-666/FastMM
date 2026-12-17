#pragma once
// The end --duration sets for fastmm-live and fastmm-gateway, and what an operator hears of it:
// the start names it, the log counts down to it (a day, an hour and ten minutes before), and the
// status file, `fastmm-ctl status` and systemd's status line show it. The process then exits 0,
// which a unit with Restart=on-failure does not start again.
#include <cstdint>
#include <string>
#include <string_view>

namespace fastmm::live {

class PlannedEnd {
 public:
  // `duration_ns` from now, 0: no end. `now_ns` is steady_now(), `wall_ns` wall_now().
  PlannedEnd(std::string_view program,
             std::int64_t duration_ns,
             std::int64_t now_ns,
             std::int64_t wall_ns) noexcept;

  [[nodiscard]] bool due(std::int64_t now_ns) const noexcept {
    return end_ns_ != 0 && now_ns >= end_ns_;
  }
  // The end as a wall clock, 0 without one.
  [[nodiscard]] std::int64_t wall_ns() const noexcept { return wall_ns_; }
  // " until 2026-11-30 01:30Z" behind a word like "trading"; empty without an end.
  [[nodiscard]] std::string text() const;

  // Logs the end; a warning under systemd.
  void announce(bool under_systemd) const;
  // Logs a warning when one of the reminders is due. Called on every turn of the control loop.
  void remind(std::int64_t now_ns);

 private:
  std::string_view program_;
  std::int64_t end_ns_ = 0;
  std::int64_t wall_ns_ = 0;
  std::int64_t last_left_ns_ = 0;  // what was left at the last remind()
};

}  // namespace fastmm::live
