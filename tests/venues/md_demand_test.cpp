// Market data on demand (venues/md_demand.hpp): MdDemand's released set, and the SUBSCRIBE /
// UNSUBSCRIBE frames that keep one connection's streams in step with it, one frame at most every
// kMinFrameGapNs, a new session starting from its URL's streams.
#include "fastmm/venues/md_demand.hpp"

#include <doctest/doctest.h>

#include <string>
#include <vector>

using namespace fastmm;
using namespace fastmm::venues;

namespace {

constexpr InstrumentId kBtc{0};
constexpr InstrumentId kEth{1};
constexpr std::int64_t kGap = StreamSubscriptions::kMinFrameGapNs;

StreamSubscriptions two() {
  StreamSubscriptions s;
  s.add(kBtc, {"btcusdt@depth@100ms", "btcusdt@bookTicker"});
  s.add(kEth, {"ethusdt@depth@100ms", "ethusdt@bookTicker"});
  return s;
}

}  // namespace

TEST_CASE("md_demand: the released set and its generation") {
  MdDemand d;
  const std::uint64_t g0 = d.generation();
  CHECK_FALSE(d.released(kEth));
  CHECK(d.set_released(kEth, true));
  CHECK_FALSE(d.set_released(kEth, true));  // unchanged
  CHECK(d.released(kEth));
  CHECK(d.count() == 1);
  CHECK(d.generation() == g0 + 1);
  CHECK(d.set_released(kEth, false));
  CHECK(d.count() == 0);
  CHECK_FALSE(d.released(InstrumentId{static_cast<std::uint32_t>(max_instruments())}));
}

TEST_CASE("md_demand: frames bring a session to the demand, one per gap") {
  MdDemand d;
  StreamSubscriptions s = two();
  std::string f;
  // No session: nothing to send, and nothing owed.
  CHECK(d.set_released(kEth, true));
  CHECK_FALSE(s.next_frame(d, 1, f));
  CHECK(s.in_step(d));
  // A session carries its URL's streams, every instrument's.
  s.on_open();
  CHECK_FALSE(s.in_step(d));
  REQUIRE(s.next_frame(d, 1, f));
  CHECK(f ==
        R"({"method":"UNSUBSCRIBE","params":["ethusdt@depth@100ms","ethusdt@bookTicker"],"id":1})");
  CHECK(s.in_step(d));
  CHECK_FALSE(s.next_frame(d, 2, f));
  // The next change waits for the gap.
  CHECK(d.set_released(kBtc, true));
  CHECK_FALSE(s.next_frame(d, 1 + kGap - 1, f));
  REQUIRE(s.next_frame(d, 1 + kGap, f));
  CHECK(f ==
        R"({"method":"UNSUBSCRIBE","params":["btcusdt@depth@100ms","btcusdt@bookTicker"],"id":2})");
  // Both needed again: one frame.
  CHECK(d.set_released(kBtc, false));
  CHECK(d.set_released(kEth, false));
  REQUIRE(s.next_frame(d, 1 + 2 * kGap, f));
  CHECK(f == R"({"method":"SUBSCRIBE","params":["btcusdt@depth@100ms","btcusdt@bookTicker",)"
             R"("ethusdt@depth@100ms","ethusdt@bookTicker"],"id":3})");
  CHECK(s.stats().frames == 3);
  CHECK(s.stats().unsubscribed == 2);
  CHECK(s.stats().subscribed == 2);
  // A new session after the old one went: the released instrument is unsubscribed again.
  CHECK(d.set_released(kEth, true));
  s.on_close();
  CHECK_FALSE(s.next_frame(d, 1 + 3 * kGap, f));
  s.on_open();
  REQUIRE(s.next_frame(d, 1 + 3 * kGap, f));
  CHECK(f ==
        R"({"method":"UNSUBSCRIBE","params":["ethusdt@depth@100ms","ethusdt@bookTicker"],"id":4})");
}

TEST_CASE("md_demand: a long change goes in frames of at most kMaxStreamsPerFrame streams") {
  MdDemand d;
  StreamSubscriptions s;
  for (std::uint32_t i = 0; i < 150; ++i) {
    const std::string sym = "s" + std::to_string(i);
    s.add(InstrumentId{i}, {sym + "@depth@100ms", sym + "@bookTicker"});
    REQUIRE(d.set_released(InstrumentId{i}, true));
  }
  s.on_open();
  std::string f;
  REQUIRE(s.next_frame(d, 1, f));
  CHECK(s.stats().unsubscribed == StreamSubscriptions::kMaxStreamsPerFrame / 2);
  CHECK_FALSE(s.in_step(d));
  REQUIRE(s.next_frame(d, 1 + kGap, f));
  CHECK(s.stats().unsubscribed == 150);
  CHECK(s.in_step(d));
}

TEST_CASE("md_demand: subscription replies") {
  CHECK(is_subscription_reply(R"({"result":null,"id":3})"));
  CHECK_FALSE(is_subscription_error(R"({"result":null,"id":3})"));
  CHECK(is_subscription_error(R"({"error":{"code":2,"msg":"Invalid request"},"id":3})"));
  CHECK_FALSE(is_subscription_reply(
      R"({"stream":"btcusdt@bookTicker","data":{"u":1,"s":"BTCUSDT","b":"1","B":"1","a":"2","A":"1"}})"));
}

TEST_CASE("md_demand: levels, the top of book dropping the depth stream and keeping the rest") {
  MdDemand d;
  CHECK(d.level(kEth) == MdLevel::Full);
  CHECK(d.set_level(kEth, MdLevel::Top));
  CHECK(d.count() == 1);  // below Full
  CHECK_FALSE(d.released(kEth));
  CHECK(d.set_level(kEth, MdLevel::None));
  CHECK(d.count() == 1);
  CHECK(d.released(kEth));
  StreamSubscriptions s;
  s.add(kEth, {"ethusdt@depth@100ms", "ethusdt@bookTicker"}, {MdLevel::Full, MdLevel::Top});
  s.on_open();
  std::string f;
  CHECK(d.set_level(kEth, MdLevel::Top));
  REQUIRE(s.next_frame(d, 1, f));
  CHECK(f == R"({"method":"UNSUBSCRIBE","params":["ethusdt@depth@100ms"],"id":1})");
  CHECK(s.in_step(d));
  CHECK(d.set_level(kEth, MdLevel::Full));
  CHECK(d.count() == 0);
  REQUIRE(s.next_frame(d, 1 + kGap, f));
  CHECK(f == R"({"method":"SUBSCRIBE","params":["ethusdt@depth@100ms"],"id":2})");
}

TEST_CASE("md_demand: an instrument not in the URL is subscribed by frames alone") {
  MdDemand d;
  StreamSubscriptions s = two();
  constexpr InstrumentId kSol{2};
  CHECK(d.set_level(kSol, MdLevel::None));
  s.add(kSol, {"solusdt@depth@100ms", "solusdt@bookTicker"}, {MdLevel::Full, MdLevel::Top}, false);
  s.on_open();
  std::string f;
  CHECK(s.in_step(d));  // the session does not carry it and nothing is wanted
  CHECK(d.set_level(kSol, MdLevel::Top));
  REQUIRE(s.next_frame(d, 1, f));
  CHECK(f == R"({"method":"SUBSCRIBE","params":["solusdt@bookTicker"],"id":1})");
  // A new session starts without it again: the frames bring it back.
  s.on_close();
  s.on_open();
  CHECK_FALSE(s.in_step(d));
  REQUIRE(s.next_frame(d, 1 + kGap, f));
  CHECK(f == R"({"method":"SUBSCRIBE","params":["solusdt@bookTicker"],"id":2})");
}
