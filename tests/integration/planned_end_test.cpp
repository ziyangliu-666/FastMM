#include "fastmm/live/planned_end.hpp"

#include "test_support.hpp"

#include "fastmm/core/log.hpp"

#include <cstdint>
#include <cstdio>
#include <string>

using namespace fastmm;
using live::PlannedEnd;

TEST_CASE("integration.planned_end: due at the end, never without one") {
  PlannedEnd none("x", 0, 5, 7);
  CHECK_FALSE(none.due(INT64_MAX));
  CHECK(none.wall_ns() == 0);
  CHECK(none.text().empty());

  constexpr std::int64_t kHour = 3'600'000'000'000;
  PlannedEnd week("x", 168 * kHour, 100, 0);
  CHECK_FALSE(week.due(99 + 168 * kHour));
  CHECK(week.due(100 + 168 * kHour));
  CHECK(week.text() == " until 1970-01-08 00:00Z");
}

TEST_CASE("integration.planned_end: the log counts down a day, an hour and ten minutes before") {
  constexpr std::int64_t kMinute = 60'000'000'000;
  const std::string path = std::string(FASTMM_TEST_TMP_DIR) + "/planned_end.log";
  std::remove(path.c_str());
  const auto lines_after = [&](std::int64_t minutes) {
    REQUIRE(Logger::instance().start_file(path));
    PlannedEnd end("x", minutes * kMinute, 0, 0);
    for (std::int64_t t = 0; t < minutes; ++t) end.remind(t * kMinute);
    Logger::instance().stop();
    const std::string text = fastmm::test::read_file(path);
    std::remove(path.c_str());
    std::size_t n = 0;
    for (std::size_t at = 0; (at = text.find("ends this process in", at)) != std::string::npos;
         ++at)
      ++n;
    return n;
  };
  CHECK(lines_after(3 * 24 * 60) == 3);
  CHECK(lines_after(2 * 60) == 2);
  CHECK(lines_after(5) == 0);  // a short run is not told what it was just started with
}
