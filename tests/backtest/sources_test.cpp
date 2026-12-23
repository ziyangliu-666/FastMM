// Data sources: CSV parsing, array validation, journal round trip, k-way merge, and the same
// data through every source giving identical backtest results.
#include "../../src/backtest/csv_fields.hpp"
#include "backtest_test_util.hpp"

#include "fastmm/backtest/array_source.hpp"
#include "fastmm/backtest/backtest_runner.hpp"
#include "fastmm/backtest/csv_source.hpp"
#include "fastmm/backtest/journal_source.hpp"
#include "fastmm/backtest/synthetic_source.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace fastmm;
using namespace fastmm::bt;
using namespace fastmm::bt::testutil;

namespace {
const char* kTape =
    "ts_ns,type,inst,side,price,qty,seq\n"
    "# comment\n"
    "100,S,0,B,99.5,2,7\n"
    "100,S,0,B,99.4,3,7\n"
    "100,S,0,A,100.5,1.25,7\n"
    "\n"
    "150,D,0,A,100.5,0,8\n"
    "150,D,0,A,100.6,4,8\n"
    "200,T,0,B,100.6,0.5,99\n"
    "250,B,0,B,99.5,2,9\n"
    "250,B,0,A,100.6,3.5,9\n";

std::vector<std::vector<std::byte>> drain(MdSource& s) {
  std::vector<std::vector<std::byte>> out;
  while (const EventHeader* h = s.next()) {
    std::vector<std::byte> b(h->len);
    std::memcpy(b.data(), h, h->len);
    reinterpret_cast<EventHeader*>(b.data())->seq = 0;  // journal-assigned
    out.push_back(std::move(b));
  }
  return out;
}
}  // namespace

TEST_CASE("backtest.csv: rows group into snapshot, delta, trade and ticker messages") {
  CsvSource src = CsvSource::from_text(kTape);
  CHECK(src.rows() == 8);
  CHECK(src.start_ts() == Timestamp{100});
  const EventHeader* h = src.next();
  REQUIRE(h != nullptr);
  CHECK(h->type == EventType::BookSnapshot);
  const auto& snap = msg_cast<BookDeltaMsg>(h);
  CHECK(snap.is_snapshot());
  REQUIRE(snap.bid_count == 2);
  REQUIRE(snap.ask_count == 1);
  CHECK(snap.bids()[1] == Level{px("99.4"), qt("3")});
  CHECK(snap.asks()[0] == Level{px("100.5"), qt("1.25")});
  CHECK(snap.last_update_id == 7);
  CHECK(snap.hdr.exch_ts == Timestamp{100});

  h = src.next();
  REQUIRE(h != nullptr);
  const auto& d = msg_cast<BookDeltaMsg>(h);
  CHECK(h->type == EventType::BookDelta);
  CHECK(d.bid_count == 0);
  REQUIRE(d.ask_count == 2);
  CHECK(d.asks()[0].qty.is_zero());

  h = src.next();
  REQUIRE(h != nullptr);
  REQUIRE(h->type == EventType::Trade);
  CHECK(msg_cast<TradeMsg>(h).aggressor == Side::Buy);
  CHECK(msg_cast<TradeMsg>(h).trade_id == 99);

  h = src.next();
  REQUIRE(h != nullptr);
  REQUIRE(h->type == EventType::BookTicker);
  CHECK(msg_cast<BookTickerMsg>(h).bid_px == px("99.5"));
  CHECK(msg_cast<BookTickerMsg>(h).ask_qty == qt("3.5"));
  CHECK(src.next() == nullptr);

  src.reset();
  CHECK(drain(src).size() == 4);
}

TEST_CASE("backtest.csv: a book ticker row fills its own side, the other is empty") {
  CsvSource src = CsvSource::from_text(
      "100,B,0,A,100.6,3,1\n"  // the ask alone
      "150,B,0,B,99.4,1,2\n"   // both
      "150,B,0,A,100.7,2,2\n"
      "200,B,0,B,99.5,2,3\n"   // the bid alone: no ask from the message before
      "250,B,0,A,100.8,1,4\n"  // ask then bid, one message
      "250,B,0,B,99.6,1,4\n");
  const auto ticker = [&] {
    const EventHeader* h = src.next();
    REQUIRE(h != nullptr);
    REQUIRE(h->type == EventType::BookTicker);
    return msg_cast<BookTickerMsg>(h);
  };
  BookTickerMsg t = ticker();
  CHECK(t.bid_px == Price{});
  CHECK(t.bid_qty.is_zero());
  CHECK(t.ask_px == px("100.6"));
  CHECK(t.ask_qty == qt("3"));
  t = ticker();
  CHECK(t.bid_px == px("99.4"));
  CHECK(t.ask_px == px("100.7"));
  t = ticker();
  CHECK(t.bid_px == px("99.5"));
  CHECK(t.ask_px == Price{});
  CHECK(t.ask_qty.is_zero());
  t = ticker();
  CHECK(t.bid_px == px("99.6"));
  CHECK(t.ask_px == px("100.8"));
  CHECK(src.next() == nullptr);
}

TEST_CASE("backtest.csv: a delta of more than 256 rows a side is split, a snapshot truncated") {
  std::string text;
  const auto rows = [&](char type, std::uint64_t seq, int n_bids, int n_asks) {
    for (int k = 0; k < n_bids; ++k)
      text += "100," + std::string(1, type) + ",0,B," + std::to_string(1000 - k) + ",1," +
              std::to_string(seq) + "\n";
    for (int k = 0; k < n_asks; ++k)
      text += "100," + std::string(1, type) + ",0,A," + std::to_string(2000 + k) + ",0," +
              std::to_string(seq) + "\n";
  };
  rows('S', 1, 300, 1);
  rows('D', 2, 300, 2);
  CsvSource src = CsvSource::from_text(text);
  const EventHeader* h = src.next();
  REQUIRE(h != nullptr);
  CHECK(h->type == EventType::BookSnapshot);
  CHECK(msg_cast<BookDeltaMsg>(h).bid_count == 256);  // the best 256
  CHECK(msg_cast<BookDeltaMsg>(h).ask_count == 1);
  // The delta: 256 bids, then the other 44 and the asks; every row arrives.
  h = src.next();
  REQUIRE(h != nullptr);
  CHECK(h->type == EventType::BookDelta);
  CHECK(msg_cast<BookDeltaMsg>(h).bid_count == 256);
  CHECK(msg_cast<BookDeltaMsg>(h).ask_count == 0);
  CHECK(msg_cast<BookDeltaMsg>(h).bids()[255].price == px("745"));
  h = src.next();
  REQUIRE(h != nullptr);
  CHECK(h->type == EventType::BookDelta);
  CHECK(h->exch_ts == Timestamp{100});
  CHECK(msg_cast<BookDeltaMsg>(h).bid_count == 44);
  CHECK(msg_cast<BookDeltaMsg>(h).bids()[0].price == px("744"));
  CHECK(msg_cast<BookDeltaMsg>(h).ask_count == 2);
  CHECK(src.next() == nullptr);
}

TEST_CASE("backtest.csv: a file streams to the same events as its text") {
  const std::string path = (fastmm::test::tmp_dir() / "sources_stream.csv").string();
  {
    std::string crlf;
    for (const char c : std::string(kTape)) {
      if (c == '\n') crlf += '\r';
      crlf += c;
    }
    crlf.pop_back();  // no newline after the last row
    crlf.pop_back();
    std::ofstream(path, std::ios::binary) << crlf;
  }
  CsvSource text = CsvSource::from_text(kTape);
  CsvSource file(path);
  CHECK(file.rows() == text.rows());
  CHECK(file.start_ts() == Timestamp{100});
  const auto want = drain(text);
  CHECK(drain(file) == want);
  file.reset();
  CHECK(drain(file) == want);

  const std::string bad = (fastmm::test::tmp_dir() / "sources_stream_bad.csv").string();
  std::ofstream(bad, std::ios::binary) << "1,T,0,B,1,1,1\n2,T,0,B,1,1,2\n2,X,0,B,1,1,3\n";
  CHECK_THROWS_WITH_AS(CsvSource{bad}, doctest::Contains("(line 3)"), std::runtime_error);
}

TEST_CASE("backtest.csv: fields split at every length and position") {
  for (std::size_t len = 0; len <= 70; ++len) {
    for (std::size_t gap = 1; gap <= 20; ++gap) {
      std::vector<char> line(len);  // exactly the line, for the address sanitizer
      std::vector<std::string> want(1);
      for (std::size_t i = 0; i < len; ++i) {
        line[i] = (i * 7 + len) % gap == 0 ? ',' : static_cast<char>('a' + i % 26);
        if (line[i] == ',') {
          want.emplace_back();
        } else {
          want.back().push_back(line[i]);
        }
      }
      bt::csv::Fields<5> f;
      const std::size_t n = f.split(std::string_view(line.data(), len));
      CAPTURE(std::string(line.data(), len));
      REQUIRE(n == want.size());
      for (std::size_t i = 0; i < std::min<std::size_t>(n, 5); ++i) REQUIRE(f[i] == want[i]);
    }
  }
}

TEST_CASE("backtest.csv: unsigned integers, up to the largest and no further") {
  std::uint64_t v = 0;
  for (const char* good :
       {"0", "7", "12345678", "1788220800464000", "00000000000000000001", "18446744073709551615"}) {
    CAPTURE(good);
    REQUIRE(bt::csv::parse_u64(good, v));
    CHECK(v == std::strtoull(good, nullptr, 10));
  }
  for (const char* bad : {"",
                          "18446744073709551616",
                          "99999999999999999999",
                          "1234567a",
                          "12345678/0",
                          ":2345678",
                          "1234 678",
                          "-1",
                          "1788220800464\xb0"
                          "00"}) {
    CAPTURE(bad);
    CHECK(!bt::csv::parse_u64(bad, v));
  }
}

TEST_CASE("backtest.csv: malformed input is rejected with the line number") {
  Row r;
  CHECK_FALSE(CsvSource::parse_row("ts_ns,type,inst,side,price,qty,seq", r));
  CHECK_FALSE(CsvSource::parse_row("   ", r));
  CHECK(CsvSource::parse_row("5,T,1,sell,1.5,2,3", r));
  CHECK(r.side == Side::Sell);
  CHECK(r.inst == 1);
  CHECK_THROWS_AS(CsvSource::parse_row("5,X,0,B,1,1,1", r), std::runtime_error);
  CHECK_THROWS_AS(CsvSource::parse_row("5,T,0,B,1,1", r), std::runtime_error);
  CHECK_THROWS_AS(CsvSource::parse_row("5,T,0,Q,1,1,1", r), std::runtime_error);
  CHECK_THROWS_AS(CsvSource::parse_row("5,T,0,B,1.000000001,1,1", r), std::runtime_error);
  CHECK_THROWS_AS(CsvSource::parse_row("5,T,0,B,1,1,99999999999999999999", r), std::runtime_error);
  try {
    static_cast<void>(
        CsvSource::from_text("ts_ns,type,inst,side,price,qty,seq\n1,T,0,B,1,1,1\n0,T,0,B,1,1,1\n"));
    FAIL("decreasing timestamps accepted");
  } catch (const std::runtime_error& e) {
    CHECK(std::string(e.what()).find("line 3") != std::string::npos);
  }
  CHECK_THROWS_AS(CsvSource("/nonexistent/file.csv"), std::runtime_error);
}

TEST_CASE("backtest.array: int64 and float64 columns equal the CSV stream, bad columns throw") {
  CsvSource csv = CsvSource::from_text(kTape);
  const auto want = drain(csv);
  const OwnedColumns cols = OwnedColumns::from_csv(kTape);
  ArraySource ai(cols.view(false));
  ArraySource af(cols.view(true));
  CHECK(ai.rows() == 8);
  CHECK(ai.start_ts() == Timestamp{100});
  CHECK(drain(ai) == want);
  CHECK(drain(af) == want);
  ai.reset();
  CHECK(drain(ai) == want);

  ArrayColumns no_seq = cols.view(false);
  no_seq.seq = {};
  ArraySource ns(no_seq);
  CHECK(drain(ns).size() == want.size());  // grouping by (type, ts, inst) still holds here

  ArrayColumns bad = cols.view(false);
  bad.price_f64 = cols.price_f;  // both price columns
  CHECK_THROWS_AS(ArraySource{bad}, std::invalid_argument);
  bad = cols.view(false);
  bad.inst = std::span<const std::uint32_t>(cols.inst.data(), 3);
  CHECK_THROWS_AS(ArraySource{bad}, std::invalid_argument);
  OwnedColumns wrong = cols;
  wrong.type[2] = 9;
  CHECK_THROWS_AS(ArraySource{wrong.view(false)}, std::invalid_argument);
  wrong = cols;
  wrong.ts[5] = 0;
  CHECK_THROWS_AS(ArraySource{wrong.view(false)}, std::invalid_argument);
  CHECK(ArrayColumns{}.validate().empty());  // zero rows is fine
}

TEST_CASE("backtest.journal_source: market data round-trips through an .fmj file") {
  const BacktestConfig cfg = BacktestConfig::single_instrument("X", px("0.01"), qt("0.001"));
  CsvSource csv = CsvSource::from_text(kTape);
  const auto want = drain(csv);
  const std::string path = (fastmm::test::tmp_dir() / "sources_roundtrip.fmj").string();
  CHECK(write_md_journal(csv, path, cfg.instruments, 7) == 4);
  JournalSource js(path);
  CHECK(js.md_events() == 4);
  CHECK(js.start_ts() == Timestamp{100});
  CHECK(js.reader().instruments().size() == 1);
  CHECK(drain(js) == want);
  js.reset();
  CHECK(drain(js) == want);
  CHECK_THROWS_AS(JournalSource("/nonexistent/x.fmj"), std::runtime_error);
  CHECK(write_md_journal(csv, path, cfg.instruments, 7, "data", 2) == 2);
  CHECK(JournalSource(path).md_events() == 2);
}

TEST_CASE("backtest.journal_source: a run of deep snapshots converts, however many fill the ring") {
  // 300 snapshots of 1000 levels a side (a Binance USD-M resync), 32 KB each: more than the 4 MB
  // the converter's ring holds between two drains.
  struct DeepSource final : sim::MdSource {
    std::vector<std::uint64_t> buf;
    BookDeltaMsg* d = nullptr;
    int left = 300;
    DeepSource() {
      const std::uint32_t n = 1000;
      buf.assign((BookDeltaMsg::size_for(n, n) + 7) / 8, 0);
      d = reinterpret_cast<BookDeltaMsg*>(buf.data());
      init_header(
          *d, EventType::BookSnapshot, InstrumentId{0}, VenueId{0}, BookDeltaMsg::size_for(n, n));
      d->hdr.flags |= EventHeader::kSnapshot;
      d->bid_count = n;
      d->ask_count = n;
      for (std::uint32_t i = 0; i < n; ++i) {
        d->levels()[i] = Level{Price::from_int(10'000 - static_cast<std::int64_t>(i)), qt("1")};
        d->levels()[n + i] = Level{Price::from_int(10'001 + static_cast<std::int64_t>(i)), qt("1")};
      }
    }
    const EventHeader* next() override {
      if (left <= 0) return nullptr;
      d->hdr.recv_ts = d->hdr.exch_ts = Timestamp{1'000 + 300 - left};
      --left;
      return &d->hdr;
    }
    void reset() override { left = 300; }
    [[nodiscard]] Timestamp start_ts() const override { return Timestamp{1'000}; }
  } src;
  const BacktestConfig cfg = BacktestConfig::single_instrument("X", px("0.01"), qt("0.001"));
  const std::string path = (fastmm::test::tmp_dir() / "deep_snapshots.fmj").string();
  CHECK(write_md_journal(src, path, cfg.instruments, 7) == 300);
  CHECK(JournalSource(path).md_events() == 300);
}

TEST_CASE("backtest.merge: k-way merge is time ordered and stable on ties") {
  CsvSource a = CsvSource::from_text("1,T,0,B,1,1,1\n3,T,0,B,1,1,3\n5,T,0,B,1,1,5\n");
  CsvSource b = CsvSource::from_text("2,T,1,B,1,1,2\n3,T,1,B,1,1,33\n4,T,1,B,1,1,4\n");
  MergedSource m({&a, &b});
  CHECK(m.start_ts() == Timestamp{1});
  std::vector<std::uint64_t> ids;
  while (const EventHeader* h = m.next()) ids.push_back(msg_cast<TradeMsg>(h).trade_id);
  CHECK(ids == std::vector<std::uint64_t>{1, 2, 3, 33, 4, 5});
  m.reset();
  CHECK(m.next() != nullptr);
}

TEST_CASE("backtest.sources: synthetic, journal, CSV and array data give identical backtests") {
  BacktestConfig cfg = synthetic_config(21, seconds(8));
  cfg.transport.fill_model = sim::FillModel::L2Queue;
  cfg.transport.queue_conservatism_bps = 5000;
  SyntheticSourceConfig sc;
  sc.generator = cfg.generator;
  sc.seed = 21;
  sc.duration = seconds(8);
  SyntheticSource synth(sc);
  const std::string text = source_to_csv(synth);
  const std::string path = (fastmm::test::tmp_dir() / "sources_equivalence.fmj").string();
  const std::uint64_t n = write_md_journal(synth, path, cfg.instruments, 21);
  CHECK(synth.dropped() == 0);
  REQUIRE(n > 200);

  const BacktestResult base = run_backtest(cfg, "basic_mm", &synth);
  REQUIRE(base.metrics.fills > 0);
  // Every recorded event, our quantity each time it changed, and a book ticker each time our
  // orders moved the top of book.
  CHECK(base.md_events == n + base.transport.own_levels + base.transport.own_tickers);

  JournalSource js(path);
  CsvSource csv = CsvSource::from_text(text);
  const OwnedColumns cols = OwnedColumns::from_csv(text);
  ArraySource ai(cols.view(false));
  ArraySource af(cols.view(true));
  const MdSource* sources[] = {&js, &csv, &ai, &af};
  const char* names[] = {"journal", "csv", "array-i64", "array-f64"};
  for (int i = 0; i < 4; ++i) {
    CAPTURE(names[i]);
    const BacktestResult r = run_backtest(cfg, "basic_mm", const_cast<MdSource*>(sources[i]));
    CHECK(r.outbound_sha256 == base.outbound_sha256);
    CHECK(r.outbound_messages == base.outbound_messages);
    CHECK(r.md_events == base.md_events);
    CHECK(r.fills.price == base.fills.price);
    CHECK(r.fills.ts == base.fills.ts);
    CHECK(r.equity.realized == base.equity.realized);
    CHECK(r.equity.unrealized == base.equity.unrealized);
    CHECK(r.equity.position == base.equity.position);
  }
}

TEST_CASE("backtest.journal_source: OptionTicker is market data and round-trips") {
  CHECK(JournalSource::is_market_data(EventType::OptionTicker));
  struct TickerSource final : sim::MdSource {
    OptionTickerMsg m{};
    int left = 1;
    TickerSource() {
      init_header(m, EventType::OptionTicker, InstrumentId{0}, VenueId{0});
      m.hdr.recv_ts = Timestamp{100};
      m.hdr.exch_ts = Timestamp{100};
      m.mark_iv = 0.312;
      m.underlying_price = px("76904.4");
    }
    const EventHeader* next() override { return left-- > 0 ? &m.hdr : nullptr; }
    void reset() override { left = 1; }
    [[nodiscard]] Timestamp start_ts() const override { return Timestamp{100}; }
  } src;
  const BacktestConfig cfg = BacktestConfig::single_instrument("X", px("0.01"), qt("0.001"));
  const std::string path = (fastmm::test::tmp_dir() / "option_ticker.fmj").string();
  CHECK(write_md_journal(src, path, cfg.instruments, 7) == 1);
  JournalSource js(path);
  CHECK(js.md_events() == 1);
  const EventHeader* h = js.next();
  REQUIRE(h != nullptr);
  CHECK(h->type == EventType::OptionTicker);
  CHECK(msg_cast<OptionTickerMsg>(h).mark_iv == doctest::Approx(0.312));
  CHECK(msg_cast<OptionTickerMsg>(h).underlying_price == px("76904.4"));
}

TEST_CASE("backtest.journal_source: a trade's parties round-trip, a trade without has none") {
  struct TradeSource final : sim::MdSource {
    alignas(64) std::byte named[TradeMsg::kSizeWithParties]{};
    TradeMsg bare{};
    int at = 0;
    TradeSource() {
      auto& t = *reinterpret_cast<TradeMsg*>(named);
      init_header(t, EventType::Trade, InstrumentId{0}, VenueId{0});
      t.hdr.recv_ts = t.hdr.exch_ts = Timestamp{100};
      t.trade_id = 1;
      t.set_parties({PartyId::of_account(702386), PartyId::of_account(751368)});
      init_header(bare, EventType::Trade, InstrumentId{0}, VenueId{0});
      bare.hdr.recv_ts = bare.hdr.exch_ts = Timestamp{101};
      bare.trade_id = 2;
    }
    const EventHeader* next() override {
      switch (at++) {
        case 0:
          return reinterpret_cast<const EventHeader*>(named);
        case 1:
          return &bare.hdr;
        default:
          return nullptr;
      }
    }
    void reset() override { at = 0; }
    [[nodiscard]] Timestamp start_ts() const override { return Timestamp{100}; }
  } src;
  const BacktestConfig cfg = BacktestConfig::single_instrument("X", px("0.01"), qt("0.001"));
  const std::string path = (fastmm::test::tmp_dir() / "trade_parties.fmj").string();
  CHECK(write_md_journal(src, path, cfg.instruments, 7) == 2);
  JournalSource js(path);
  const EventHeader* h = js.next();
  REQUIRE(h != nullptr);
  CHECK(h->len == TradeMsg::kSizeWithParties);
  const TradeParties* p = msg_cast<TradeMsg>(h).parties();
  REQUIRE(p != nullptr);
  CHECK(p->buyer.account() == 702386);
  CHECK(p->seller.account() == 751368);
  h = js.next();
  REQUIRE(h != nullptr);
  CHECK(msg_cast<TradeMsg>(h).trade_id == 2);
  CHECK(msg_cast<TradeMsg>(h).parties() == nullptr);
  CHECK(js.next() == nullptr);
}

namespace {
// One depth snapshot of `levels` bids and asks, larger than an EventBuf past 257 a side, as a
// journal of a venue that sends 500 or 1000 levels yields them, then a trade.
class BigSnapshotSource final : public MdSource {
 public:
  BigSnapshotSource(std::int64_t ts, std::uint32_t levels, std::uint32_t inst)
      : snap_(BookDeltaMsg::size_for(levels, levels)) {
    auto& d = *reinterpret_cast<BookDeltaMsg*>(snap_.data());
    init_header(d,
                EventType::BookSnapshot,
                InstrumentId{inst},
                VenueId{0},
                static_cast<std::uint32_t>(snap_.size()));
    d.hdr.flags |= EventHeader::kSnapshot;
    d.hdr.exch_ts = d.hdr.recv_ts = Timestamp{ts};
    d.bid_count = d.ask_count = levels;
    for (std::uint32_t i = 0; i < 2 * levels; ++i)
      d.levels()[i] = Level{Price::from_raw(1'000'000 + i), Qty::from_raw(i + 1)};
    init_header(trade_, EventType::Trade, InstrumentId{inst}, VenueId{0});
    trade_.hdr.exch_ts = trade_.hdr.recv_ts = Timestamp{ts + 10};
    trade_.trade_id = static_cast<std::uint64_t>(ts);
  }
  const EventHeader* next() override {
    switch (at_++) {
      case 0:
        return reinterpret_cast<const EventHeader*>(snap_.data());
      case 1:
        return &trade_.hdr;
      default:
        return nullptr;
    }
  }
  void reset() override { at_ = 0; }

 private:
  std::vector<std::byte> snap_;
  TradeMsg trade_{};
  int at_ = 0;
};
}  // namespace

TEST_CASE("backtest.merge: an event larger than an EventBuf comes through the merge whole") {
  // The merge used to copy the event it yielded into an EventBuf, 8 KiB; a 538-level snapshot
  // is 8704 bytes, and the copy ran past the end of the OwnedMergedSource (heap corruption).
  BigSnapshotSource a(100, 600, 0);
  BigSnapshotSource b(105, 600, 1);
  REQUIRE(BookDeltaMsg::size_for(600, 600) > kMaxSourceEventBytes);
  MergedSource m({&a, &b});
  const EventHeader* h = m.next();
  REQUIRE(h != nullptr);
  CHECK(h->type == EventType::BookSnapshot);
  CHECK(h->instrument == InstrumentId{0});
  CHECK(h->len == BookDeltaMsg::size_for(600, 600));
  const auto& d = msg_cast<BookDeltaMsg>(h);
  CHECK(d.bid_count == 600);
  CHECK(d.asks()[599].price == Price::from_raw(1'000'000 + 1199));
  CHECK(d.asks()[599].qty == Qty::from_raw(1200));
  // The source that yielded it is not advanced until the next call: the pointer is still good.
  h = m.next();
  REQUIRE(h != nullptr);
  CHECK(h->instrument == InstrumentId{1});
  CHECK(h->len == BookDeltaMsg::size_for(600, 600));
  CHECK(msg_cast<BookDeltaMsg>(h).bid_count == 600);
  h = m.next();
  REQUIRE(h != nullptr);
  CHECK(h->type == EventType::Trade);
  CHECK(msg_cast<TradeMsg>(h).trade_id == 100);
  h = m.next();
  REQUIRE(h != nullptr);
  CHECK(msg_cast<TradeMsg>(h).trade_id == 105);
  CHECK(m.next() == nullptr);
  m.reset();
  CHECK(m.next()->instrument == InstrumentId{0});
  CHECK(m.next()->instrument == InstrumentId{1});
  CHECK(m.next()->type == EventType::Trade);
}
