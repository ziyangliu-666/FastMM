// fastmm-gateway on a Bybit linear perpetual (a scripted fake Bybit v5 in the test process): a
// funding payment on the private stream reaches the strategy that owns the instrument and the
// gateway's account, each books it once however often it is delivered, and the strategy's store
// holds one row for it. The gateway and the strategy are real child processes.
#include "../venues/fake_venue_util.hpp"
#include "process_util.hpp"

#include "fastmm/core/journal.hpp"
#include "fastmm/core/status_segment.hpp"
#include "fastmm/live/session.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

using namespace fastmm;
using namespace fastmm::integration;
using namespace fastmm::venues::test;

#if defined(FASTMM_LIVE_EXE) && defined(FASTMM_GATEWAY_EXE)

namespace {

constexpr const char* kKey = "fake-key";
constexpr const char* kSecret = "fake-secret";

std::string order_event(const std::string& link, const char* status) {
  return R"({"id":"o","topic":"order","creationTime":1789299700474,"data":[{"category":"linear","symbol":"BTCUSDT","orderId":"oid-)" +
         link + R"(","orderLinkId":")" + link +
         R"(","side":"Buy","positionIdx":0,"orderType":"Limit","price":"59000","qty":"0.001","timeInForce":"PostOnly","orderStatus":")" +
         status +
         R"(","leavesQty":"0.001","cumExecQty":"0","reduceOnly":false,"createdTime":"1789299700444","updatedTime":"1789299700457","rejectReason":"EC_NoError"}]})";
}

// Bybit's funding execution: execType Funding, execFee positive when the account paid.
std::string funding_frame(const char* id, const char* fee) {
  return std::string(
             R"({"topic":"execution","id":"f","creationTime":1789315200010,"data":[{"category":"linear","symbol":"BTCUSDT","execFee":")") +
         fee + R"(","execId":")" + id +
         R"(","execPrice":"60000","execQty":"0.2","execType":"Funding","orderId":"f-order","orderLinkId":"","orderType":"UNKNOWN","side":"Buy","execTime":"1789315200000","isMaker":false,"feeCurrency":""}]})";
}

constexpr const char* kEmptyList =
    R"({"retCode":0,"retMsg":"OK","result":{"list":[],"nextPageCursor":"","category":"linear"},"retExtInfo":{},"time":1789299704000})";

// A Bybit linear account with no position and nothing open, whose streams stay up.
struct FakeBybit {
  FakeVenueServer srv;
  std::string info = fastmm::test::fixture("bybit/linear_instruments_info.json");
  std::string time = fastmm::test::fixture("bybit/server_time.json");
  std::string mode = fastmm::test::fixture("bybit/linear_position_list.json");
  std::string snapshot = fastmm::test::fixture("bybit/orderbook50_snapshot.json");
  std::mutex mu;
  net::WsSession* private_session = nullptr;  // server thread only
  // The account's positions by settle coin: none, or `mode`'s (Sell 0.015 BTCUSDT).
  std::atomic<bool> report_position{false};

  static std::string pong(std::string_view t) {
    return R"({"success":true,"ret_msg":"pong","conn_id":"c","req_id":")" + json_str(t, "req_id") +
           R"(","op":"pong"})";
  }

  // The server thread answers from the strings below: stop it before they go (members are
  // destroyed after this body, srv last).
  ~FakeBybit() { srv.stop(); }
  FakeBybit(const FakeBybit&) = delete;
  FakeBybit& operator=(const FakeBybit&) = delete;

  FakeBybit() {
    const auto json = [](const std::string& body) {
      return [body](const net::HttpRequest&) { return net::HttpServerResponse::json(200, body); };
    };
    srv.route("GET", "/v5/market/time", json(time));
    srv.route("GET", "/v5/market/instruments-info", json(info));
    srv.route("GET", "/v5/position/list", [this](const net::HttpRequest& r) {
      srv.record("positions", std::string(r.query));
      const bool by_symbol = r.query.find("symbol=") != std::string_view::npos;
      return net::HttpServerResponse::json(200, by_symbol || report_position ? mode : kEmptyList);
    });
    srv.route("GET", "/v5/order/realtime", json(kEmptyList));
    srv.route("GET", "/v5/execution/list", [this](const net::HttpRequest& r) {
      srv.record("executions", std::string(r.query));
      return net::HttpServerResponse::json(200, kEmptyList);
    });
    srv.route("POST", "/v5/order/cancel-all", [](const net::HttpRequest&) {
      return net::HttpServerResponse::json(
          200,
          R"({"retCode":0,"retMsg":"OK","result":{"list":[],"success":"1"},"retExtInfo":{},"time":1789299704000})");
    });
    srv.on_ws_text("/v5/public/linear", [this](net::WsSession& s, std::string_view t) {
      const std::string op = json_str(t, "op");
      if (op == "ping") {
        s.send_text(pong(t));
      } else if (op == "subscribe") {
        s.send_text(R"({"success":true,"ret_msg":"subscribe","conn_id":"c1","req_id":")" +
                    json_str(t, "req_id") + R"(","op":"subscribe"})");
        if (t.find("orderbook.50.BTCUSDT") != std::string_view::npos) s.send_text(snapshot);
      }
    });
    srv.on_ws_text("/v5/private", [this](net::WsSession& s, std::string_view t) {
      const std::string op = json_str(t, "op");
      if (op == "ping") {
        s.send_text(pong(t));
      } else if (op == "auth") {
        s.send_text(R"({"success":true,"ret_msg":"","op":"auth","conn_id":"p1"})");
      } else if (op == "subscribe") {
        private_session = &s;
        srv.record("private_subscribe", std::string(t));
        s.send_text(R"({"success":true,"ret_msg":"","op":"subscribe","conn_id":"p1","req_id":")" +
                    json_str(t, "req_id") + R"("})");
      }
    });
    srv.on_ws_text("/v5/trade", [this](net::WsSession& s, std::string_view t) {
      const std::string op = json_str(t, "op");
      if (op == "ping") {
        s.send_text(R"({"op":"pong","retCode":0,"retMsg":"OK"})");
        return;
      }
      if (op == "auth") {
        s.send_text(R"({"retCode":0,"retMsg":"OK","op":"auth","connId":"t1"})");
        return;
      }
      const std::string link = json_str(t, "orderLinkId");
      s.send_text(R"({"reqId":")" + json_str(t, "reqId") + R"(","retCode":0,"retMsg":"OK","op":")" +
                  op + R"(","data":{"orderId":"oid-)" + link + R"(","orderLinkId":")" + link +
                  R"("},"retExtInfo":{},"header":{},"connId":"t1"})");
      if (private_session == nullptr) return;
      if (op == "order.create") private_session->send_text(order_event(link, "New"));
      if (op == "order.cancel") private_session->send_text(order_event(link, "Cancelled"));
    });
    srv.start();
  }
};

// One program's files: its configuration, log, status, and journal directory (store inside).
struct Files {
  std::string config;
  std::string journal_dir;
  std::string status;
  std::string log;
};

Files write_files(const FakeBybit& b, const std::string& stem) {
  Files f;
  f.config = tmp_path(stem + ".toml");
  f.journal_dir = tmp_path(stem + "-runs");
  f.status = tmp_path(stem + ".status");
  f.log = f.config + ".log";
  remove_all_of({f.config, f.journal_dir, f.status, f.log, f.config + ".gw", f.config + ".gw.log"});
  std::ofstream out(f.config, std::ios::trunc);
  REQUIRE(out.good());
  out << "[engine]\nname = \"" << stem << "\"\ncpu = -1\nspin_mode = \"adaptive\"\n"
      << "journal = true\njournal_dir = \"" << f.journal_dir << "\"\nepoch_file = \""
      << f.journal_dir << "/epoch\"\nkill_file = \"" << f.journal_dir << "/kill\"\n"
      << "post_only = true\nsupports_replace = false\n\n"
      << "[venues.bybit_linear]\nkind = \"bybit\"\ncategory = \"linear\"\n"
      << "ws_url = \"" << b.srv.ws_base() << "/v5/public/linear\"\n"
      << "ws_api_url = \"" << b.srv.ws_base() << "/v5/trade\"\n"
      << "ws_private_url = \"" << b.srv.ws_base() << "/v5/private\"\n"
      << "rest_url = \"" << b.srv.http_base() << "\"\n"
      << "api_key = \"" << kKey << "\"\napi_secret = \"" << kSecret << "\"\n"
      << "supports_replace = false\n\n"
      << "[[instruments]]\nvenue = \"bybit_linear\"\nsymbol = \"BTCUSDT\"\nbase = \"BTC\"\n"
      << "quote = \"USDT\"\nasset_class = \"perpetual\"\ntick = \"0.10\"\nlot = \"0.001\"\n"
      << "min_qty = \"0.001\"\nmax_qty = \"100\"\nmin_notional = \"5\"\nenabled = true\n\n"
      << "[strategy]\nname = \"basic_mm\"\n\n[strategy.params]\nhalf_spread_bps = 50.0\n"
      << "skew_bps_per_unit = 0.5\nquote_qty = 0.001\nmax_inventory = 0.003\n"
      << "requote_threshold_ticks = 30\npull_on_stale_ms = 60000\nlevels = 1\n\n"
      << "[risk]\nmax_order_qty = \"0.002\"\nmax_order_notional = \"300\"\n"
      << "max_position = \"0.003\"\nmax_open_orders = 4\nprice_collar_bps = 500\n"
      << "fat_finger_bps = 2000\nstale_md_ms = 60000\nmax_loss = \"1000\"\n"
      << "orders_per_sec = 5\nburst = 5\n\n[logging]\nlevel = \"info\"\n";
  out.close();
  return f;
}

std::optional<StatusSnapshot> read_status(const std::string& path) {
  StatusReader r;
  std::string err;
  if (!r.open(path, &err)) return std::nullopt;
  StatusSnapshot s;
  if (!r.read(s)) return std::nullopt;
  return s;
}

// The Funding events the strategy's journals hold, by venue id.
std::vector<std::string> journal_funding(const Files& f) {
  std::vector<std::string> ids;
  for (const auto& e : std::filesystem::directory_iterator(f.journal_dir)) {
    if (e.path().extension() != ".fmj") continue;
    JournalReader r;
    REQUIRE(r.open(e.path().string()).has_value());
    r.for_each([&](const EventHeader* h) {
      if (h->type == EventType::Funding)
        ids.emplace_back(msg_cast<FundingMsg>(h).funding_id.view());
    });
  }
  return ids;
}

}  // namespace

TEST_CASE("gateway funding: a payment reaches the owner and the account, each books it once") {
  FakeBybit bybit;
  const Files gw = write_files(bybit, "gw-funding-gw");
  const Files st = write_files(bybit, "gw-funding-a");
  const std::string socket = gw.config + ".gw";
  const std::string gw_log = gw.config + ".gw.log";
  const pid_t gateway = spawn_process(FASTMM_GATEWAY_EXE,
                                      {"--config",
                                       gw.config,
                                       "--socket",
                                       socket,
                                       "--log",
                                       gw_log,
                                       "--status",
                                       gw.status,
                                       "--duration",
                                       "120s"});
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        return std::filesystem::exists(socket) &&
                               !bybit.srv.frames("private_subscribe").empty();
                      },
                      20000),
                  "the gateway did not come up: " << fastmm::test::read_file(gw_log));
  const pid_t strategy = spawn_process(FASTMM_LIVE_EXE,
                                       {"--config",
                                        st.config,
                                        "--duration",
                                        "120s",
                                        "--status",
                                        st.status,
                                        "--log",
                                        st.log,
                                        "--gateway",
                                        socket,
                                        "--no-control"});
  // Attached: the gateway routes the instrument to it from here on.
  REQUIRE_MESSAGE(
      wait_until(
          [&] { return fastmm::test::read_file(gw_log).find(" attached: ") != std::string::npos; },
          20000),
      "the strategy did not attach: " << fastmm::test::read_file(st.log));

  // Funding paid (0.5 USDT), delivered twice: a stream that repeats itself, or the stream and a
  // replay of execution/list.
  bybit.srv.send_to("/v5/private", funding_frame("fund-1", "0.5"));
  bybit.srv.send_to("/v5/private", funding_frame("fund-1", "0.5"));
  const std::int64_t paid = Notional::from_decimal("-0.5").value().raw;
  // The account: its realized PnL on this venue is the payment, once.
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        const auto s = read_status(gw.status);
                        return s && s->gateway.venues[0].realized_raw == paid;
                      },
                      20000),
                  "the account did not book it: " << fastmm::test::read_file(gw_log));
  // The owner: its realized PnL too (published with its status about once a second).
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        const auto s = read_status(st.status);
                        return s && s->realized_pnl_raw == paid;
                      },
                      20000),
                  "the strategy did not book it: " << fastmm::test::read_file(st.log));
  // A second payment, after the first was booked everywhere.
  bybit.srv.send_to("/v5/private", funding_frame("fund-2", "-0.2"));
  const std::int64_t both = Notional::from_decimal("-0.3").value().raw;
  REQUIRE(wait_until(
      [&] {
        const auto a = read_status(gw.status);
        const auto s = read_status(st.status);
        return a && s && a->gateway.venues[0].realized_raw == both && s->realized_pnl_raw == both;
      },
      20000));

  REQUIRE(::kill(strategy, SIGTERM) == 0);
  CHECK(reap(strategy) == live::kExitOk);
  REQUIRE(::kill(gateway, SIGTERM) == 0);
  CHECK(reap(gateway) == live::kExitOk);

  // Both deliveries reached the owner; its engine booked one.
  std::vector<std::string> ids = journal_funding(st);
  std::sort(ids.begin(), ids.end());
  CHECK(ids == std::vector<std::string>{"fund-1", "fund-1", "fund-2"});
  store::register_builtin_backends();
  auto reader = store::StoreRegistry::instance().make_reader("sqlite");
  REQUIRE(reader != nullptr);
  store::BackendOptions opts;
  opts.engine_name = "gw-funding-a";
  opts.default_dir = st.journal_dir;
  opts.read_only = true;
  REQUIRE(reader->open(opts).has_value());
  auto rows = reader->funding(store::QueryFilter{});
  REQUIRE(rows.has_value());
  REQUIRE(rows->rows.size() == 2);
  CHECK(rows->rows[0][2] == "-0.5");
  CHECK(rows->rows[1][2] == "0.2");
}

TEST_CASE(
    "gateway funding: on a shared instrument without a primary the account books a payment once "
    "and no strategy does") {
  FakeBybit bybit;
  const Files gw = write_files(bybit, "gw-fsh-gw");
  {
    std::ofstream out(gw.config, std::ios::app);
    out << "\n[gateway.shared.\"bybit_linear:BTCUSDT\"]\n";
  }
  const Files a = write_files(bybit, "gw-fsh-a");
  const Files b = write_files(bybit, "gw-fsh-b");
  const std::string socket = gw.config + ".gw";
  const std::string gw_log = gw.config + ".gw.log";
  const pid_t gateway = spawn_process(FASTMM_GATEWAY_EXE,
                                      {"--config",
                                       gw.config,
                                       "--socket",
                                       socket,
                                       "--log",
                                       gw_log,
                                       "--status",
                                       gw.status,
                                       "--duration",
                                       "120s"});
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        return std::filesystem::exists(socket) &&
                               !bybit.srv.frames("private_subscribe").empty();
                      },
                      20000),
                  "the gateway did not come up: " << fastmm::test::read_file(gw_log));
  std::vector<pid_t> strategies;
  for (const Files* f : {&a, &b}) {
    strategies.push_back(spawn_process(FASTMM_LIVE_EXE,
                                       {"--config",
                                        f->config,
                                        "--duration",
                                        "120s",
                                        "--status",
                                        f->status,
                                        "--log",
                                        f->log,
                                        "--gateway",
                                        socket,
                                        "--no-control"}));
  }
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        const auto s = read_status(gw.status);
                        return s && !s->positions.empty() && s->positions[0].traders == 2;
                      },
                      20000),
                  "both did not attach: " << fastmm::test::read_file(gw_log));

  bybit.srv.send_to("/v5/private", funding_frame("fund-s", "0.5"));
  bybit.srv.send_to("/v5/private", funding_frame("fund-s", "0.5"));
  const std::int64_t paid = Notional::from_decimal("-0.5").value().raw;
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        const auto s = read_status(gw.status);
                        return s && s->gateway.venues[0].realized_raw == paid;
                      },
                      20000),
                  "the account did not book it: " << fastmm::test::read_file(gw_log));
  // A second payment: once it is in the account, the first has passed every strategy's ring.
  bybit.srv.send_to("/v5/private", funding_frame("fund-t", "0.25"));
  const std::int64_t both = Notional::from_decimal("-0.75").value().raw;
  REQUIRE(wait_until(
      [&] {
        const auto s = read_status(gw.status);
        return s && s->gateway.venues[0].realized_raw == both;
      },
      20000));
  for (const pid_t pid : strategies) {
    REQUIRE(::kill(pid, SIGTERM) == 0);
    CHECK(reap(pid) == live::kExitOk);
  }
  // A read can meet the gateway rewriting the file; the next one gets it.
  std::optional<StatusSnapshot> last;
  REQUIRE(wait_until([&] { return (last = read_status(gw.status)).has_value(); }, 5000));
  CHECK(last->gateway.venues[0].realized_raw == both);
  REQUIRE(::kill(gateway, SIGTERM) == 0);
  CHECK(reap(gateway) == live::kExitOk);
  for (const Files* f : {&a, &b}) {
    INFO(f->config);
    CHECK(journal_funding(*f).empty());
    const auto s = read_status(f->status);
    REQUIRE(s.has_value());
    CHECK(s->realized_pnl_raw == 0);
  }
}

#endif  // FASTMM_LIVE_EXE && FASTMM_GATEWAY_EXE

#if defined(FASTMM_LIVE_EXE) && defined(FASTMM_GATEWAY_EXE)

TEST_CASE(
    "gateway funding: a shared instrument's venue position reaches no strategy, and one the "
    "strategies do not hold shows as unexplained") {
  FakeBybit bybit;
  bybit.report_position = true;  // the venue holds -0.015 that no strategy's store knows
  const Files gw = write_files(bybit, "gw-psh-gw");
  {
    std::ofstream out(gw.config, std::ios::app);
    out << "\n[gateway.shared.\"bybit_linear:BTCUSDT\"]\n";
  }
  const Files a = write_files(bybit, "gw-psh-a");
  const Files b = write_files(bybit, "gw-psh-b");
  const std::string socket = gw.config + ".gw";
  const std::string gw_log = gw.config + ".gw.log";
  const pid_t gateway = spawn_process(FASTMM_GATEWAY_EXE,
                                      {"--config",
                                       gw.config,
                                       "--socket",
                                       socket,
                                       "--log",
                                       gw_log,
                                       "--status",
                                       gw.status,
                                       "--duration",
                                       "120s"});
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        return std::filesystem::exists(socket) &&
                               !bybit.srv.frames("private_subscribe").empty();
                      },
                      20000),
                  "the gateway did not come up: " << fastmm::test::read_file(gw_log));
  std::vector<pid_t> strategies;
  for (const Files* f : {&a, &b}) {
    strategies.push_back(spawn_process(FASTMM_LIVE_EXE,
                                       {"--config",
                                        f->config,
                                        "--duration",
                                        "120s",
                                        "--status",
                                        f->status,
                                        "--log",
                                        f->log,
                                        "--gateway",
                                        socket,
                                        "--no-control"}));
  }
  // Each attach reconciles, with the venue's position: the account takes it, and the strategies'
  // shares (their stores: flat) and the unattributed part (nothing) leave all of it unexplained.
  const std::int64_t venue = Qty::from_decimal("-0.015").value().raw;
  std::optional<StatusPosition> p;
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        const auto s = read_status(gw.status);
                        if (!s || s->positions.empty()) return false;
                        p = s->positions[0];
                        return p->traders == 2 && p->qty_raw == venue &&
                               p->unexplained_raw == venue;
                      },
                      20000),
                  "gateway: " << fastmm::test::read_file(gw_log));
  CHECK(p->shared == 1);
  CHECK(p->unattributed_raw == 0);
  // The log says so whenever a share changes. The last such line: one logged before the second
  // strategy's share was seeded names the first alone, and the status counts both traders sooner.
  std::string warned;
  REQUIRE(wait_until(
      [&] {
        const std::string text = fastmm::test::read_file(gw_log);
        const std::size_t at = text.rfind(
            "account position bybit_linear:BTCUSDT -0.015 does not match its strategies' (shared:");
        if (at == std::string::npos) return false;
        warned = text.substr(at, text.find('\n', at) - at);
        return warned.find(" gw-psh-a=") != std::string::npos &&
               warned.find(" gw-psh-b=") != std::string::npos;
      },
      5000));
  INFO(warned);
  CHECK(warned.find(" gw-psh-a=0 ") != std::string::npos);
  CHECK(warned.find(" gw-psh-b=0 ") != std::string::npos);
  CHECK(warned.find("unattributed=0): off by -0.015") != std::string::npos);
  for (const pid_t pid : strategies) {
    REQUIRE(::kill(pid, SIGTERM) == 0);
    CHECK(reap(pid) == live::kExitOk);
  }
  REQUIRE(::kill(gateway, SIGTERM) == 0);
  CHECK(reap(gateway) == live::kExitOk);
  // Neither strategy was given the venue's position as its own.
  for (const Files* f : {&a, &b}) {
    INFO(f->config);
    std::size_t rows = 0;
    for (const auto& e : std::filesystem::directory_iterator(f->journal_dir)) {
      if (e.path().extension() != ".fmj") continue;
      JournalReader r;
      REQUIRE(r.open(e.path().string()).has_value());
      r.for_each([&](const EventHeader* h) {
        if (h->type == EventType::Reconcile &&
            msg_cast<ReconcileMsg>(h).kind == ReconcileMsg::Kind::Position)
          ++rows;
        if (h->type == EventType::PositionUpdate) ++rows;
      });
    }
    CHECK(rows == 0);
  }
}

#endif  // FASTMM_LIVE_EXE && FASTMM_GATEWAY_EXE

#if defined(FASTMM_LIVE_EXE) && defined(FASTMM_GATEWAY_EXE)

namespace {

// Bybit's tickers snapshot (https://bybit-exchange.github.io/docs/v5/websocket/public/ticker).
std::string tickers_frame(const char* mark, const char* index, const char* rate) {
  return std::string(
             R"({"topic":"tickers.BTCUSDT","type":"snapshot","data":{"symbol":"BTCUSDT","tickDirection":"PlusTick","lastPrice":"60010.00","markPrice":")") +
         mark + R"(","indexPrice":")" + index +
         R"(","openInterest":"68744.761","nextFundingTime":"1789315200000","fundingRate":")" +
         rate +
         R"(","fundingIntervalHour":"8","bid1Price":"60000.00","bid1Size":"1","ask1Price":"60010.00","ask1Size":"1"},"cs":24987956059,"ts":1789299710000})";
}

// The PerpState events a program's journals hold, as their mark prices.
std::vector<std::int64_t> journal_marks(const Files& f) {
  std::vector<std::int64_t> marks;
  for (const auto& e : std::filesystem::directory_iterator(f.journal_dir)) {
    if (e.path().extension() != ".fmj") continue;
    JournalReader r;
    REQUIRE(r.open(e.path().string()).has_value());
    r.for_each([&](const EventHeader* h) {
      if (h->type == EventType::PerpState)
        marks.push_back(msg_cast<PerpStateMsg>(h).mark_price.raw);
    });
  }
  return marks;
}

}  // namespace

TEST_CASE(
    "gateway perp state: a venue's mark reaches every attachment and values the account's "
    "position") {
  FakeBybit bybit;
  bybit.report_position = true;  // the account holds -0.015 at 60123.45
  const Files gw = write_files(bybit, "gw-perp-gw");
  {
    std::ofstream out(gw.config, std::ios::app);
    out << "\n[gateway.shared.\"bybit_linear:BTCUSDT\"]\n";
  }
  const Files a = write_files(bybit, "gw-perp-a");
  const Files b = write_files(bybit, "gw-perp-b");
  const std::string socket = gw.config + ".gw";
  const std::string gw_log = gw.config + ".gw.log";
  const pid_t gateway = spawn_process(FASTMM_GATEWAY_EXE,
                                      {"--config",
                                       gw.config,
                                       "--socket",
                                       socket,
                                       "--log",
                                       gw_log,
                                       "--status",
                                       gw.status,
                                       "--duration",
                                       "120s"});
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        return std::filesystem::exists(socket) &&
                               !bybit.srv.frames("private_subscribe").empty();
                      },
                      20000),
                  "the gateway did not come up: " << fastmm::test::read_file(gw_log));
  std::vector<pid_t> strategies;
  for (const Files* f : {&a, &b}) {
    strategies.push_back(spawn_process(FASTMM_LIVE_EXE,
                                       {"--config",
                                        f->config,
                                        "--duration",
                                        "120s",
                                        "--status",
                                        f->status,
                                        "--log",
                                        f->log,
                                        "--gateway",
                                        socket,
                                        "--no-control"}));
  }
  const std::int64_t venue = Qty::from_decimal("-0.015").value_or(Qty{}).raw;
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        const auto s = read_status(gw.status);
                        return s && !s->positions.empty() && s->positions[0].traders == 2 &&
                               s->positions[0].qty_raw == venue;
                      },
                      20000),
                  "gateway: " << fastmm::test::read_file(gw_log));

  // The mark values the account's short: -0.015 * (60000 - 60123.45) = 1.85175.
  bybit.srv.send_to("/v5/public/linear", tickers_frame("60000.00", "59990.00", "0.0001"));
  const std::int64_t up = Notional::from_decimal("1.85175").value_or(Notional{}).raw;
  const std::int64_t mark = Price::from_decimal("60000").value_or(Price{}).raw;
  REQUIRE_MESSAGE(wait_until(
                      [&] {
                        const auto s = read_status(gw.status);
                        return s && s->gateway.venues[0].unrealized_raw == up &&
                               s->perps.size() == 1 && s->perps[0].valued_at_mark == 1 &&
                               s->perps[0].mark_raw == mark;
                      },
                      20000),
                  "the account did not value it at the mark: " << fastmm::test::read_file(gw_log));
  const StatusSnapshot s = read_status(gw.status).value_or(StatusSnapshot{});
  CHECK(std::string_view(s.perps[0].symbol) == "BTCUSDT");
  CHECK(s.perps[0].index_raw == Price::from_decimal("59990").value_or(Price{}).raw);
  CHECK(s.perps[0].funding_rate == doctest::Approx(0.0001));
  // A second mark: -0.015 * (60200 - 60123.45) = -1.14825.
  bybit.srv.send_to("/v5/public/linear", tickers_frame("60200.00", "60190.00", "0.0001"));
  const std::int64_t down = Notional::from_decimal("-1.14825").value_or(Notional{}).raw;
  const std::int64_t last = Price::from_decimal("60200").value_or(Price{}).raw;
  REQUIRE(wait_until(
      [&] {
        const auto st = read_status(gw.status);
        return st && st->gateway.venues[0].unrealized_raw == down;
      },
      20000));
  // Every attached strategy's engine got both, and its own table holds the last.
  REQUIRE(wait_until(
      [&] {
        const auto sa = read_status(a.status);
        const auto sb = read_status(b.status);
        return sa && sb && sa->perps.size() == 1 && sb->perps.size() == 1 &&
               sa->perps[0].mark_raw == last && sb->perps[0].mark_raw == last;
      },
      20000));
  for (const pid_t pid : strategies) {
    REQUIRE(::kill(pid, SIGTERM) == 0);
    CHECK(reap(pid) == live::kExitOk);
  }
  REQUIRE(::kill(gateway, SIGTERM) == 0);
  CHECK(reap(gateway) == live::kExitOk);
  for (const Files* f : {&a, &b}) {
    INFO(f->config);
    const std::vector<std::int64_t> marks = journal_marks(*f);
    CHECK(std::count(marks.begin(), marks.end(), mark) >= 1);
    CHECK(std::count(marks.begin(), marks.end(), last) >= 1);
  }
}

#endif  // FASTMM_LIVE_EXE && FASTMM_GATEWAY_EXE
