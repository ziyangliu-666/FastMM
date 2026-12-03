// A replay that follows a journal as it is written (backtest/journal_follower.hpp): at the end of
// the journal its strategy holds the state the session's had there, whether the journal was read
// finished or followed as it grew, in parts, and whether the session ended or its writer stopped
// in the middle (a crash).
#include "fastmm/backtest/journal_follower.hpp"

#include "backtest_test_util.hpp"
#include "random_market.hpp"

#include "fastmm/backtest/backtest_runner.hpp"
#include "fastmm/config/config.hpp"
#include "fastmm/core/rng.hpp"
#include "fastmm/sim/sim_backend.hpp"
#include "fastmm/strategies/basic_mm.hpp"

#include <fmt/format.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>

using namespace fastmm;
using namespace fastmm::bt;
using namespace fastmm::bt::testutil;

namespace {

// BasicMM that keeps, as its state, what it has seen: the books and fills, and the sum of the
// mids, so any event replayed differently shows.
class Counting : public BasicMM {
 public:
  static constexpr std::string_view name() noexcept { return "counting_mm"; }
  // The last state an instance gave, as it was destroyed.
  static inline std::string last;
  ~Counting() { last = text(); }
  Counting() = default;
  Counting(const Counting&) = delete;
  Counting& operator=(const Counting&) = delete;

  template <class Ctx, class Book>
  void on_book(Ctx& ctx, InstrumentId id, const Book& book) noexcept {
    ++books_;
    if (book.is_valid()) mids_ += book.mid().raw;
    BasicMM::on_book(ctx, id, book);
  }
  template <class Ctx>
  void on_fill(Ctx& ctx, const Fill& fill) noexcept {
    ++fills_;
    BasicMM::on_fill(ctx, fill);
  }
  std::string_view state() noexcept {
    buf_ = text();
    return buf_;
  }
  bool restore(std::string_view b) {
    unsigned long long books = 0;
    unsigned long long fills = 0;
    long long mids = 0;
    if (std::sscanf(std::string(b).c_str(), "%llu %llu %lld", &books, &fills, &mids) != 3)
      return false;
    books_ = books;
    fills_ = fills;
    mids_ = mids;
    return true;
  }

 private:
  [[nodiscard]] std::string text() const { return fmt::format("{} {} {}", books_, fills_, mids_); }
  std::uint64_t books_ = 0;
  std::uint64_t fills_ = 0;
  std::int64_t mids_ = 0;
  std::string buf_;
};

ReplayStrategy counting() {
  ReplayStrategy s;
  s.name = "basic_mm";  // the journal's: its configuration's [strategy] name
  s.schema = &Counting::schema();
  s.make = [](RunnerDeps& deps) {
    return static_cast<sim::ReplayBackend*>(deps.backend)->make_runner<Counting>(deps);
  };
  return s;
}

std::string tmp_journal(const std::string& name) {
  const std::string path = (test::tmp_dir() / name).string();
  std::error_code ec;
  std::filesystem::remove(path, ec);
  for (std::uint64_t k = 1; k < 200; ++k)
    std::filesystem::remove(JournalFileWriter::part_path(path, k), ec);
  return path;
}

constexpr std::string_view kToml = R"(
[engine]
name = "mm"
rng_seed = 3
min_requote_ticks = 1
min_requote_interval_ms = 0
min_qty_bps = 8000
post_only = true

[venues.a]
kind = "sim"
supports_replace = true
[venues.a.fees]
maker_bps = -0.5
taker_bps = 3.0

[[instruments]]
venue = "a"
symbol = "S0"
base = "B0"
quote = "USD"
tick = "0.01"
lot = "1"
min_qty = "1"

[strategy]
name = "basic_mm"
[strategy.params]
half_spread_bps = 1.0
skew_bps_per_unit = 0.1
quote_qty = 1
max_inventory = 10
requote_threshold_ticks = 1
pull_on_stale_ms = 0

[risk]
max_order_qty = "100"
max_order_notional = "100000"
max_position = "50"
max_open_orders = 32
stp = true
stale_md_ms = 0

[backtest]
fill_model = "l2_queue"
latency_fixed_us = 100
latency_jitter_us = 20
)";

// A backtest of Counting over a random market, recorded; the state its strategy ended with.
std::string record(const std::string& name, std::string& end_state) {
  const std::string path = tmp_journal(name);
  BacktestConfig c = BacktestConfig::from_config(Config::parse(kToml));
  c.measure_wall_clock = false;
  c.output_dir.clear();
  c.journal_out = path;
  c.config_toml = std::string(kToml);
  RandomMarketConfig rc;
  rc.events = 6'000;
  rc.seed = 9;
  RandomMarket market(rc);
  const BacktestResult r = run_backtest<Counting>(c, &market);
  CHECK(r.fills.size() > 20);
  end_state = Counting::last;
  return path;
}

// Writes the first `records` records of `source` (all of them: SIZE_MAX) to `path` as a live
// session's writer would, in parts of `max_bytes`, calling `tick(n)` after record n.
void rewrite(const std::string& source,
             const std::string& path,
             std::size_t records,
             std::size_t max_bytes,
             const std::function<void(std::size_t)>& tick = {}) {
  JournalReader r;
  REQUIRE(r.open(source));
  InstrumentTable table;
  for (const Instrument& i : r.instruments()) REQUIRE(table.add(i));
  MsgRing ring(1U << 24);
  JournalSessionInfo info;
  info.session_id = r.header().session_id + 1;
  info.start_ts = Timestamp{r.header().start_ts_ns};
  info.rng_seed = r.header().rng_seed;
  info.strategy = "basic_mm";
  info.instruments = &table;
  info.has_session = true;
  info.session_epoch = r.header().session_epoch;
  info.quoting_enabled = true;
  info.replace_venues = r.header().replace_venues;
  info.await_reconcile = r.header().await_reconcile;
  info.own_in_feed = (r.header().header_flags & kHeaderOwnInFeed) != 0;
  info.config_toml = r.config_text();
  info.params = &Counting::schema();
  JournalOptions jo;
  jo.max_bytes = max_bytes;
  JournalFileWriter fw(ring, path, info, jo);
  REQUIRE(fw.ok());
  if (tick) fw.start();
  JournalWriter w(&ring);
  std::size_t n = 0;
  r.for_each([&](const EventHeader* h) {
    if (n >= records) return;
    if (tick) {
      while (!w.record(*h)) std::this_thread::yield();
      tick(++n);
      return;
    }
    while (!w.record(*h)) REQUIRE(fw.drain_once() > 0);
    if ((++n & 63U) == 0) fw.drain_once();
  });
  if (!tick) fw.drain_once();
  fw.stop();
}

std::size_t records_of(const std::string& path) {
  JournalReader r;
  REQUIRE(r.open(path));
  std::size_t n = 0;
  r.for_each([&](const EventHeader*) { ++n; });
  return n;
}

FollowerResult follow_finished(const std::string& path) {
  FollowerOptions fo;
  fo.trailer_grace = milliseconds(50);
  JournalFollower f(path, counting(), fo);
  f.start();
  std::optional<FollowerResult> r = f.result(seconds(60));
  REQUIRE(r.has_value());
  return *r;
}

}  // namespace

TEST_CASE("backtest.follow: a finished journal's end holds the session's strategy state") {
  std::string end_state;
  const std::string source = record("follow_src.fmj", end_state);
  const FollowerResult r = follow_finished(source);
  INFO(r.error << " " << r.mismatch);
  CHECK(r.error.empty());
  CHECK(r.exact);
  CHECK(r.clean_end);
  CHECK(r.events > 1000);
  REQUIRE(r.has_state);
  CHECK(r.state == end_state);
}

TEST_CASE("backtest.follow: followed as it grows, in parts, it ends where the finished one does") {
  std::string end_state;
  const std::string source = record("follow_grow_src.fmj", end_state);
  const std::string grow = tmp_journal("follow_grow.fmj");
  FollowerOptions fo;
  fo.poll = microseconds(100);
  fo.trailer_grace = seconds(10);
  // The follower starts before the file exists.
  JournalFollower f(grow, counting(), fo);
  f.start();
  Xoshiro256ss rng(4);
  rewrite(source, grow, SIZE_MAX, 1U << 16, [&](std::size_t n) {
    if ((n & 255U) == 0) std::this_thread::sleep_for(std::chrono::milliseconds(rng.uniform(20)));
  });
  REQUIRE(std::filesystem::exists(JournalFileWriter::part_path(grow, 1)));
  const std::optional<FollowerResult> r = f.result(seconds(60));
  REQUIRE(r.has_value());
  INFO(r->error << " " << r->mismatch);
  CHECK(r->error.empty());
  CHECK(r->exact);
  CHECK(r->clean_end);
  CHECK(f.caught_up());
  REQUIRE(r->has_state);
  CHECK(r->state == end_state);
}

TEST_CASE("backtest.follow: a writer that stops in the middle leaves the state where it stopped") {
  std::string end_state;
  const std::string source = record("follow_cut_src.fmj", end_state);
  const std::size_t cut = records_of(source) * 3 / 5;
  // The prefix, finished: what any follower of it must end with.
  const std::string prefix = tmp_journal("follow_cut_prefix.fmj");
  rewrite(source, prefix, cut, 1U << 20);
  const FollowerResult want = follow_finished(prefix);
  INFO(want.error << " " << want.mismatch);
  CHECK(want.error.empty());
  CHECK(want.exact);
  CHECK_FALSE(want.clean_end);
  REQUIRE(want.has_state);
  CHECK(want.state != end_state);

  // The same prefix followed while it is written; the writer then stalls, as a dead process's
  // would, and the follower is told it is gone.
  const std::string grow = tmp_journal("follow_cut.fmj");
  FollowerOptions fo;
  fo.poll = microseconds(100);
  fo.trailer_grace = seconds(30);
  JournalFollower f(grow, counting(), fo);
  f.start();
  std::atomic<bool> release{false};
  std::thread writer([&] {
    rewrite(source, grow, cut, 1U << 16, [&](std::size_t n) {
      if (n == cut)
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
  });
  // Written up to the cut: the writer's thread drains the ring every few ms. The follower is one
  // record it steps on behind, and reads the records after it when it is told the writer is gone.
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (f.events() + 1 < want.events && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  REQUIRE(f.events() + 1 >= want.events);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  const std::optional<FollowerResult> r = f.result(seconds(30));
  release.store(true);
  writer.join();
  REQUIRE(r.has_value());
  INFO(r->error << " " << r->mismatch);
  CHECK(r->error.empty());
  CHECK(r->exact);
  CHECK_FALSE(r->clean_end);
  REQUIRE(r->has_state);
  CHECK(r->state == want.state);
  CHECK(r->events == want.events);
}

TEST_CASE("backtest.follow: another strategy's journal is refused") {
  std::string end_state;
  const std::string source = record("follow_other_src.fmj", end_state);
  ReplayStrategy other = counting();
  other.name = "other_mm";
  JournalFollower f(source, other);
  f.start();
  const std::optional<FollowerResult> r = f.result(seconds(30));
  REQUIRE(r.has_value());
  CHECK(r->error.find("the journal's strategy is 'basic_mm'") != std::string::npos);
  CHECK_FALSE(r->has_state);
}

TEST_CASE("backtest.follow: a part of another session ends the follow with an error") {
  std::string end_state;
  const std::string source = record("follow_foreign_src.fmj", end_state);
  const std::string path = tmp_journal("follow_foreign.fmj");
  rewrite(source, path, SIZE_MAX, 1U << 16);
  REQUIRE(std::filesystem::exists(JournalFileWriter::part_path(path, 1)));
  // The recorded session's journal (another session id) takes the place of the second part.
  std::filesystem::copy_file(source,
                             JournalFileWriter::part_path(path, 1),
                             std::filesystem::copy_options::overwrite_existing);
  const FollowerResult r = follow_finished(path);
  INFO(r.error << " " << r.mismatch);
  CHECK(r.error.find("is not a part of the session") != std::string::npos);
  CHECK_FALSE(r.clean_end);
}
