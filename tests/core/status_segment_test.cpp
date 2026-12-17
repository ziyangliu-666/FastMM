#include "fastmm/core/status_segment.hpp"

#include "test_support.hpp"

#include "fastmm/core/capacity.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/windows.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

using namespace fastmm;

namespace {
std::string tmp_path(const char* name) {
  return std::string(FASTMM_TEST_TMP_DIR) + "/" + name;
}
StatusSnapshot sample() {
  StatusSnapshot s;
  s.pid = 4242;
  s.session_id = 17;
  s.started_ns = 1'000'000'000;
  s.updated_ns = 61'000'000'000;
  s.state = StatusRunState::Running;
  set_status_name(s.engine_name, "binance-demo");
  set_status_name(s.strategy, "basic_mm");
  s.events = 897;
  s.orders_sent = 7;
  s.fills = 2;
  s.realized_pnl_raw = 150'000'000;  // 1.5
  s.latency[static_cast<std::size_t>(LatencyInterval::TickToTrade)] = {
      10, 106'495, 216'053, 250'000, 300'000};
  s.venue_count = 1;
  set_status_name(s.venues[0].name, "binance");
  s.venues[0].md = 2;
  s.venues[0].user = 3;
  s.venues[0].order = 0;
  s.venues[0].books_synced = 1;
  s.venues[0].books_total = 1;
  return s;
}
}  // namespace

TEST_CASE("core.status_segment: writer and reader round trip") {
  const std::string path = tmp_path("roundtrip.status");
  StatusWriter w;
  std::string err;
  REQUIRE_MESSAGE(w.open(path, &err), err);
  StatusReader r;
  REQUIRE_MESSAGE(r.open(path, &err), err);
  StatusSnapshot got;
  CHECK_FALSE(r.read(got));  // nothing published yet
  const StatusSnapshot s = sample();
  w.publish(s);
  REQUIRE(r.read(got));
  CHECK(got.pid == 4242);
  CHECK(got.session_id == 17);
  CHECK(std::string(got.engine_name) == "binance-demo");
  CHECK(got.orders_sent == 7);
  CHECK(got.venues[0].md == 2);
  CHECK(got.latency[static_cast<std::size_t>(LatencyInterval::TickToTrade)].p99_ns == 216'053);
  StatusSnapshot next = s;
  next.state = StatusRunState::Stopped;
  w.publish(next);
  w.close();  // the file stays for monitors
  REQUIRE(r.read(got));
  CHECK(got.state == StatusRunState::Stopped);
  std::remove(path.c_str());
}

TEST_CASE("core.status_segment: the tables take as many rows as the file has room for") {
  // Every instrument of a large table, not the first 256: the rows follow the fixed part, sized
  // when the writer opens the file; a table longer than that is cut to it.
  const std::string path = tmp_path("tables.status");
  StatusWriter w;
  std::string err;
  REQUIRE_MESSAGE(w.open(path, &err, StatusTables{1000, 40, 300}), err);
  CHECK(w.tables().quotes == 1000);
  CHECK(w.tables().perps == 40);
  CHECK(w.tables().positions == 300);
  StatusReader r;
  REQUIRE_MESSAGE(r.open(path, &err), err);
  StatusSnapshot s = sample();
  s.quotes.resize(1200);
  for (std::size_t k = 0; k < s.quotes.size(); ++k) {
    s.quotes[k].q.instrument = static_cast<std::uint32_t>(k);
    s.quotes[k].q.position_raw = static_cast<std::int64_t>(k) * 3;
    set_status_name(s.quotes[k].symbol, "S" + std::to_string(k));
  }
  s.perps.resize(33);
  for (std::size_t k = 0; k < s.perps.size(); ++k) s.perps[k].reports = k + 1;
  s.positions.resize(300);
  s.positions[299].qty_raw = -7;
  s.positions[299].attachments = 1U << 15U;
  w.publish(s);
  StatusSnapshot got;
  REQUIRE(r.read(got));
  REQUIRE(got.quotes.size() == 1000);
  CHECK(got.quotes[999].q.instrument == 999);
  CHECK(got.quotes[999].q.position_raw == 2997);
  CHECK(std::string_view(got.quotes[300].symbol) == "S300");
  REQUIRE(got.perps.size() == 33);
  CHECK(got.perps[32].reports == 33);
  REQUIRE(got.positions.size() == 300);
  CHECK(got.positions[299].qty_raw == -7);
  CHECK(got.positions[299].traded_by(15));
  CHECK_FALSE(got.positions[299].traded_by(0));
  CHECK(got.pid == 4242);
  // Fewer rows the next time: the reader's tables shrink with them.
  s.quotes.resize(2);
  s.perps.clear();
  w.publish(s);
  REQUIRE(r.read(got));
  CHECK(got.quotes.size() == 2);
  CHECK(got.perps.empty());
  w.close();
  r.close();
  std::remove(path.c_str());

  // Without a size, the process's instrument capacity.
  const ScopedInstrumentCapacity cap(300);
  REQUIRE(w.open(path, &err));
  CHECK(w.tables().quotes == 300);
  CHECK(w.tables().perps == 300);
  CHECK(w.tables().positions == 0);
  w.close();
  std::remove(path.c_str());
}

TEST_CASE("core.status_segment: missing, short and foreign files are rejected") {
  StatusReader r;
  std::string err;
  CHECK_FALSE(r.open(tmp_path("does-not-exist.status"), &err));
  CHECK_FALSE(err.empty());
  const std::string small = tmp_path("small.status");
  std::FILE* f = std::fopen(small.c_str(), "wb");
  REQUIRE(f != nullptr);
  std::fputs("not a status segment", f);
  std::fclose(f);
  CHECK_FALSE(r.open(small, &err));
  std::remove(small.c_str());
  const std::string foreign = tmp_path("foreign.status");
  {
    StatusWriter w;
    REQUIRE(w.open(foreign, &err));
  }
  f = std::fopen(foreign.c_str(), "r+b");
  REQUIRE(f != nullptr);
  // An even sequence, as if published, but the magic number right after it wiped: a file some
  // other program or an incompatible build wrote.
  const unsigned char header[16] = {2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  std::fwrite(header, 1, sizeof header, f);
  std::fclose(f);
  REQUIRE(r.open(foreign, &err));
  StatusSnapshot got;
  CHECK_FALSE(r.read(got));
  std::remove(foreign.c_str());
}

TEST_CASE("core.status_segment: a reader follows the path to the next session's file") {
  // The next session has another instrument table, larger or smaller, so another file size. The
  // file a reader has mapped is neither cut (a read past the end is SIGBUS) nor left stale.
  const std::string path = tmp_path("next-session.status");
  std::string err;
  StatusReader r;
  StatusSnapshot got;
  std::uint64_t session = 0;
  for (const std::uint32_t rows : {4U, 4000U, 4U}) {
    INFO(rows);
    StatusWriter w;
    REQUIRE_MESSAGE(w.open(path, &err, StatusTables{rows, rows, 0}), err);
    if (!r.is_open()) REQUIRE_MESSAGE(r.open(path, &err), err);
    StatusSnapshot s = sample();
    s.session_id = ++session;
    s.quotes.resize(rows);
    s.perps.resize(rows);
    w.publish(s);
    REQUIRE(r.read(got));
    CHECK(got.session_id == session);
    CHECK(got.quotes.size() == rows);
    CHECK(got.perps.size() == rows);
  }
  std::remove(path.c_str());
  REQUIRE(r.read(got));  // the last snapshot, while nothing has replaced it
  CHECK(got.session_id == session);
}

TEST_CASE("core.status_segment: the end --duration sets shows until the session has stopped") {
  StatusSnapshot s = sample();
  CHECK(format_status(s, s.updated_ns, false).find("  ends ") == std::string::npos);
  s.ends_ns = s.updated_ns + 3 * 3600 * 1'000'000'000LL;
  CHECK(format_status(s, s.updated_ns, false)
            .find("uptime=1m00s  ends 1970-01-01 03:01:01Z (in "
                  "3h00m00s)") != std::string::npos);
  CHECK(format_status_json(s).find("\"ends_ns\": 10861000000000") != std::string::npos);
  s.kind = StatusKind::Gateway;
  CHECK(format_status(s, s.updated_ns, false).find("(in 3h00m00s)") != std::string::npos);
  CHECK(format_status_json(s).find("\"ends_ns\": 10861000000000") != std::string::npos);
  s.state = StatusRunState::Stopped;
  CHECK(format_status(s, s.updated_ns, false).find("  ends ") == std::string::npos);
}

TEST_CASE("core.status_segment: the dashboard shows state, engine, latency and venues") {
  StatusSnapshot s = sample();
  std::string frame = format_status(s, s.updated_ns + 500'000'000, false);
  CHECK(frame.find("engine=binance-demo") != std::string::npos);
  CHECK(frame.find("running") != std::string::npos);
  CHECK(frame.find("uptime=1m00s") != std::string::npos);
  CHECK(frame.find("orders=7") != std::string::npos);
  CHECK(frame.find("realized=1.5") != std::string::npos);
  CHECK(frame.find("106.5 us") != std::string::npos);
  CHECK(frame.find("binance") != std::string::npos);
  CHECK(frame.find("stale") != std::string::npos);  // the user channel
  CHECK(frame.find('\x1b') == std::string::npos);   // no colour requested
  frame = format_status(s, s.updated_ns + 5'000'000'000, true);
  CHECK(frame.find("STALE") != std::string::npos);  // running but not updated for 5 s
  CHECK(frame.find('\x1b') != std::string::npos);
  CHECK(default_status_path("mm") == "/dev/shm/fastmm-mm.status");
  char tiny[4];
  set_status_name(tiny, "abcdef");
  CHECK(std::string(tiny) == "abc");
}

TEST_CASE("core.status_segment: reject reasons round trip and show on the dashboard") {
  StatusSnapshot s = sample();
  std::string frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("risk_rejects=0 venue_rejects=0 balance_withheld=0") != std::string::npos);

  RejectCounts risk;
  for (int i = 0; i < 5; ++i) risk.add(RejectReason::RateLimit);
  for (int i = 0; i < 12; ++i) risk.add(RejectReason::MaxPosition);
  RejectCounts venue;
  for (int i = 0; i < 3; ++i) venue.add(RejectReason::PostOnlyWouldCross);
  s.risk_rejects = risk.total();
  s.venue_rejects = venue.total();
  set_status_rejects(s.risk_reject_reasons, risk);
  set_status_rejects(s.venue_reject_reasons, venue);
  s.balance_withheld = 2;

  const std::string path = tmp_path("rejects.status");
  StatusWriter w;
  std::string err;
  REQUIRE_MESSAGE(w.open(path, &err), err);
  StatusReader r;
  REQUIRE_MESSAGE(r.open(path, &err), err);
  w.publish(s);
  StatusSnapshot got;
  REQUIRE(r.read(got));
  CHECK(got.risk_rejects == 17);
  CHECK(got.venue_rejects == 3);
  CHECK(got.balance_withheld == 2);
  CHECK(got.risk_reject_reasons[0].reason == static_cast<std::uint8_t>(RejectReason::MaxPosition));
  CHECK(got.risk_reject_reasons[0].count == 12);
  CHECK(got.risk_reject_reasons[1].reason == static_cast<std::uint8_t>(RejectReason::RateLimit));
  CHECK(got.risk_reject_reasons[1].count == 5);
  CHECK(got.risk_reject_reasons[2].count == 0);
  CHECK(got.venue_reject_reasons[0].count == 3);
  frame = format_status(got, got.updated_ns, false);
  INFO(frame);
  CHECK(frame.find("risk_rejects=17 (MaxPosition 12, RateLimit 5) venue_rejects=3 "
                   "(PostOnlyWouldCross 3) balance_withheld=2") != std::string::npos);
  CHECK(format_status_json(got).find("\"balance_withheld\": 2") != std::string::npos);
  // No estimated fill: no line for them.
  CHECK(frame.find("estimates") == std::string::npos);
  CHECK(format_status_json(got).find(
            R"("estimates": {"fills": 0, "pending": 0, "forgotten": 0})") != std::string::npos);
  s.estimated_fills = 5;
  s.estimates_pending = 3;
  s.estimates_forgotten = 1;
  w.publish(s);
  REQUIRE(r.read(got));
  CHECK(got.estimated_fills == 5);
  CHECK(got.estimates_pending == 3);
  CHECK(got.estimates_forgotten == 1);
  CHECK(format_status(got, got.updated_ns, false)
            .find("estimates  fills=5 pending=3 forgotten=1\n") != std::string::npos);
  CHECK(format_status_json(got).find(
            R"("estimates": {"fills": 5, "pending": 3, "forgotten": 1})") != std::string::npos);
  // A store that writes every record: no line for it.
  s.store_enabled = 1;
  s.store_rows = 40;
  w.publish(s);
  REQUIRE(r.read(got));
  CHECK(format_status(got, got.updated_ns, false).find("store ") == std::string::npos);
  CHECK(format_status_json(got).find(
            R"("store": {"enabled": true, "rows": 40, "errors": 0, "dropped": 0})") !=
        std::string::npos);
  s.store_errors = 2;
  s.store_dropped = 9;
  w.publish(s);
  REQUIRE(r.read(got));
  CHECK(got.store_errors == 2);
  CHECK(got.store_dropped == 9);
  CHECK(format_status(got, got.updated_ns, false).find("store      rows=40 errors=2 dropped=9\n") !=
        std::string::npos);
  CHECK(format_status_json(got).find(
            R"("store": {"enabled": true, "rows": 40, "errors": 2, "dropped": 9})") !=
        std::string::npos);
  w.close();
  std::remove(path.c_str());

  // More reasons than entries: the least frequent are summed as "other".
  RejectCounts many;
  const RejectReason reasons[] = {RejectReason::InvalidTick,
                                  RejectReason::InvalidLot,
                                  RejectReason::StaleMarketData,
                                  RejectReason::PriceCollar,
                                  RejectReason::FatFinger,
                                  RejectReason::MaxOrderQty,
                                  RejectReason::MaxPosition,
                                  RejectReason::RateLimit};
  std::uint64_t n = 10;
  for (const RejectReason reason : reasons) {
    for (std::uint64_t i = 0; i < n; ++i) many.add(reason);
    --n;  // 10, 9, ..., 3
  }
  s.risk_rejects = many.total();
  set_status_rejects(s.risk_reject_reasons, many);
  CHECK(s.risk_reject_reasons[kStatusMaxRejectReasons - 1].reason ==
        static_cast<std::uint8_t>(RejectReason::MaxOrderQty));
  CHECK(format_status_rejects(s.risk_reject_reasons, s.risk_rejects) ==
        "InvalidTick 10, InvalidLot 9, StaleMarketData 8, PriceCollar 7, FatFinger 6, "
        "MaxOrderQty 5, other 7");
  CHECK(format_status_rejects(s.risk_reject_reasons, 0).empty());
}

TEST_CASE("core.status_segment: a segment of another version is refused, not misread") {
  // Same layout size, other version: what a reader of another build sees, since every version
  // keeps the magic and the version at the same offsets.
  const std::string path = tmp_path("other-version.status");
  std::string err;
  {
    StatusWriter w;
    REQUIRE_MESSAGE(w.open(path, &err), err);
    w.publish(sample());
  }
  StatusReader r;
  REQUIRE_MESSAGE(r.open(path, &err), err);
  StatusSnapshot got;
  REQUIRE(r.read(got));
  CHECK(r.segment_version() == kStatusVersion);
  std::FILE* f = std::fopen(path.c_str(), "r+b");
  REQUIRE(f != nullptr);
  const std::uint32_t other = kStatusVersion + 1;
  REQUIRE(std::fseek(f, sizeof(std::uint64_t) + offsetof(StatusFixed, version), SEEK_SET) == 0);
  REQUIRE(std::fwrite(&other, sizeof other, 1, f) == 1);
  std::fclose(f);
  CHECK_FALSE(r.read(got));
  CHECK(r.segment_version() == other);
  r.close();

  // A smaller file with the header of version 1 (the layout before per-reason rejects): open
  // names both versions instead of reporting a short file.
  const std::string old_path = tmp_path("v1.status");
  f = std::fopen(old_path.c_str(), "wb");
  REQUIRE(f != nullptr);
  const std::uint64_t seq = 2;
  const std::uint64_t magic = kStatusMagic;
  const std::uint32_t v1 = 1;
  std::fwrite(&seq, sizeof seq, 1, f);
  std::fwrite(&magic, sizeof magic, 1, f);
  std::fwrite(&v1, sizeof v1, 1, f);
  const std::string rest(512, '\0');
  std::fwrite(rest.data(), 1, rest.size(), f);
  std::fclose(f);
  CHECK_FALSE(r.open(old_path, &err));
  INFO(err);
  CHECK(err == status_version_mismatch(1));
  CHECK(err.find("version 1 ") != std::string::npos);
  CHECK(err.find("(version " + std::to_string(kStatusVersion) + ")") != std::string::npos);
  CHECK_FALSE(r.is_open());
  CHECK(r.segment_version() == 1);  // fastmm-top reports the refused version on its own
  CHECK_FALSE(r.open(tmp_path("no-such.status"), &err));
  CHECK(r.segment_version() == 0);
  std::remove(old_path.c_str());
  std::remove(path.c_str());
}

TEST_CASE(
    "core.status_segment: kill switch reasons and per-venue kill flags show on the dashboard") {
  StatusSnapshot s = sample();
  std::string frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("KILLED") == std::string::npos);
  CHECK(frame.find("venue_kills=0 kill_flags=0x0") != std::string::npos);

  // One of two venues killed: the state line says so, the venue row names the reason.
  s.venue_count = 2;
  set_status_name(s.venues[1].name, "bybit");
  s.venues[1].killed = 1;
  s.venues[1].kill_reason = static_cast<std::uint8_t>(KillReason::VenueFatal);
  s.kill_flags = 0x4;
  s.venue_kills = 1;
  frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("running  VENUE KILLED") != std::string::npos);
  CHECK(frame.find("VenueFatal") != std::string::npos);
  CHECK(frame.find("venue_kills=1 kill_flags=0x4") != std::string::npos);

  // Global kill: the reason stays in the final frame.
  s.kill_flags |= 1U;
  s.kill_reason = static_cast<std::uint8_t>(KillReason::MaxLoss);
  s.state = StatusRunState::Stopped;
  frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("stopped  KILLED (MaxLoss)") != std::string::npos);

  const std::string path = tmp_path("killed.status");
  StatusWriter w;
  std::string err;
  REQUIRE(w.open(path, &err));
  w.publish(s);
  StatusReader r;
  REQUIRE(r.open(path, &err));
  StatusSnapshot back;
  REQUIRE(r.read(back));
  CHECK(back.kill_flags == s.kill_flags);
  CHECK(back.kill_reason == s.kill_reason);
  CHECK(back.venue_kills == 1);
  CHECK(back.venues[1].killed == 1);
  CHECK(back.venues[1].kill_reason == static_cast<std::uint8_t>(KillReason::VenueFatal));
  CHECK(back.venues[0].killed == 0);
}

TEST_CASE("core.status_segment: multicast feed line and the JSON form") {
  StatusSnapshot s = sample();
  CHECK(format_status(s, s.updated_ns, false).find("k2t0_p50") == std::string::npos);
  StatusFeed& f = s.venues[0].feed;
  f.state = 3;  // live
  f.packets = 1234;
  f.line_packets[0] = 700;
  f.line_packets[1] = 534;
  f.line_skew_max_ns[1] = 12'000;
  f.gaps = 3;
  f.recovered = 17;
  f.kernel_to_t0 = {100, 2'500, 9'000, 20'000, 40'000};
  f.book_recentres = 48;
  std::string frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("k2t0_p50") != std::string::npos);
  CHECK(frame.find("kernel") != std::string::npos);
  CHECK(frame.find("1234") != std::string::npos);
  CHECK(frame.find("2.5 us") != std::string::npos);
  CHECK(frame.find("250.0 us") != std::string::npos);  // tick-to-trade p99.9
  f.backend = 1;
  f.xdp_mode = 3;
  f.xdp_fallback = 5;
  frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("af_xdp/generic") != std::string::npos);
  CHECK(frame.find("fallback=5") != std::string::npos);

  const std::string json = format_status_json(s);
  CHECK(json.find(R"({"kind": "engine", "version": 34,)") == 0);
  CHECK(json.find(R"("engine": "binance-demo")") != std::string::npos);
  CHECK(json.find(R"("tick_to_trade": {"count": 10, "p50_ns": 106495, "p99_ns": 216053, )"
                  R"("p999_ns": 250000, "max_ns": 300000})") != std::string::npos);
  CHECK(json.find(R"("state": "live", "backend": "af_xdp", "xdp_mode": "generic")") !=
        std::string::npos);
  CHECK(json.find(R"("line_packets": [700, 534])") != std::string::npos);
  CHECK(json.find(R"("book_recentres": 48, "book_recentre_failures": 0)") != std::string::npos);
  CHECK(json.find(R"("kernel_to_t0": {"count": 100, "p50_ns": 2500)") != std::string::npos);
  // The venue's recent wire tick-to-trade: the last minute's and hour's p99 in the table.
  s.venues[0].wire_tick_to_trade_1m = {5, 1'000, 7'000, 7'000, 7'000};
  s.venues[0].wire_tick_to_trade_1h = {50, 1'000, 9'000, 9'000, 9'000};
  frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("t2t99_1m") != std::string::npos);
  CHECK(frame.find("7.0 us") != std::string::npos);
  CHECK(frame.find("9.0 us") != std::string::npos);
  CHECK(format_status_json(s).find(R"("wire_tick_to_trade_1m": {"count": 5, "p50_ns": 1000, )") !=
        std::string::npos);
  // The fill audit: a line once a venue has run one.
  CHECK(frame.find("fill audit") == std::string::npos);
  s.venues[0].fill_audits = 12;
  s.venues[0].fill_audit_failures = 1;
  s.venues[0].fill_audit_missing = 2;
  s.venues[0].fill_audit_mismatched = 3;
  frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("fill audit") != std::string::npos);
  CHECK(format_status_json(s).find(
            R"("fill_audit": {"audits": 12, "failures": 1, "missing": 2, "phantom": 0, )"
            R"("mismatched": 3, "duplicates": 0})") != std::string::npos);
  CHECK(json.back() == '\n');
  set_status_name(s.engine_name, "a\"b");
  CHECK(format_status_json(s).find(R"("engine": "a\"b")") != std::string::npos);
}

namespace {
// fastmm-gateway's snapshot: one venue, two attachments, three instruments (one nobody trades).
StatusSnapshot gateway_sample() {
  StatusSnapshot s;
  s.kind = StatusKind::Gateway;
  s.pid = 99;
  s.started_ns = 1'000'000'000;
  s.updated_ns = 61'000'000'000;
  s.state = StatusRunState::Running;
  set_status_name(s.engine_name, "gw");
  s.realized_pnl_raw = 150'000'000;    // 1.5
  s.unrealized_pnl_raw = -50'000'000;  // -0.5
  s.fees_raw = 25'000'000;             // 0.25
  s.pnl_carry_raw = -100'000'000;      // -1
  s.venue_count = 1;
  set_status_name(s.venues[0].name, "sim");
  s.venues[0].md = 2;
  s.venues[0].user = 2;
  s.venues[0].order = 2;
  StatusGateway& g = s.gateway;
  g.net_pnl_raw = -25'000'000;  // -1 + 1.5 - 0.5 - 0.25
  g.gross_raw = 12'000'000'000;
  g.net_raw = -6'000'000'000;
  g.max_loss_raw = 300'000'000;
  g.venues[0].gateway_cancels = 4;
  g.venues[0].refused[5] = 3;  // GatewayRateLimit
  g.attachment_count = 2;
  set_status_name(g.attachments[0].engine, "mm-a");
  g.attachments[0].pid = 1001;
  g.attachments[0].id = 1;
  g.attachments[0].epoch = 7;
  g.attachments[0].attached_ns = 31'000'000'000;
  g.attachments[0].refused[5] = 3;
  set_status_name(g.attachments[1].engine, "mm-b");
  g.attachments[1].pid = 1002;
  g.attachments[1].id = 2;
  g.attachments[1].epoch = 8;
  g.attachments[1].md_dropped = 12;
  s.positions.resize(3);
  set_status_name(s.positions[0].symbol, "BTCUSDT");
  s.positions[0].owner_epoch = 7;
  s.positions[0].traders = 1;
  s.positions[0].qty_raw = 400'000;  // 0.004
  s.positions[0].attachments = 1U << 0U;
  set_status_name(s.positions[1].symbol, "ETHUSDT");
  s.positions[1].owner_epoch = 8;
  s.positions[1].traders = 1;
  s.positions[1].qty_raw = -200'000;  // -0.002
  s.positions[1].attachments = 1U << 1U;
  set_status_name(s.positions[2].symbol, "SOLUSDT");
  return s;
}
}  // namespace

TEST_CASE("core.status_segment: the net position per underlying on the dashboard and in JSON") {
  StatusSnapshot s = sample();
  CHECK(format_status(s, s.updated_ns, false).find("underlying") == std::string::npos);
  CHECK(format_status_json(s).find(R"("underlyings": [])") != std::string::npos);
  set_status_name(s.underlyings[0].name, "BTC");
  s.underlyings[0].known = 1;
  s.underlyings[0].net_raw = -30'000'000;
  s.underlyings[0].max_net_raw = 50'000'000;
  set_status_name(s.underlyings[1].name, "ETH");
  const std::string frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("underlying BTC net=-0.3 max_net=0.5\n") != std::string::npos);
  CHECK(frame.find("underlying ETH net=unknown (no mark) max_net=off\n") != std::string::npos);
  const std::string json = format_status_json(s);
  CHECK(json.find(R"("underlyings": [{"name": "BTC", "net": -0.3, "known": true, "max_net": 0.5}, )"
                  R"({"name": "ETH", "net": 0, "known": false, "max_net": 0}])") !=
        std::string::npos);
  s.kind = StatusKind::Gateway;
  s.gateway.underlyings[0] = s.underlyings[0];
  CHECK(format_status(s, s.updated_ns, false).find("underlying BTC net=-0.3 max_net=0.5\n") !=
        std::string::npos);
  CHECK(format_status_json(s).find(R"("underlyings": [{"name": "BTC", "net": -0.3,)") !=
        std::string::npos);
}

TEST_CASE("core.status_segment: a gateway's snapshot round trips and shows its attachments") {
  const std::string path = tmp_path("gateway.status");
  StatusWriter w;
  std::string err;
  REQUIRE_MESSAGE(w.open(path, &err, StatusTables{0, 8, 8}), err);
  StatusReader r;
  REQUIRE_MESSAGE(r.open(path, &err), err);
  w.publish(gateway_sample());
  StatusSnapshot got;
  REQUIRE(r.read(got));
  CHECK(got.kind == StatusKind::Gateway);
  CHECK(got.gateway.attachment_count == 2);
  CHECK(got.gateway.attachments[1].epoch == 8);
  CHECK(got.positions[1].qty_raw == -200'000);
  CHECK(got.gateway.venues[0].refused[5] == 3);
  w.close();
  std::remove(path.c_str());

  const std::string frame = format_status(got, got.updated_ns, false);
  INFO(frame);
  CHECK(frame.find("gateway=gw pid=99") != std::string::npos);
  CHECK(frame.find("engine=") == std::string::npos);  // not the engine's frame
  CHECK(frame.find("net_pnl=-0.25 realized=1.5 unrealized=-0.5 fees=0.25 carried=-1 "
                   "gross_exposure=120 net_exposure=-60") != std::string::npos);
  CHECK(frame.find("max_loss=3 max_gross_notional=off") != std::string::npos);
  // Each attachment with its instruments, its uptime and its refusals.
  CHECK(frame.find("mm-a") != std::string::npos);
  CHECK(frame.find("sim:BTCUSDT") != std::string::npos);
  CHECK(frame.find("sim:ETHUSDT") != std::string::npos);
  CHECK(frame.find("30s") != std::string::npos);
  CHECK(frame.find("3 (GatewayRateLimit 3)") != std::string::npos);
  // Positions with an owner or a quantity; SOLUSDT has neither.
  CHECK(frame.find("0.004") != std::string::npos);
  CHECK(frame.find("-0.002") != std::string::npos);
  CHECK(frame.find("SOLUSDT") == std::string::npos);
  CHECK(frame.find("live") != std::string::npos);  // the venue table
  CHECK(frame.find("KILLED") == std::string::npos);

  StatusSnapshot killed = got;
  killed.gateway.kill_active = 1;
  killed.kill_flags = 1;
  killed.kill_latched = 1;
  killed.kill_reason = static_cast<std::uint8_t>(KillReason::GatewayOperator);
  const std::string k = format_status(killed, killed.updated_ns, false);
  CHECK(k.find("ACCOUNT KILLED (GatewayOperator)  LATCHED") != std::string::npos);

  const std::string json = format_status_json(got);
  INFO(json);
  CHECK(json.find(R"({"kind": "gateway", "version": 34,)") == 0);
  CHECK(json.find(R"("gateway": "gw")") != std::string::npos);
  CHECK(json.find(R"("net_pnl": -0.25, "realized": 1.5)") != std::string::npos);
  CHECK(json.find(R"("engine": "mm-a", "pid": 1001)") != std::string::npos);
  CHECK(json.find(R"("instruments": [{"venue": "sim", "symbol": "BTCUSDT"}])") !=
        std::string::npos);
  CHECK(json.find(R"({"venue": "sim", "symbol": "ETHUSDT", "qty": -0.002, "owner_epoch": 8, )"
                  R"("shared": false, "traders": 1, "unattributed": 0, "unexplained": 0})") !=
        std::string::npos);
  CHECK(json.find(R"("GatewayRateLimit": 3)") != std::string::npos);
  CHECK(json.find(R"("venues": [{"name": "sim", "md": "live")") != std::string::npos);
  CHECK(json.find(R"("events")") == std::string::npos);  // no engine counters
  CHECK(json.back() == '\n');
  CHECK(default_gateway_status_path("gw") == "/dev/shm/fastmm-gw.gw.status");
}

TEST_CASE("core.status_segment: a shared instrument shows its traders and what nobody holds") {
  StatusSnapshot s = gateway_sample();
  // Both attachments trade SOLUSDT: no single owner, 0.001 nobody's, the account 0.0005 off.
  StatusPosition& p = s.positions[2];
  p.shared = 1;
  p.traders = 2;
  p.qty_raw = 300'000;
  p.unattributed_raw = 100'000;
  p.attachments = (1U << 0U) | (1U << 1U);
  std::string frame = format_status(s, s.updated_ns, false);
  INFO(frame);
  CHECK(frame.find("sim:BTCUSDT,sim:SOLUSDT") != std::string::npos);
  CHECK(frame.find("sim:ETHUSDT,sim:SOLUSDT") != std::string::npos);
  CHECK(frame.find("shared x2  unattributed=0.001\n") != std::string::npos);
  CHECK(frame.find("UNEXPLAINED") == std::string::npos);
  p.unexplained_raw = -50'000;
  frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("shared x2  unattributed=0.001  UNEXPLAINED=-0.0005\n") != std::string::npos);
  const std::string json = format_status_json(s);
  CHECK(json.find(R"("symbol": "SOLUSDT", "qty": 0.003, "owner_epoch": 0, "shared": true, )"
                  R"("traders": 2, "unattributed": 0.001, "unexplained": -0.0005})") !=
        std::string::npos);
  CHECK(json.find(R"("instruments": [{"venue": "sim", "symbol": "BTCUSDT"}, )"
                  R"({"venue": "sim", "symbol": "SOLUSDT"}])") != std::string::npos);
}

TEST_CASE("core.status_segment: balances in the frame and the JSON form") {
  StatusSnapshot s;
  s.state = StatusRunState::Running;
  s.venue_count = 1;
  set_status_name(s.venues[0].name, "okx");
  s.balance_count = 2;
  set_status_name(s.balances[0].asset, "USDT");
  s.balances[0].known = 1;
  s.balances[0].free_raw = 4'000'000'000;  // 40
  s.balances[0].locked_raw = 6'000'000'000;
  s.balances[0].total_raw = 10'000'000'000;
  s.balances[0].equity_raw = 10'000'000'000;
  s.balances[0].as_of_ns = 1'790'000'000'000'000'000;
  set_status_name(s.balances[1].asset, "BTC");  // not reported: no line
  const std::string frame = format_status(s, 0, false);
  CHECK(frame.find("balance    okx USDT free=40 locked=60 total=100\n") != std::string::npos);
  CHECK(frame.find("BTC") == std::string::npos);
  const std::string json = format_status_json(s);
  CHECK(json.find(R"("balances": [{"venue": "okx", "asset": "USDT", "account": false, )"
                  R"("known": true, "free": 40, "locked": 60, "total": 100, "equity": 100, )"
                  R"("maintenance": 0, "as_of_ns": 1790000000000000000}, {"venue": "okx", )"
                  R"("asset": "BTC", "account": false, "known": false)") != std::string::npos);
}

TEST_CASE("core.status_segment: the pool treasuries' counters in the frame and the JSON form") {
  StatusSnapshot s;
  s.state = StatusRunState::Running;
  CHECK(format_status(s, 0, false).find("treasury") == std::string::npos);
  CHECK(format_status_json(s).find(R"("treasury": {"pools": 0, "in_flight": 0, )") !=
        std::string::npos);
  s.treasury.pools = 1;
  s.treasury.in_flight = 1;
  s.treasury.sent = 3;
  s.treasury.done = 2;
  s.treasury.limited = 4;
  CHECK(format_status(s, 0, false)
            .find("treasury   pools=1 in_flight=1 sent=3 done=2 failed=0 timed_out=0 limited=4 "
                  "dry_run_plans=0 errors=0\n") != std::string::npos);
  CHECK(format_status_json(s).find(R"("treasury": {"pools": 1, "in_flight": 1, "plans": 0, )"
                                   R"("dry_run_plans": 0, "sent": 3, "done": 2, "failed": 0, )") !=
        std::string::npos);
}

TEST_CASE("core.status_segment: the parameter updates applied, and the control socket's pending") {
  StatusSnapshot s;
  s.state = StatusRunState::Running;
  s.updated_ns = 10'000'000'000;
  CHECK(format_status(s, s.updated_ns, false).find("params") == std::string::npos);
  CHECK(format_status_json(s).find(
            R"("params": {"applied": 0, "last_seq": 0, "last_ns": 0, "last_origin": "strategy", )"
            R"("last_source": "", "control_published": 0, "control_applied": 0, )"
            R"("pending": false})") != std::string::npos);
  s.param_updates = 4;
  s.param_last_seq = 3;
  s.param_last_ns = 8'000'000'000;
  s.param_last_origin = static_cast<std::uint8_t>(ParamUpdateMsg::Origin::Control);
  std::memcpy(s.param_last_source, "scheduled:drain", 15);
  s.param_control_published = 4;
  s.param_control_applied = 3;
  const std::string frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("params     applied=4 last_seq=3 origin=control source=scheduled:drain 2.0s ago"
                   "  control published=4 applied=3  PENDING\n") != std::string::npos);
  CHECK(format_status_json(s).find(
            R"("params": {"applied": 4, "last_seq": 3, "last_ns": 8000000000, )"
            R"("last_origin": "control", "last_source": "scheduled:drain", )"
            R"("control_published": 4, "control_applied": 3, "pending": true})") !=
        std::string::npos);
  s.param_control_applied = 4;
  CHECK(format_status(s, s.updated_ns, false).find("PENDING") == std::string::npos);
  CHECK(format_status_json(s).find(R"("pending": false})") != std::string::npos);
}

TEST_CASE("core.status_segment: the order budgets and the risk bucket in the frame and JSON") {
  StatusSnapshot s;
  s.state = StatusRunState::Running;
  s.venue_count = 1;
  std::memcpy(s.venues[0].name, "binance", 7);
  CHECK(format_status(s, 0, false).find("order budget") == std::string::npos);
  s.venues[0].budget_known = 1;
  s.venues[0].orders_10s = {10'000, 88, 90, 100};
  s.venues[0].orders_1d = {86'400'000, 1200, 180000, 200000};
  s.venues[0].weight = {60'000, 40, 5400, 6000};
  s.venues[0].refused_orders_10s = 7;
  s.risk_tokens = 0;
  s.risk_token_wait_ns = 15'000'000;
  s.risk_orders_per_sec = 49;
  s.risk_burst = 40;
  const std::string frame = format_status(s, 0, false);
  CHECK(frame.find("order budget") != std::string::npos);
  CHECK(frame.find("88/90 (100)") != std::string::npos);
  CHECK(frame.find("0/7/0/0/0") != std::string::npos);
  CHECK(frame.find("risk bucket tokens=0 of burst=40 at 49/s  EMPTY, next in 15.0 ms") !=
        std::string::npos);
  s.venues[0].budget_paused = 1;
  CHECK(format_status(s, 0, false).find("PAUSED") != std::string::npos);
  const std::string json = format_status_json(s);
  CHECK(json.find(R"("risk_bucket": {"tokens": 0, "wait_ns": 15000000, "orders_per_sec": 49, )"
                  R"("burst": 40})") != std::string::npos);
  CHECK(json.find(R"("budget": {"known": true, "paused": true, "orders_10s": {"window_ms": 10000, )"
                  R"("used": 88, "admits": 90, "limit": 100})") != std::string::npos);
  CHECK(json.find(R"("refused": {"weight": 0, "orders_10s": 7, )") != std::string::npos);
}

TEST_CASE("core.status_segment: the perp table in the frame and the JSON form") {
  StatusSnapshot s;
  s.state = StatusRunState::Running;
  s.venue_count = 1;
  set_status_name(s.venues[0].name, "okx");
  s.perps.resize(1);
  StatusPerp& p = s.perps[0];
  set_status_name(p.symbol, "BTC-USDT-SWAP");
  p.mark_raw = 6'400'010'000'000;   // 64000.1
  p.index_raw = 6'400'050'000'000;  // 64000.5
  p.funding_rate = 0.0001;
  p.funding_interval_ns = 8 * 3'600'000'000'000;
  p.next_funding_ns = 1'790'000'000'000'000'000;
  p.mark_age_ns = 200'000'000;
  p.funding_age_ns = 30'000'000'000;
  p.valued_at_mark = 1;
  p.reports = 7;
  const std::string frame = format_status(s, 0, false);
  CHECK(frame.find("perp       okx BTC-USDT-SWAP mark=64000.1 (valued) index=64000.5 "
                   "funding=1.0000bp/8h\n") != std::string::npos);
  const std::string json = format_status_json(s);
  CHECK(json.find(R"("perps": [{"venue": "okx", "symbol": "BTC-USDT-SWAP", "mark": 64000.1, )"
                  R"("index": 64000.5, "funding_rate": 0.0001, "funding_interval_ns": )"
                  R"(28800000000000, "next_funding_ns": 1790000000000000000, "open_interest": 0, )"
                  R"("mark_age_ns": 200000000, "funding_age_ns": 30000000000, "mark_stale": )"
                  R"(false, "funding_stale": false, "valued_at_mark": true, "reports": 7}])") !=
        std::string::npos);
}

TEST_CASE("core.status_segment: the quote table and the strategy's metrics in the frame and JSON") {
  StatusSnapshot s;
  s.state = StatusRunState::Running;
  CHECK(format_status(s, 0, false).find("quotes") == std::string::npos);
  s.quotes.resize(1);
  set_status_name(s.quotes[0].symbol, "BTCUSDT");
  LiveQuoteInstrument& q = s.quotes[0].q;
  q.position_raw = 2'000'000;  // 0.02
  LiveQuoteSide& bid = q.sides[0];
  bid.desired_px_raw = 9'990'000'000;  // 99.9
  bid.desired_qty_raw = 1'000'000;     // 0.01
  bid.desired_levels = 1;
  bid.block = QuoteBlock::Refused;
  bid.reason = RejectReason::RateLimit;
  bid.block_since_ns = 5'000'000'000;
  LiveQuoteSide& ask = q.sides[1];
  std::memcpy(ask.note.reason, "inventory_cap", 13);
  ask.note.budget_raw = 50'000'000'000;  // 500
  s.metric_count = 1;
  set_status_name(s.metrics[0].name, "alloc_btc");
  s.metrics[0].value = 0.4;

  const std::string frame = format_status(s, 65'000'000'000, false);
  CHECK(frame.find("quotes") != std::string::npos);
  CHECK(frame.find("99.9 x 0.01") != std::string::npos);
  CHECK(frame.find("refused:RateLimit") != std::string::npos);
  CHECK(frame.find("1m00s") != std::string::npos);
  CHECK(frame.find("inventory_cap (500)") != std::string::npos);
  CHECK(frame.find("metrics    alloc_btc=0.4") != std::string::npos);

  const std::string json = format_status_json(s);
  CHECK(json.find(R"("quotes": [{"symbol": "BTCUSDT", "venue": 0, "position": "0.02", )") !=
        std::string::npos);
  CHECK(json.find(R"("buy": {"asked_px": "99.9", "asked_qty": "0.01", "asked_levels": 1, )") !=
        std::string::npos);
  CHECK(json.find(R"("obstacle": "refused", "refusal": "RateLimit", "since_ns": 5000000000, )") !=
        std::string::npos);
  CHECK(json.find(R"("note": "inventory_cap", "budget": "500", )") != std::string::npos);
  CHECK(json.find(R"("metrics": {"alloc_btc": 0.4})") != std::string::npos);
}

TEST_CASE("core.status_segment: reduce-only mode in the frame and the JSON form") {
  StatusSnapshot s = sample();
  CHECK(format_status(s, s.updated_ns, false).find("REDUCE-ONLY") == std::string::npos);
  CHECK(format_status_json(s).find(
            R"("reduce_only": {"session": false, "venues": 0, "instruments": 0})") !=
        std::string::npos);
  s.reduce_only_venues = 2;
  s.reduce_only_instruments = 3;
  s.quotes.resize(1);
  set_status_name(s.quotes[0].symbol, "BTCUSDT");
  s.quotes[0].q.reduce_only = 1;
  std::string frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("  REDUCE-ONLY (3 instruments)") != std::string::npos);
  CHECK(frame.find("reduce     session=off venues=0x2 instruments=3\n") != std::string::npos);
  const std::string json = format_status_json(s);
  CHECK(json.find(R"("reduce_only": {"session": false, "venues": 2, "instruments": 3})") !=
        std::string::npos);
  CHECK(json.find(R"("mid": "0", "reduce_only": true)") != std::string::npos);
  s.reduce_only = 1;
  frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("  REDUCE-ONLY  ") != std::string::npos);
  CHECK(frame.find("reduce     session=on") != std::string::npos);
}

TEST_CASE("core.status_segment: the pools' transfer lanes in the frame and the JSON form") {
  StatusSnapshot s;
  s.state = StatusRunState::Running;
  CHECK(format_status(s, 0, false).find("transfers  ") == std::string::npos);
  s.lanes.pools = 1;
  s.lanes.sweeping = 1;
  s.lanes.in_flight = 2;
  s.lanes.used_day = 40;
  s.lanes.requested = 42;
  s.lanes.done = 40;
  s.lanes.breaker = static_cast<std::uint8_t>(BreakerState::Paused);
  const std::string frame = format_status(s, 0, false);
  CHECK(frame.find("transfers  pools=1 sweeping=1 dry_run=0 breaker=paused in_flight=2") !=
        std::string::npos);
  CHECK(frame.find("day=40 requested=42") != std::string::npos);
  CHECK(format_status_json(s).find(R"("transfers": {"pools": 1, "sweeping": 1, "dry_run": 0, )"
                                   R"("breaker": "paused", "in_flight": 2, )") !=
        std::string::npos);
}

TEST_CASE("core.status_segment: the scheduled windows, open or not, and their next edges") {
  StatusSnapshot s = sample();
  CHECK(format_status(s, s.updated_ns, false).find("windows") == std::string::npos);
  CHECK(format_status_json(s).find(R"("windows": [])") != std::string::npos);
  set_status_name(s.tzdata, "2026e");
  s.window_count = 2;
  set_status_name(s.windows[0].name, "reopen");
  s.windows[0].action = static_cast<std::uint8_t>(WindowAction::ReduceOnly);
  s.windows[0].open = 1;
  s.windows[0].next_edge_s = 1773016200;  // 2026-03-09 00:30Z
  set_status_name(s.windows[1].name, "cpi");
  s.windows[1].next_edge_s = kNoEdge;
  s.updated_ns = 1773015000LL * 1'000'000'000;
  const std::string frame = format_status(s, s.updated_ns, false);
  CHECK(frame.find("WINDOW reopen") != std::string::npos);
  CHECK(
      frame.find("windows    reopen  reduce_only  OPEN  closes 2026-03-09 00:30Z (in 20m00s)\n") !=
      std::string::npos);
  CHECK(frame.find("           cpi  pull  closed  never again\n") != std::string::npos);
  const std::string json = format_status_json(s);
  CHECK(json.find(R"("tzdata": "2026e", "windows": [{"name": "reopen", "action": "reduce_only", )"
                  R"("open": true, "next_edge_s": 1773016200}, {"name": "cpi", "action": "pull", )"
                  R"("open": false, "next_edge_s": null}])") != std::string::npos);
}
