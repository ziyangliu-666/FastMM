#include "fastmm/venues/rate_limiter.hpp"

#include "test_support.hpp"

#include "fastmm/venues/connector_common.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

using namespace fastmm::venues;

namespace {
constexpr std::int64_t kSec = 1'000'000'000;
}

TEST_CASE("venues.rate_limiter: weight bucket refuses above threshold and rolls windows") {
  RateLimiter rl(0.9);
  REQUIRE(rl.add_weight_bucket(100, 60 * kSec));
  std::int64_t now = 10 * kSec;
  CHECK(rl.can_send(50, now));
  rl.on_sent(50, now);
  CHECK(rl.can_send(40, now));  // 90 <= 90
  CHECK_FALSE(rl.can_send(41, now));
  rl.on_sent(40, now);
  CHECK_FALSE(rl.can_send(1, now));
  now += 60 * kSec;  // window rolled
  CHECK(rl.can_send(90, now));
  CHECK(rl.weight_bucket(0)->used == 0);
}

TEST_CASE("venues.rate_limiter: the order-count share is set apart from the weight's") {
  RateLimiter rl(0.9);
  rl.set_order_threshold(0.99);
  REQUIRE(rl.add_weight_bucket(1000, 60 * kSec));
  REQUIRE(rl.add_order_bucket(100, 10 * kSec));
  const std::int64_t now = 10 * kSec;
  for (int i = 0; i < 99; ++i) {
    REQUIRE(rl.can_send(1, now, true));
    rl.on_sent(1, now, true);
  }
  const RateCheck rc = rl.check(1, now, true);
  CHECK(rc.refusal == RateRefusal::Orders);
  CHECK(rl.can_send(800, now));        // weight 99 + 800 <= 900
  CHECK_FALSE(rl.can_send(802, now));  // the weight still stops at 0.9
  const fastmm::OrderBudget b = budget_of(rl, now, 0);
  CHECK(b.orders_10s.cap == 99);
  CHECK(b.weight.cap == 900);
}

TEST_CASE("venues.rate_limiter: venue headers raise the local estimate") {
  RateLimiter rl(1.0);
  REQUIRE(rl.add_weight_bucket(6000, 60 * kSec));
  REQUIRE(rl.add_order_bucket(50, 10 * kSec));
  const std::int64_t now = 5 * kSec;
  rl.on_sent(1, now, true);
  rl.on_headers(5990, 49, now);
  CHECK(rl.can_send(10, now, false));
  CHECK_FALSE(rl.can_send(11, now, false));
  CHECK(rl.can_send(1, now, true));
  rl.on_sent(1, now, true);
  CHECK_FALSE(rl.can_send(1, now, true));
  CHECK(rl.can_send(1, now, false));  // weight ok, only orders exhausted
  rl.on_headers(-1, -1, now);         // absent headers change nothing
  CHECK_FALSE(rl.can_send(1, now, true));
}

TEST_CASE("venues.rate_limiter: on a shared IP an older weight header does not lower it") {
  RateLimiter rl(1.0);
  rl.share_ip(shared_rate("test-host-older-header"));
  REQUIRE(rl.add_weight_bucket(6000, 60 * kSec));
  const std::int64_t now = 5 * kSec;
  rl.on_sent(3000, now);        // a burst in flight
  rl.on_headers(200, -1, now);  // the answer to its first request
  CHECK_FALSE(rl.can_send(3001, now));
  CHECK(rl.can_send(3000, now));
  // Once the burst is older than the lag a count can have, the venue's count stands: the local
  // estimate held requests the venue did not count.
  const std::int64_t later = now + RateLimiter::kHeaderLagNs + kSec;
  rl.on_sent(10, later);
  rl.on_headers(200, -1, later);
  CHECK(rl.weight_bucket(0)->used == 210);  // the count plus the 10 sent just before it
}

TEST_CASE("venues.rate_limiter: a cooldown and an IP ban") {
  RateLimiter rl;
  REQUIRE(rl.add_weight_bucket(100, kSec));
  std::int64_t now = 0;
  rl.cooldown(5 * kSec, now);
  CHECK(rl.in_cooldown(now));
  CHECK(rl.cooldown_until() == 5 * kSec);
  CHECK_FALSE(rl.can_send(1, now));
  now = 5 * kSec;
  CHECK(rl.can_send(1, now));
  CHECK(rl.cooldowns() == 1);
  CHECK_FALSE(rl.ban_ended(now));  // none yet
  CHECK(rl.ban(10 * kSec, now));
  CHECK_FALSE(rl.ban(5 * kSec, now));  // already banned, for longer
  CHECK(rl.banned(now + 9 * kSec));
  CHECK_FALSE(rl.can_send(1, now + 9 * kSec));
  CHECK_FALSE(rl.ban_ended(now + 9 * kSec));
  now += 10 * kSec;
  CHECK_FALSE(rl.banned(now));
  CHECK(rl.can_send(1, now));
  CHECK(rl.ban_ended(now));
  CHECK_FALSE(rl.ban_ended(now));  // once
}

TEST_CASE("venues.rate_limiter: a bulk request fits its share of the window, paced over it") {
  RateLimiter rl(1.0);
  REQUIRE(rl.add_weight_bucket(1000, 60 * kSec));
  // At the window's start a fifth of the share (500), half of it half way, all of it at the end.
  CHECK(rl.can_send(100, 0, false, RateLimiter::kBulkShare));
  CHECK_FALSE(rl.can_send(101, 0, false, RateLimiter::kBulkShare));
  CHECK(rl.can_send(250, 30 * kSec, false, RateLimiter::kBulkShare));
  CHECK_FALSE(rl.can_send(251, 30 * kSec, false, RateLimiter::kBulkShare));
  const std::int64_t now = 45 * kSec;
  CHECK(rl.can_send(375, now, false, RateLimiter::kBulkShare));
  rl.on_bulk_sent(375, now);
  CHECK_FALSE(rl.can_send(1, now, false, RateLimiter::kBulkShare));  // the snapshots wait
  CHECK(rl.can_send(625, now));                                      // an order does not
  CHECK(rl.check(626, now).refusal == RateRefusal::Weight);
  CHECK(rl.can_send(100, 60 * kSec, false, RateLimiter::kBulkShare));
}

// A warm standby or a restart starts early in a minute next to a process that has spent some 590
// of the IP's 6000 by then: past the paced share at the minute's start (540), so its first depth
// snapshot waited until some 15 s into the minute and its book stayed empty. The pace is the
// limiter's own; the IP's count is held to the whole share.
TEST_CASE("venues.rate_limiter: the bulk pace counts this limiter's weight, not the IP's") {
  RateLimiter rl;  // threshold 0.9
  REQUIRE(rl.add_weight_bucket(6000, 60 * kSec));
  const std::int64_t now = 3 * kSec;  // past the first 2 s, where a count may be the last window's
  rl.on_headers(588, -1, now);
  REQUIRE(rl.weight_bucket(0)->used == 588);
  CHECK(rl.can_send(50, now, false, RateLimiter::kBulkShare));
  rl.on_bulk_sent(50, now);
  // Its own bulk weight is still paced: 540 at the window's start.
  rl.on_bulk_sent(450, now);
  CHECK(rl.can_send(40, now, false, RateLimiter::kBulkShare));
  CHECK_FALSE(rl.can_send(41, now, false, RateLimiter::kBulkShare));
  // And the IP's count is held to the whole share (2700): at 2700, another process's 2200 and
  // this limiter's 500, no bulk request until the window rolls.
  rl.on_headers(2200 + 500, -1, now + kSec);
  CHECK_FALSE(rl.can_send(1, 59 * kSec, false, RateLimiter::kBulkShare));
  CHECK(rl.can_send(1, 59 * kSec));  // an order is not bulk
}

// A market maker sends 120 orders and 120 cancels a few times early in a minute: with them in the
// pace (540 of 6000 at the minute's start), its depth snapshots, its execution replay and the
// reconciliation waiting for that replay were held until some 15 to 20 s into the minute. The pace
// is the bulk requests'; the orders count in the total, which a bulk request is held to as well.
TEST_CASE("venues.rate_limiter: orders do not spend the bulk pace, only the total") {
  RateLimiter rl;  // threshold 0.9: the bulk share is 2700, paced from 540
  REQUIRE(rl.add_weight_bucket(6000, 60 * kSec));
  REQUIRE(rl.add_order_bucket(1000, 10 * kSec));
  const std::int64_t now = kSec;
  for (int round = 0; round < 3; ++round) {
    for (int k = 0; k < 120; ++k) rl.on_sent(1, now, true);  // a place
    for (int k = 0; k < 120; ++k) rl.on_sent(1, now);        // a cancel
  }
  REQUIRE(rl.weight_bucket(0)->used == 720);
  CHECK(rl.weight_bucket(0)->bulk == 0);
  // A depth snapshot and a myTrades query go at once.
  CHECK(rl.check(50, now, false, RateLimiter::kBulkShare).ok());
  rl.on_bulk_sent(50, now);
  CHECK(rl.check(20, now, false, RateLimiter::kBulkShare).ok());
  rl.on_bulk_sent(20, now);
  CHECK(rl.weight_bucket(0)->used == 790);
  CHECK(rl.weight_bucket(0)->bulk == 70);
  // The bulk requests are still paced: 540 of their own at the window's start.
  rl.on_bulk_sent(450, now);
  CHECK(rl.check(20, now, false, RateLimiter::kBulkShare).ok());
  CHECK(rl.check(21, now, false, RateLimiter::kBulkShare).refusal == RateRefusal::Weight);
  // And the total, orders included, is held to the share: at 2700 no bulk request goes until the
  // window rolls, while an order still does.
  for (int k = 0; k < 1500; ++k) rl.on_sent(1, now + 30 * kSec);
  REQUIRE(rl.weight_bucket(0)->used == 2740);
  CHECK(rl.check(1, 59 * kSec, false, RateLimiter::kBulkShare).refusal == RateRefusal::Weight);
  CHECK(rl.check(1, 59 * kSec).ok());
  CHECK(rl.check(50, 61 * kSec, false, RateLimiter::kBulkShare).ok());
  CHECK(rl.weight_bucket(0)->bulk == 0);  // rolled
}

// The same through a shared IP: every account's orders count in the IP's total, none in its pace;
// every account's bulk requests count in both.
TEST_CASE("venues.rate_limiter: on a shared IP the bulk pace leaves the orders out too") {
  const auto ip = shared_rate("test-host-bulk-pace");
  RateLimiter a;  // threshold 0.9
  RateLimiter b;
  a.share_ip(ip);
  b.share_ip(ip);
  REQUIRE(a.add_weight_bucket(6000, 60 * kSec));
  REQUIRE(b.add_weight_bucket(6000, 60 * kSec));
  const std::int64_t now = kSec;
  for (int k = 0; k < 600; ++k) a.on_sent(1, now, true);
  for (int k = 0; k < 600; ++k) b.on_sent(1, now);
  CHECK(a.weight_bucket(0)->used == 1200);
  CHECK(b.check(50, now, false, RateLimiter::kBulkShare).ok());
  a.on_bulk_sent(500, now);
  CHECK(b.weight_bucket(0)->bulk == 500);
  CHECK(b.check(40, now, false, RateLimiter::kBulkShare).ok());
  CHECK(b.check(41, now, false, RateLimiter::kBulkShare).refusal == RateRefusal::Weight);
  CHECK(a.check(41, now).ok());  // an order is not bulk
}

TEST_CASE("venues.rate_limiter: pauses asked in a row wait longer each time") {
  RateLimiter rl;
  REQUIRE(rl.add_weight_bucket(100, kSec));
  rl.cooldown(kSec, 0);  // the first: Retry-After as asked
  CHECK(rl.cooldown_until() == kSec);
  CHECK(rl.streak() == 0);
  rl.cooldown(kSec, kSec);  // right after it ended: 2 s
  CHECK(rl.streak() == 1);
  CHECK(rl.cooldown_until() == 3 * kSec);
  rl.cooldown(kSec, 3 * kSec);  // 4 s
  CHECK(rl.streak() == 2);
  CHECK(rl.cooldown_until() == 7 * kSec);
  // During a pause (the requests already in flight come back 429): the same incident, the pause
  // only extends to its own wait.
  rl.cooldown(kSec, 4 * kSec);
  CHECK(rl.streak() == 2);
  CHECK(rl.cooldown_until() == 8 * kSec);
  // A longer Retry-After wins over the backoff.
  rl.cooldown(30 * kSec, 8 * kSec);
  CHECK(rl.streak() == 3);
  CHECK(rl.cooldown_until() == 38 * kSec);
  // Quiet for a minute after the pause: the streak is over.
  const std::int64_t later = 38 * kSec + RateLimiter::kStreakWindowNs + kSec;
  rl.cooldown(kSec, later);
  CHECK(rl.streak() == 0);
  CHECK(rl.cooldown_until() == later + kSec);
  CHECK(rl.cooldowns() == 6);
  // The backoff is capped.
  RateLimiter many;
  std::int64_t now = 0;
  for (int i = 0; i < 12; ++i) {
    many.cooldown(0, now);
    now = many.cooldown_until();
  }
  CHECK(many.cooldown_until() - (now - RateLimiter::kBackoffMaxNs) == RateLimiter::kBackoffMaxNs);
}

TEST_CASE("venues.rate_limiter: wait_for_weight sleeps until a bulk request fits") {
  RateLimiter rl(1.0);
  REQUIRE(rl.add_weight_bucket(100, kSec));
  rl.on_sent(50, 0);  // the share is spent
  std::int64_t slept = 0;
  wait_for_weight(rl, 10, 0, 5 * kSec, [&](std::int64_t ns) { slept += ns; });
  CHECK(slept == kSec);  // the window rolled
  slept = 0;
  rl.ban(60 * kSec, kSec);
  wait_for_weight(rl, 10, kSec, 2 * kSec, [&](std::int64_t ns) { slept += ns; });
  CHECK(slept == 2 * kSec);  // bounded
}

TEST_CASE("venues.rate_limiter: bybit remaining-style headers") {
  RateLimiter rl(1.0);
  REQUIRE(rl.add_weight_bucket(20, kSec));
  rl.on_remaining(20, 2, 0);
  CHECK(rl.can_send(2, 0));
  CHECK_FALSE(rl.can_send(3, 0));
}

TEST_CASE("venues.rate_limiter: accounts sharing an IP spend one weight window and one cooldown") {
  const auto ip = shared_rate("test-host-shared-weight");
  RateLimiter a(1.0);
  RateLimiter b(1.0);
  a.share_ip(ip);
  b.share_ip(ip);
  REQUIRE(a.add_weight_bucket(100, 60'000'000'000));
  REQUIRE(b.add_weight_bucket(100, 60'000'000'000));  // the same bucket: not a second one
  REQUIRE(a.add_order_bucket(10, 10'000'000'000));
  REQUIRE(b.add_order_bucket(10, 10'000'000'000));
  const std::int64_t t = 1'000'000'000;
  a.on_sent(60, t);
  CHECK(b.can_send(40, t));
  CHECK_FALSE(b.can_send(41, t));  // a's 60 count against b
  // Order counts stay each account's own.
  for (int i = 0; i < 10; ++i) a.on_sent(0, t, true);
  CHECK_FALSE(a.can_send(0, t, true));
  CHECK(b.can_send(0, t, true));
  // A 429 seen by one pauses both.
  b.cooldown(5'000'000'000, t);
  CHECK(a.in_cooldown(t + 1));
  CHECK_FALSE(a.can_send(1, t + 1));
  CHECK(a.can_send(1, t + 6'000'000'000));
  // The header is the IP's count: either account's reply sets it for both.
  a.on_headers(90, -1, t + 7'000'000'000);  // nothing sent in the last 2 s
  CHECK_FALSE(b.can_send(11, t + 7'000'000'000));
  REQUIRE(b.weight_bucket(0).has_value());
  CHECK(b.weight_bucket(0)->used == 90);
  // So does a 418, and each account hears of its end from its own timer.
  const std::int64_t t2 = t + 20'000'000'000;
  CHECK(a.ban(5'000'000'000, t2));
  CHECK(b.banned(t2));
  CHECK_FALSE(b.ban_ended(t2));
  CHECK_FALSE(b.ban(1'000'000'000, t2));
  CHECK(a.ban_ended(t2 + 5'000'000'000));
  CHECK(b.ban_ended(t2 + 5'000'000'000));
}

TEST_CASE("venues.rate_limiter: accounts on their own threads spend one IP window") {
  // Each venue sends from its network thread; the shared window is touched under its lock.
  const auto ip = shared_rate("test-host-threads");
  RateLimiter a(1.0);
  RateLimiter b(1.0);
  a.share_ip(ip);
  b.share_ip(ip);
  REQUIRE(a.add_weight_bucket(1000, 60 * kSec));
  REQUIRE(b.add_weight_bucket(1000, 60 * kSec));
  std::atomic<int> sent{0};
  const auto spend = [&](RateLimiter& r) {
    for (int i = 0; i < 2000; ++i) {
      if (!r.can_send(1, kSec)) continue;
      r.on_sent(1, kSec);
      ++sent;
      static_cast<void>(r.weight_bucket(0));  // a status report, read concurrently
    }
  };
  std::thread ta(spend, std::ref(a));
  std::thread tb(spend, std::ref(b));
  ta.join();
  tb.join();
  // can_send and on_sent are two steps: each thread may pass the check once past the other's send.
  CHECK(sent.load() >= 1000);
  CHECK(sent.load() <= 1001);
  CHECK(a.weight_bucket(0)->used == static_cast<std::uint32_t>(sent.load()));
}

TEST_CASE("venues.rate_limiter: the published budget stops where can_send does") {
  // An account 88 into Binance's 100 per 10 s: the connector refuses past 90, so two are left.
  RateLimiter rl(0.9);
  REQUIRE(rl.add_order_bucket(100, 10 * kSec));
  REQUIRE(rl.add_order_bucket(200'000, 86'400 * kSec));
  const std::int64_t now = 5 * kSec;
  rl.on_headers(-1, 88, now);
  fastmm::OrderBudget b = budget_of(rl, now, 0);
  CHECK(b.orders_10s.limit == 100);
  CHECK(b.orders_10s.cap == 90);
  CHECK(b.orders_10s.remaining() == 2);
  CHECK(b.orders_1d.cap == 180'000);
  // A cancel (is_order false) spends weight, not the order windows.
  rl.on_sent(1, now, false);
  CHECK(budget_of(rl, now, 0).orders_10s.used == 88);
  // Any limit and threshold: the window has room exactly while can_send takes an order.
  for (const double t : {0.9, 0.5, 0.33, 1.0}) {
    for (const std::uint32_t limit : {1U, 7U, 10U, 50U, 100U, 1200U}) {
      RateLimiter r(t);
      REQUIRE(r.add_order_bucket(limit, 10 * kSec));
      for (std::uint32_t used = 0; used <= limit; ++used) {
        r.on_headers(-1, used, now);
        b = budget_of(r, now, 0);
        CHECK((b.orders_10s.remaining() > 0) == r.can_send(0, now, true));
      }
    }
  }
}

TEST_CASE("venues.rate_limiter: an account's own order limits resize its windows") {
  // exchangeInfo's 100 per 10 s and 200,000 a day; the account was raised to 300 and 600,000.
  RateLimiter rl(0.9);
  REQUIRE(rl.add_order_bucket(100, 10 * kSec));
  REQUIRE(rl.add_order_bucket(200'000, 86'400 * kSec));
  const std::int64_t now = 5 * kSec;
  rl.on_headers(-1, 85, now);
  CHECK(rl.can_send(0, now, true));
  rl.on_headers(-1, 90, now);
  CHECK_FALSE(rl.can_send(0, now, true));  // 90 of 100
  CHECK(rl.set_order_limit(300, 10 * kSec));
  CHECK_FALSE(rl.set_order_limit(300, 10 * kSec));  // the same limit again changes nothing
  CHECK(rl.set_order_limit(600'000, 86'400 * kSec));
  CHECK(rl.order_bucket(0)->used == 90);  // the count stays with the window
  CHECK(rl.can_send(0, now, true));
  fastmm::OrderBudget b = budget_of(rl, now, 0);
  CHECK(b.orders_10s.limit == 300);
  CHECK(b.orders_10s.cap == 270);
  CHECK(b.orders_10s.remaining() == 180);
  CHECK(b.orders_1d.limit == 600'000);
  CHECK(b.orders_1d.cap == 540'000);

  // Counts by window: the day's is calibrated too.
  rl.on_order_count(5000, 86'400 * kSec, now);
  rl.on_order_count(20, 60 * kSec, now);  // no such window: ignored
  b = budget_of(rl, now, 0);
  CHECK(b.orders_1d.used == 5000);
  CHECK(b.orders_10s.used == 90);
  CHECK_FALSE(b.orders_1m.known());

  // A window exchangeInfo did not list is added; a lower limit shrinks one.
  CHECK(rl.set_order_limit(1000, 60 * kSec));
  CHECK(rl.set_order_limit(80, 10 * kSec));
  b = budget_of(rl, now, 0);
  CHECK(b.orders_1m.limit == 1000);
  CHECK(b.orders_10s.limit == 80);
  CHECK_FALSE(rl.can_send(0, now, true));  // 90 sent, 72 admitted
}

TEST_CASE("venues.rate_limiter: windows roll on the venue's clock") {
  // The venue's clock is 23 s ahead of the local one: its minute ends at local 37 s, 97 s, ...
  RateLimiter rl(1.0);
  REQUIRE(rl.add_weight_bucket(100, 60 * kSec));
  REQUIRE(rl.add_order_bucket(10, 10 * kSec));
  rl.set_clock_offset(23 * kSec, kSec);
  rl.on_sent(100, 30 * kSec, true);
  CHECK_FALSE(rl.can_send(1, 36 * kSec));
  CHECK(rl.can_send(100, 37 * kSec));  // the venue's minute rolled; the local one would at 60 s
  // The 10 s order window: venue :x0 is local :x7.
  for (int i = 0; i < 10; ++i) rl.on_sent(0, 37 * kSec, true);
  CHECK(rl.check(0, 46 * kSec, true).refusal == RateRefusal::Orders);
  CHECK(rl.check(0, 46 * kSec, true).window_ns == 10 * kSec);
  CHECK(rl.can_send(0, 47 * kSec, true));
  // A clock set after the first sends realigns the running window, keeping its count.
  RateLimiter late(1.0);
  REQUIRE(late.add_weight_bucket(100, 60 * kSec));
  late.on_sent(90, 50 * kSec);
  late.set_clock_offset(23 * kSec, 50 * kSec);
  CHECK(late.weight_bucket(0)->used == 90);
  CHECK(late.can_send(100, 97 * kSec));
  // An offset that puts the venue behind the local clock aligns the same way.
  RateLimiter behind(1.0);
  REQUIRE(behind.add_order_bucket(10, 10 * kSec));
  behind.set_clock_offset(-3 * kSec, 0);
  for (int i = 0; i < 10; ++i) behind.on_sent(0, 4 * kSec, true);
  CHECK_FALSE(behind.can_send(0, 12 * kSec, true));
  CHECK(behind.can_send(0, 13 * kSec, true));
}

TEST_CASE("venues.rate_limiter: a count at the start of a window may be the last one's") {
  RateLimiter rl(1.0);
  REQUIRE(rl.add_weight_bucket(6000, 60 * kSec));
  // An answer that arrives just after the venue's minute rolled carries the old minute's count.
  rl.on_headers(5900, -1, 60 * kSec + kSec);
  CHECK(rl.weight_bucket(0)->used == 0);
  rl.on_headers(300, -1, 60 * kSec + 3 * kSec);
  CHECK(rl.weight_bucket(0)->used == 300);
}

TEST_CASE("venues.rate_limiter: check says which limit refused") {
  RateLimiter rl(0.9);
  REQUIRE(rl.add_weight_bucket(100, 60 * kSec));
  REQUIRE(rl.add_order_bucket(10, 10 * kSec));
  REQUIRE(rl.add_order_bucket(100, 86'400 * kSec));
  const std::int64_t now = 5 * kSec;
  CHECK(rl.check(1, now, true).ok());
  for (int i = 0; i < 9; ++i) rl.on_sent(1, now, true);
  RateCheck c = rl.check(1, now, true);
  CHECK(c.refusal == RateRefusal::Orders);
  CHECK(c.window_ns == 10 * kSec);
  CHECK(rl.check(1, now, false).ok());  // a cancel spends no order
  rl.on_sent(81, now);
  CHECK(rl.check(1, now, false).refusal == RateRefusal::Weight);
  rl.cooldown(kSec, now);
  CHECK(rl.check(0, now, false).refusal == RateRefusal::Paused);
  fastmm::venues::VenueStatus st;
  count_refusal(st, c);
  count_refusal(st, RateCheck{RateRefusal::Orders, 86'400 * kSec});
  count_refusal(st, RateCheck{RateRefusal::Weight, 0});
  count_refusal(st, RateCheck{RateRefusal::Paused, 0});
  count_refusal(st, RateCheck{});
  CHECK(st.refused_orders_10s == 1);
  CHECK(st.refused_orders_1m == 0);
  CHECK(st.refused_orders_1d == 1);
  CHECK(st.refused_weight == 1);
  CHECK(st.refused_paused == 1);
}
