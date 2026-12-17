#include "fastmm/live/planned_end.hpp"

#include "fastmm/core/log.hpp"
#include "fastmm/core/status_segment.hpp"

namespace fastmm::live {

namespace {
constexpr std::int64_t kMinuteNs = 60'000'000'000;
constexpr std::int64_t kHourNs = 60 * kMinuteNs;
constexpr std::int64_t kReminders[] = {24 * kHourNs, kHourNs, 10 * kMinuteNs};
}  // namespace

PlannedEnd::PlannedEnd(std::string_view program,
                       std::int64_t duration_ns,
                       std::int64_t now_ns,
                       std::int64_t wall_ns) noexcept
    : program_(program) {
  if (duration_ns <= 0) return;
  end_ns_ = now_ns + duration_ns;
  wall_ns_ = wall_ns + duration_ns;
  last_left_ns_ = duration_ns;
}

std::string PlannedEnd::text() const {
  return end_ns_ == 0 ? std::string() : " until " + utc_text(wall_ns_);
}

void PlannedEnd::announce(bool under_systemd) const {
  if (end_ns_ == 0) return;
  if (under_systemd) {
    FASTMM_LOG_WARN(
        "{}: --duration ends this process at {} with exit code 0: systemd starts it again only "
        "with Restart=always",
        program_,
        utc_text(wall_ns_));
  } else {
    FASTMM_LOG_INFO("{}: --duration ends this process at {}", program_, utc_text(wall_ns_));
  }
}

void PlannedEnd::remind(std::int64_t now_ns) {
  if (end_ns_ == 0) return;
  const std::int64_t left = end_ns_ - now_ns;
  for (const std::int64_t at : kReminders) {
    if (last_left_ns_ > at && left <= at && left > 0) {
      FASTMM_LOG_WARN("{}: --duration ends this process in {}, at {}",
                      program_,
                      duration_text(left),
                      utc_text(wall_ns_));
      break;
    }
  }
  last_left_ns_ = left;
}

}  // namespace fastmm::live
