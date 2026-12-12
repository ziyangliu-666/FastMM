// BinanceVenue against a scripted in-process fake Binance (REST + combined stream + WS API):
// reference data, clock, depth snapshot + buffered deltas, bookTicker/trade, user stream
// subscription, order.place -> ack + executionReport NEW/TRADE, order.cancel, openOrders
// reconciliation, a sequence gap -> resync, and the blocking kill-switch cancel_all.
#include "fastmm/venues/binance/binance_venue.hpp"

#include "fake_venue_util.hpp"

#include "fastmm/core/seqlock.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/net/crypto.hpp"
#include "fastmm/venues/binance/generated/binance_stream_sbe.hpp"
#include "fastmm/venues/md_copy.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace fastmm;
using namespace fastmm::venues;
using namespace fastmm::venues::binance;
using namespace fastmm::venues::test;

namespace {

constexpr const char* kKey = "fake-key";
constexpr const char* kSecret = "fake-secret";

std::string depth_frame(std::uint64_t U, std::uint64_t u, const char* bid_px, const char* bid_qty) {
  return R"({"stream":"btcusdt@depth@100ms","data":{"e":"depthUpdate","E":1789295134334,"s":"BTCUSDT","U":)" +
         std::to_string(U) + R"(,"u":)" + std::to_string(u) + R"(,"b":[[")" + bid_px + R"(",")" +
         bid_qty + R"("]],"a":[]}})";
}

std::string exec_report(
    const char* x, const char* status, const char* last_qty, const char* cum_qty, long trade_id) {
  return std::string(
             R"({"subscriptionId":0,"event":{"e":"executionReport","E":1789295200000,"s":"BTCUSDT","c":"fm000100000001","S":"BUY","o":"LIMIT_MAKER","f":"GTC","q":"0.00100000","p":"70000.00000000","P":"0.00000000","F":"0.00000000","g":-1,"C":"","x":")") +
         x + R"(","X":")" + status + R"(","r":"NONE","i":4293153,"l":")" + last_qty + R"(","z":")" +
         cum_qty + R"(","L":"70000.00000000","n":"0","N":null,"T":1789295199990,"t":)" +
         std::to_string(trade_id) +
         R"(,"I":8641984,"w":true,"m":true,"M":true,"O":1789295199990,"Z":"0","Y":"0","Q":"0","W":1789295199990,"V":"EXPIRE_MAKER"}})";
}

// Verifies "<params>&signature=<hex>" against HMAC-SHA256(secret, params).
bool signed_ok(std::string_view query) {
  const std::size_t p = query.rfind("&signature=");
  if (p == std::string_view::npos) return false;
  const std::string expected(net::hmac_sha256_hex(kSecret, query.substr(0, p)).view());
  return query.substr(p + 11) == expected;
}

std::string query_param(const std::string& query, const std::string& key) {
  const std::size_t p = query.find(key + "=");
  if (p == std::string::npos) return {};
  const std::size_t v = p + key.size() + 1;
  return query.substr(v, query.find('&', v) - v);
}

struct Harness {
  FakeVenueServer srv;
  std::string exchange_info = fastmm::test::fixture("binance/exchange_info.json");
  std::mutex info_mu;  // exchange_info, once the fake serves
  // Symbols the venue lists no more (info_mu): a read that names one answers -1121, as Binance
  // answers a symbols=[...] list with one of them in it.
  std::vector<std::string> delisted;
  std::atomic<int> info_batch{0};            // exchangeInfo?symbols=[...]
  std::atomic<int> info_single{0};           // exchangeInfo?symbol=X
  std::atomic<bool> place_lot_error{false};  // order.place answers -1013 Filter failure: LOT_SIZE
  std::atomic<int> depth_requests{0};
  std::atomic<std::uint64_t> depth_last_update_id{100};  // the snapshot's lastUpdateId
  std::atomic<int> cancel_all_ok{0};
  std::atomic<int> cancel_all_bad{0};
  // DELETE openOrders names fm000100000001 as cancelled (0.0004 of it filled) instead of nothing.
  std::atomic<bool> cancel_all_names{false};
  std::atomic<bool> hold_place{false};      // order.place gets no answer (still in flight)
  std::atomic<bool> cancel_unknown{false};  // order.cancel answers -2011 "Unknown order sent."
  std::atomic<bool> hold_trades{false};     // GET myTrades answers only once released (3 s at most)
  std::atomic<bool> hold_rest_orders{false};  // POST /api/v3/order: the same
  std::atomic<int> rest_orders_seen{0};       // POST /api/v3/order requests that arrived
  // > 0: signed REST requests older than this by the fake's clock when they arrive are refused with
  // -1021, as Binance does past recvWindow.
  std::atomic<long long> recv_window_ms{0};
  std::atomic<int> stale{0};      // requests refused so
  std::atomic<int> my_trades{0};  // GET myTrades requests seen
  std::mutex trades_mu;
  // GET myTrades answers (status, body), served in order; "[]" once they run out (trades_mu).
  std::vector<std::pair<int, std::string>> trades_replies;
  std::atomic<int> rest_open_orders{0};  // GET /api/v3/openOrders requests seen
  // GET /api/v3/order answers (status, body), served in order; 400 -2013 once they run out
  // (trades_mu).
  std::vector<std::pair<int, std::string>> order_replies;
  net::WsSession* user_session = nullptr;  // server thread only
  std::atomic<bool> account_fails{false};  // account.status and GET /api/v3/account answer errors
  std::atomic<int> account_requests{0};    // account.status + GET /api/v3/account seen
  std::atomic<bool> order_limits_fail{false};  // GET /api/v3/rateLimit/order answers 500
  std::atomic<int> order_limit_requests{0};
  // The account's limit per 10 s that rateLimit/order and order.place's rateLimits[] name.
  std::atomic<long long> orders_limit_10s{50};
  std::string account_ws = fastmm::test::fixture("binance/ws_api_account_status.json");
  std::string account_rest = fastmm::test::fixture("binance/account_rest.json");

  // The server thread reads this harness's members: stop it before they go.
  ~Harness() { srv.stop(); }
  Harness() {
    // The fixture's serverTime is from when it was recorded; the connector takes its clock from it
    // until GET /api/v3/time answers, and the execution replay starts at that clock. Now, as the
    // venue would say, or every replay would walk the days since the recording.
    const std::string recorded = R"("serverTime":1789295119614)";
    exchange_info.replace(exchange_info.find(recorded),
                          recorded.size(),
                          R"("serverTime":)" + std::to_string(wall_now().ns / 1'000'000));
    srv.route("GET", "/api/v3/exchangeInfo", [this](const net::HttpRequest& r) {
      const std::lock_guard lock(info_mu);
      const std::string q(r.query);
      ++(q.find("symbols=") != std::string::npos ? info_batch : info_single);
      for (const std::string& gone : delisted) {
        // symbols=["A","B"] percent-encoded quotes the names; symbol=A ends at '&' or the end.
        const bool named = q.find("%22" + gone + "%22") != std::string::npos ||
                           q.find("\"" + gone + "\"") != std::string::npos ||
                           query_param(q, "symbol") == gone;
        if (named)
          return net::HttpServerResponse::json(400, R"({"code":-1121,"msg":"Invalid symbol."})");
      }
      return net::HttpServerResponse::json(200, exchange_info);
    });
    srv.route("GET", "/api/v3/time", [](const net::HttpRequest&) {
      return net::HttpServerResponse::json(
          200, R"({"serverTime":)" + std::to_string(wall_now().ns / 1'000'000) + "}");
    });
    srv.route("GET", "/api/v3/depth", [this](const net::HttpRequest& r) {
      ++depth_requests;
      srv.record("depth", std::string(r.query));
      return net::HttpServerResponse::json(
          200,
          R"({"lastUpdateId":)" + std::to_string(depth_last_update_id.load()) +
              R"(,"bids":[["70000.00000000","1.00000000"]],"asks":[["70000.10000000","2.00000000"]]})");
    });
    srv.route("DELETE", "/api/v3/openOrders", [this](const net::HttpRequest& r) {
      const bool ok = r.header("X-MBX-APIKEY") == kKey && signed_ok(r.query) &&
                      r.query.find("symbol=BTCUSDT") != std::string_view::npos;
      ++(ok ? cancel_all_ok : cancel_all_bad);
      if (!cancel_all_names.load()) return net::HttpServerResponse::json(200, "[]");
      return net::HttpServerResponse::json(
          200,
          R"([{"symbol":"BTCUSDT","origClientOrderId":"fm000100000001","orderId":4293153,"orderListId":-1,"clientOrderId":"cx1","transactTime":1789295200200,"price":"70000.00000000","origQty":"0.00100000","executedQty":"0.00040000","cummulativeQuoteQty":"28.00000000","status":"CANCELED","timeInForce":"GTC","type":"LIMIT_MAKER","side":"BUY"},)"
          R"({"orderListId":1929,"contingencyType":"OCO","listStatusType":"ALL_DONE","orders":[]}])");
    });
    srv.route("GET", "/api/v3/myTrades", [this](const net::HttpRequest& r) {
      ++my_trades;
      srv.record("myTrades", std::string(r.query));
      if (too_old(r.query)) return stale_reply();
      // Blocks the fake's thread: the reply is in flight for as long as the test says.
      for (int i = 0; i < 600 && hold_trades.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      const std::lock_guard lock(trades_mu);
      if (trades_replies.empty()) return net::HttpServerResponse::json(200, "[]");
      const auto [status, body] = trades_replies.front();
      trades_replies.erase(trades_replies.begin());
      return status == 200 ? net::HttpServerResponse::json(200, body)
                           : net::HttpServerResponse::text(status, body);
    });
    srv.route("GET", "/api/v3/order", [this](const net::HttpRequest& r) {
      srv.record("order", std::string(r.query));
      const std::lock_guard lock(trades_mu);
      if (order_replies.empty())
        return net::HttpServerResponse::json(400,
                                             R"({"code":-2013,"msg":"Order does not exist."})");
      const auto [status, body] = order_replies.front();
      order_replies.erase(order_replies.begin());
      return status == 200 ? net::HttpServerResponse::json(200, body)
                           : net::HttpServerResponse::text(status, body);
    });
    srv.route("GET", "/api/v3/account", [this](const net::HttpRequest& r) {
      srv.record("account", std::string(r.query));  // before the count the test waits on
      ++account_requests;
      if (account_fails.load())
        return net::HttpServerResponse::json(500, R"({"code":-1001,"msg":"Internal error."})");
      return net::HttpServerResponse::json(200, account_rest);
    });
    // The account's order limits, as exchangeInfo's (the fixture's 50 per 10 s, 160,000 a day).
    srv.route("GET", "/api/v3/rateLimit/order", [this](const net::HttpRequest& r) {
      const bool ok = r.header("X-MBX-APIKEY") == kKey && signed_ok(r.query);
      ++order_limit_requests;
      if (!ok || order_limits_fail.load())
        return net::HttpServerResponse::json(500, R"({"code":-1001,"msg":"Internal error."})");
      return net::HttpServerResponse::json(
          200,
          R"([{"rateLimitType":"ORDERS","interval":"SECOND","intervalNum":10,"limit":)" +
              std::to_string(orders_limit_10s.load()) +
              R"(,"count":0},{"rateLimitType":"ORDERS","interval":"DAY","intervalNum":1,)"
              R"("limit":160000,"count":0}])");
    });
    srv.route("GET", "/api/v3/openOrders", [this](const net::HttpRequest&) {
      ++rest_open_orders;
      return net::HttpServerResponse::json(200, "[]");
    });
    srv.on_ws_open("/stream", [](net::WsSession& s) {
      s.send_text(depth_frame(95, 100, "69999.00", "9"));  // stale: u <= lastUpdateId
      s.send_text(depth_frame(101, 101, "70000.00", "1.5"));
    });
    srv.route("POST", "/api/v3/order", [this](const net::HttpRequest& r) {
      ++rest_orders_seen;
      if (too_old(r.query)) return stale_reply();
      for (int i = 0; i < 600 && hold_rest_orders.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      const std::string query(r.query);
      const std::size_t p = query.find("newClientOrderId=");
      const std::string id = p == std::string::npos
                                 ? std::string()
                                 : query.substr(p + 17, query.find('&', p) - p - 17);
      srv.record("rest_order", id);
      return net::HttpServerResponse::json(
          200,
          R"({"symbol":"BTCUSDT","orderId":4293160,"orderListId":-1,"clientOrderId":")" + id +
              R"(","transactTime":1789295199990})");
    });
    serve_ws_api(srv);
    srv.start();
  }

  // exchangeInfo from now on: `from` replaced by `to` (once).
  void edit_info(const std::string& from, const std::string& to) {
    const std::lock_guard lock(info_mu);
    const std::size_t p = exchange_info.find(from);
    REQUIRE(p != std::string::npos);
    exchange_info.replace(p, from.size(), to);
  }

  // The request's timestamp, by the fake's clock, is more than recv_window_ms old.
  bool too_old(std::string_view query) {
    const long long window = recv_window_ms.load();
    if (window <= 0) return false;
    const std::string ts = query_param(std::string(query), "timestamp");
    const bool old = ts.empty() || wall_now().ns / 1'000'000 - std::stoll(ts) > window;
    if (old) ++stale;
    return old;
  }
  static net::HttpServerResponse stale_reply() {
    return net::HttpServerResponse::json(
        400, R"({"code":-1021,"msg":"Timestamp for this request is outside of the recvWindow."})");
  }

  // The WS API (order entry, the user stream, openOrders.status) on `server`.
  void serve_ws_api(FakeVenueServer& server) {
    server.on_ws_text("/ws-api/v3", [this, &server](net::WsSession& s, std::string_view t) {
      const std::string method = json_str(t, "method");
      const std::string id = json_str(t, "id");
      if (method == "userDataStream.subscribe.signature") {
        user_session = &s;
        s.send_text(R"({"id":")" + id + R"(","status":200,"result":{"subscriptionId":0}})");
      } else if (method == "order.place" && place_lot_error.load()) {
        s.send_text(R"({"id":")" + id +
                    R"(","status":400,"error":{"code":-1013,"msg":"Filter failure: LOT_SIZE"}})");
      } else if (method == "order.place") {
        if (hold_place.load()) {
          server.record("held", json_str(t, "newClientOrderId"));
          return;
        }
        s.send_text(
            R"({"id":")" + id +
            R"(","status":200,"result":{"symbol":"BTCUSDT","orderId":4293153,"orderListId":-1,"clientOrderId":")" +
            json_str(t, "newClientOrderId") +
            R"(","transactTime":1789295199990},"rateLimits":[{"rateLimitType":"ORDERS","interval":"SECOND","intervalNum":10,"limit":)" +
            std::to_string(orders_limit_10s.load()) +
            R"(,"count":1},{"rateLimitType":"REQUEST_WEIGHT","interval":"MINUTE","intervalNum":1,"limit":6000,"count":3}]})");
        if (user_session != nullptr) {
          user_session->send_text(exec_report("NEW", "NEW", "0.00000000", "0.00000000", -1));
          user_session->send_text(
              exec_report("TRADE", "PARTIALLY_FILLED", "0.00040000", "0.00040000", 777));
        }
      } else if (method == "order.cancel" && cancel_unknown.load()) {
        s.send_text(R"({"id":")" + id +
                    R"(","status":400,"error":{"code":-2011,"msg":"Unknown order sent."}})");
      } else if (method == "order.cancel") {
        s.send_text(
            R"({"id":")" + id +
            R"(","status":200,"result":{"symbol":"BTCUSDT","origClientOrderId":"fm000100000001","orderId":4293153,"orderListId":-1,"clientOrderId":"x1","transactTime":1789295200100,"price":"70000.00000000","origQty":"0.00100000","executedQty":"0.00040000","cummulativeQuoteQty":"28.00000000","status":"CANCELED","timeInForce":"GTC","type":"LIMIT_MAKER","side":"BUY"}})");
      } else if (method == "openOrders.status") {
        s.send_text(R"({"id":")" + id + R"(","status":200,"result":[]})");
      } else if (method == "account.status") {
        ++account_requests;
        if (account_fails.load()) {
          s.send_text(R"({"id":")" + id +
                      R"(","status":500,"error":{"code":-1001,"msg":"Internal error."}})");
          return;
        }
        std::string reply = account_ws;
        const std::string doc_id = "605a6d20-6588-4cb9-afa0-b0ab087507ba";
        reply.replace(reply.find(doc_id), doc_id.size(), id);
        s.send_text(reply);
      }
    });
  }

  BinanceVenueConfig config(bool dry_run) const {
    BinanceVenueConfig c;
    c.name = "fake-binance";
    c.ws_url = srv.ws_base() + "/stream";
    c.ws_api_url = srv.ws_base() + "/ws-api/v3";
    c.rest_url = srv.http_base();
    c.credentials.api_key = kKey;
    c.credentials.secret.value = kSecret;
    c.dry_run = dry_run;
    c.user_stream = dry_run ? UserStreamMode::None : UserStreamMode::WsApi;
    c.min_snapshot_interval_ns = 0;
    c.http_timeout_ms = 3000;
    return c;
  }
};

}  // namespace

TEST_CASE("binance.venue: scripted fake exchange end to end") {
  Harness h;
  InstrumentTable instruments;
  Instrument inst = make_instrument("BTCUSDT", 0, "BTC", "USDT");
  inst.tick = Price::from_decimal("1").value();  // wrong on purpose: exchangeInfo overrides it
  REQUIRE(instruments.add(inst));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  const Seqlocked<TscCalibration> tsc(calibrate_tsc(milliseconds(10)));
  {
    BinanceVenue venue(VenueId{0}, h.config(false));
    venue.set_tsc_calibration_source(&tsc);
    REQUIRE(venue.load_reference_data(instruments));
    CHECK(instruments.get(InstrumentId{0}).tick == Price::from_decimal("0.01").value());
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);

    Collected mdc;
    Collected oc;
    auto live_channels = [&] {
      std::size_t n = 0;
      for (const auto& m : oc.all) {
        if (RecordingSink::type_of(m) == EventType::ConnectionState &&
            RecordingSink::as<ConnectionStateMsg>(m).state == ConnState::Live)
          ++n;
      }
      return n;
    };
    REQUIRE(pump_until(reactor, [&] {
      mdc.take(md);
      oc.take(orders);
      return venue.md_feed()->synced_count() == 1 && mdc.count(EventType::BookDelta) >= 1 &&
             live_channels() >= 2;
    }));
    CHECK(h.depth_requests.load() == 1);
    REQUIRE(h.srv.frames("depth").size() == 1);
    CHECK(h.srv.frames("depth")[0] == "symbol=BTCUSDT&limit=1000");
    // Snapshot first, then only the bracketing delta (the stale one was dropped).
    CHECK(RecordingSink::type_of(mdc.all.front()) == EventType::ConnectionState);  // md Live
    CHECK(mdc.count(EventType::BookSnapshot) == 1);
    CHECK(mdc.count(EventType::BookDelta) == 1);
    CHECK(mdc.last<BookDeltaMsg>(EventType::BookDelta)->first_update_id == 101);

    h.srv.send_to(
        "/stream",
        R"({"stream":"btcusdt@bookTicker","data":{"u":102,"s":"BTCUSDT","b":"70000.00000000","B":"1.50000000","a":"70000.10000000","A":"2.00000000"}})");
    h.srv.send_to(
        "/stream",
        R"({"stream":"btcusdt@trade","data":{"e":"trade","E":1789295134226,"s":"BTCUSDT","t":388510,"p":"70000.10000000","q":"0.00065000","T":1789295134225,"m":true,"M":true}})");
    REQUIRE(pump_until(reactor, [&] {
      mdc.take(md);
      return mdc.count(EventType::BookTicker) == 1 && mdc.count(EventType::Trade) == 1;
    }));
    CHECK(mdc.last<TradeMsg>(EventType::Trade)->aggressor == Side::Sell);

    // Sequence gap -> Resyncing + a new snapshot request, answered with a snapshot inside the
    // update that revealed the gap (which is kept: it applies on the snapshot).
    h.depth_last_update_id = 150;
    h.srv.send_to("/stream", depth_frame(150, 151, "70000.00", "3"));
    REQUIRE(pump_until(reactor, [&] {
      mdc.take(md);
      return h.depth_requests.load() == 2 && venue.md_feed()->synced_count() == 1;
    }));
    bool saw_resyncing = false;
    for (const auto& m : mdc.all) {
      if (RecordingSink::type_of(m) == EventType::ConnectionState &&
          RecordingSink::as<ConnectionStateMsg>(m).state == ConnState::Resyncing)
        saw_resyncing = true;
    }
    CHECK(saw_resyncing);
    CHECK(venue.md_feed()->resync_count() >= 1);

    // Order entry over the WS API; acks and fills from the response and the user stream. The
    // order carries the last trade's receive stamp, as the engine does for an order its
    // strategy placed in response to that trade; the cancel below carries none.
    const Cycles trigger_t0 = mdc.last<TradeMsg>(EventType::Trade)->hdr.t0_cycles;
    REQUIRE(trigger_t0.v != 0);
    OutNewOrderMsg n{};
    init_header(n, EventType::OutNewOrder, InstrumentId{0}, VenueId{0});
    n.hdr.t0_cycles = trigger_t0;
    n.cl_ord_id = decode_cl_ord_id("fm000100000001").value();
    n.side = Side::Buy;
    n.type = OrderType::PostOnly;
    n.price = Price::from_decimal("70000").value();
    n.qty = Qty::from_decimal("0.001").value();
    REQUIRE(outbound.try_push(&n, n.hdr.len));
    const Cycles before_wake = rdtscp();
    venue.on_wake();
    const Cycles after_wake = rdtscp();
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::OrderAck) >= 2 && oc.count(EventType::OrderFill) == 1;
    }));
    const auto api = h.srv.frames("/ws-api/v3");
    std::string place;
    for (const auto& f : api) {
      if (f.find("\"order.place\"") != std::string::npos) place = f;
    }
    REQUIRE_FALSE(place.empty());
    CHECK(place.find(R"("newClientOrderId":"fm000100000001")") != std::string::npos);
    CHECK(place.find(R"("newOrderRespType":"ACK")") != std::string::npos);
    CHECK(place.find(R"("type":"LIMIT_MAKER")") != std::string::npos);
    CHECK(place.find(R"("signature":")") != std::string::npos);
    const auto* ack = oc.last<OrderAckMsg>(EventType::OrderAck);
    CHECK(ack->cl_ord_id == n.cl_ord_id);
    CHECK(ack->venue_order_id.view() == "4293153");
    // Both acks, the response's and the stream's, carry the venue's time of the placement: the
    // balance estimate tells from it whether a report that came first already had the order.
    for (const auto& m : oc.all) {
      if (RecordingSink::type_of(m) == EventType::OrderAck)
        CHECK(RecordingSink::as<OrderAckMsg>(m).hdr.exch_ts.ns == 1789295199990LL * 1'000'000);
    }
    const auto* fill = oc.last<OrderFillMsg>(EventType::OrderFill);
    CHECK(fill->qty == Qty::from_decimal("0.0004").value());
    CHECK(fill->leaves_qty == Qty::from_decimal("0.0006").value());
    CHECK(fill->liquidity == Liquidity::Maker);
    CHECK(fill->exec_id.view() == "777");

    OutCancelMsg c{};
    init_header(c, EventType::OutCancel, InstrumentId{0}, VenueId{0});
    c.cl_ord_id = n.cl_ord_id;
    c.venue_order_id.assign("4293153");
    REQUIRE(outbound.try_push(&c, c.hdr.len));
    venue.on_wake();
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::OrderCancelAck) == 1;
    }));
    const auto* cx = oc.last<OrderCancelAckMsg>(EventType::OrderCancelAck);
    CHECK(cx->cl_ord_id == n.cl_ord_id);
    CHECK(cx->cum_qty == Qty::from_decimal("0.0004").value());
    CHECK(cx->hdr.exch_ts.ns == 1789295200100LL * 1'000'000);  // the response's transactTime

    // Network-thread latency, published with the status: both messages were encoded and sent,
    // only the triggered order has a receive-to-wire sample, and it lies between the
    // receive-to-on_wake and receive-to-after-on_wake intervals.
    venue.on_timer(net::Reactor::now_ns());
    const VenueStatus st = venue.status();
    CHECK(st.order_encode.count == 2);
    CHECK(st.order_send.count == 2);
    CHECK(st.wire_tick_to_trade.count == 1);
    const TscClock conv(tsc.load());
    if (conv.calibration().use_tsc) {
      CHECK(st.wire_tick_to_trade.p50_ns >=
            static_cast<std::uint64_t>(conv.cycles_to_ns(before_wake - trigger_t0)));
      CHECK(st.wire_tick_to_trade.p50_ns <=
            static_cast<std::uint64_t>(conv.cycles_to_ns(after_wake - trigger_t0)));
      CHECK(st.wire_tick_to_trade.p99_ns >= st.wire_tick_to_trade.p50_ns);
      CHECK(st.order_encode.p50_ns > 0);
      CHECK(st.order_send.p50_ns > 0);
      CHECK(st.order_encode.p50_ns < 1'000'000'000);
      CHECK(st.order_send.p50_ns < 1'000'000'000);
    }

    // The connector already reconciled once on the first connect (a crashed session's orders would
    // be resting there); this is the snapshot the test asks for.
    const std::size_t reconciles = oc.count(EventType::Reconcile);
    venue.request_open_orders();
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::Reconcile) == reconciles + 2;
    }));
    // Begin carries the last order id the venue sent before it asked for the snapshot.
    const auto* begin = oc.last_if<ReconcileMsg>(EventType::Reconcile, [](const ReconcileMsg& m) {
      return m.kind == ReconcileMsg::Kind::Begin;
    });
    REQUIRE(begin != nullptr);
    CHECK((begin->flags & ReconcileMsg::kSentWatermark) != 0);
    CHECK(begin->sent_watermark == n.cl_ord_id);

    // Kill switch from this (non-reactor) thread over an independent connection.
    CHECK(venue.cancel_all());
    CHECK(h.cancel_all_ok.load() == 1);
    CHECK(h.cancel_all_bad.load() == 0);
    CHECK_FALSE(venue.fatal());
    venue.disconnect();
    reactor.run_once(0);
  }
  h.srv.stop();
}

TEST_CASE(
    "binance.venue: a pool member runs the order path for the primary's instruments and no "
    "market data") {
  Harness h;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));  // the primary's
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenueConfig cfg = h.config(false);
    cfg.name = "fake-binance-b";
    cfg.pool_of = VenueId{0};
    BinanceVenue venue(VenueId{1}, std::move(cfg));
    // The primary's symbols are loaded (filters, rate limits, clock) though none is venue 1's.
    REQUIRE(venue.load_reference_data(instruments));
    CHECK(instruments.get(InstrumentId{0}).tick == Price::from_decimal("0.01").value());
    CHECK(instruments.get(InstrumentId{0}).venue == VenueId{0});
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);
    Collected oc;
    auto live_channels = [&] {
      std::size_t n = 0;
      for (const auto& m : oc.all) {
        if (RecordingSink::type_of(m) == EventType::ConnectionState &&
            RecordingSink::as<ConnectionStateMsg>(m).state == ConnState::Live)
          ++n;
      }
      return n;
    };
    // Order and user channels come up; no depth snapshot, no stream, no books.
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return live_channels() >= 2 && oc.count(EventType::Balance) >= 1;
    }));
    CHECK(h.depth_requests.load() == 0);
    CHECK(md.drain().empty());
    venue.on_timer(net::Reactor::now_ns());  // publishes the status
    CHECK(venue.status().books_total == 0);
    CHECK(venue.status().md == ChannelState::Down);
    CHECK(venue.status().order == ChannelState::Live);
    for (const auto& m : oc.all) {
      const EventHeader& hdr = *reinterpret_cast<const EventHeader*>(m.data());
      CHECK(hdr.venue == VenueId{1});  // every event carries the member's own id
      if (hdr.type == EventType::ConnectionState)
        CHECK(RecordingSink::as<ConnectionStateMsg>(m).channel == 1);
    }
    // The account snapshot named the primary's instrument's assets, on the member.
    bool usdt = false;
    for (const auto& m : oc.all) {
      if (RecordingSink::type_of(m) == EventType::Balance &&
          RecordingSink::as<BalanceMsg>(m).asset.view() == "USDT")
        usdt = true;
    }
    CHECK(usdt);

    // An order for the primary's instrument from the member: the ack and the user stream's fill
    // name instrument 0 and venue 1.
    OutNewOrderMsg n{};
    init_header(n, EventType::OutNewOrder, InstrumentId{0}, VenueId{1});
    n.cl_ord_id = decode_cl_ord_id("fm000100000001").value();
    n.side = Side::Buy;
    n.type = OrderType::PostOnly;
    n.price = Price::from_decimal("70000").value();
    n.qty = Qty::from_decimal("0.001").value();
    REQUIRE(outbound.try_push(&n, n.hdr.len));
    venue.on_wake();
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::OrderAck) >= 2 && oc.count(EventType::OrderFill) == 1;
    }));
    const auto* ack = oc.last<OrderAckMsg>(EventType::OrderAck);
    CHECK(ack->hdr.venue == VenueId{1});
    CHECK(ack->hdr.instrument == InstrumentId{0});
    const auto* fill = oc.last<OrderFillMsg>(EventType::OrderFill);
    CHECK(fill->hdr.venue == VenueId{1});
    CHECK(fill->hdr.instrument == InstrumentId{0});
    CHECK(fill->qty == Qty::from_decimal("0.0004").value());
    // The reconciliation and the kill switch cover the primary's symbols on this account.
    const std::size_t reconciles = oc.count(EventType::Reconcile);
    venue.request_open_orders();
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::Reconcile) == reconciles + 2;
    }));
    CHECK(oc.last<ReconcileMsg>(EventType::Reconcile)->hdr.venue == VenueId{1});
    CHECK(venue.cancel_all());
    CHECK(h.cancel_all_ok.load() == 1);
    CHECK(h.depth_requests.load() == 0);
    venue.disconnect();
    reactor.run_once(0);
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: an order still in flight is above the snapshot's watermark") {
  // Session A, 12:05:28 UTC: an order was sent, a cancel reject asked for the open orders, and
  // the venue's reply did not list the order (sent 1 ms before, not answered yet). With the last
  // *sent* id as the watermark the engine cancelled it as gone and the connector dropped its
  // shadow; the watermark is now the last id sent before the first one still unanswered.
  Harness h;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenue venue(VenueId{0}, h.config(false));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);
    Collected oc;
    auto live_channels = [&] {
      std::size_t n = 0;
      for (const auto& m : oc.all) {
        if (RecordingSink::type_of(m) == EventType::ConnectionState &&
            RecordingSink::as<ConnectionStateMsg>(m).state == ConnState::Live)
          ++n;
      }
      return n;
    };
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return live_channels() >= 2 && oc.count(EventType::Reconcile) >= 2;  // start-up sweep
    }));
    const auto place = [&](const char* id) {
      OutNewOrderMsg n{};
      init_header(n, EventType::OutNewOrder, InstrumentId{0}, VenueId{0});
      n.cl_ord_id = decode_cl_ord_id(id).value();
      n.side = Side::Buy;
      n.type = OrderType::PostOnly;
      n.price = Price::from_decimal("70000").value();
      n.qty = Qty::from_decimal("0.001").value();
      REQUIRE(outbound.try_push(&n, n.hdr.len));
      venue.on_wake();
      return n.cl_ord_id;
    };
    const ClientOrderId answered = place("fm000100000001");
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::OrderAck) >= 1;
    }));
    h.hold_place = true;
    place("fm000100000002");
    REQUIRE(pump_until(reactor, [&] { return h.srv.frames("held").size() == 1; }));
    CHECK(venue.shadow_count() == 2);

    const std::size_t reconciles = oc.count(EventType::Reconcile);
    venue.request_open_orders();
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::Reconcile) == reconciles + 2;
    }));
    const auto* begin = oc.last_if<ReconcileMsg>(EventType::Reconcile, [](const ReconcileMsg& m) {
      return m.kind == ReconcileMsg::Kind::Begin;
    });
    REQUIRE(begin != nullptr);
    CHECK((begin->flags & ReconcileMsg::kSentWatermark) != 0);
    CHECK(begin->sent_watermark == answered);  // not the order in flight
    CHECK(venue.shadow_count() == 1);          // the in-flight order keeps its shadow
    venue.disconnect();
    reactor.run_once(0);
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: the cancel-all on order-channel loss acks the orders it took out") {
  // 12-05: the order channel dropped, the connector cancelled everything over REST, and the engine
  // kept the orders for minutes (the private stream went with the channel), refusing its own new
  // orders against them. The reply names each order: each is acked at once, with what it filled,
  // and a snapshot follows the last reply.
  Harness h;
  h.cancel_all_names = true;
  FakeVenueServer api;
  h.serve_ws_api(api);
  api.start();
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenueConfig cfg = h.config(false);
    cfg.ws_api_url = api.ws_base() + "/ws-api/v3";
    cfg.cancel_on_order_channel_loss = true;
    cfg.backoff.base_ms = 5000;  // stays down for the test
    cfg.backoff.max_ms = 5000;
    cfg.backoff.jitter = 0.0;
    BinanceVenue venue(VenueId{0}, std::move(cfg));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);
    Collected oc;
    const auto count_state = [&](ConnState state) {
      std::size_t n = 0;
      for (const auto& m : oc.all) {
        if (RecordingSink::type_of(m) == EventType::ConnectionState &&
            RecordingSink::as<ConnectionStateMsg>(m).state == state)
          ++n;
      }
      return n;
    };
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return count_state(ConnState::Live) >= 2 && oc.count(EventType::Reconcile) >= 2;
    }));
    OutNewOrderMsg n{};
    init_header(n, EventType::OutNewOrder, InstrumentId{0}, VenueId{0});
    n.cl_ord_id = decode_cl_ord_id("fm000100000001").value();
    n.side = Side::Buy;
    n.type = OrderType::PostOnly;
    n.price = Price::from_decimal("70000").value();
    n.qty = Qty::from_decimal("0.001").value();
    REQUIRE(outbound.try_push(&n, n.hdr.len));
    venue.on_wake();
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::OrderAck) >= 1;
    }));
    const std::size_t reconciles = oc.count(EventType::Reconcile);
    const int rest_snapshots = h.rest_open_orders.load();

    api.close_sessions("/ws-api/v3");
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::OrderCancelAck) == 1;
    }));
    CHECK(h.cancel_all_ok.load() == 1);
    const auto* cx = oc.last<OrderCancelAckMsg>(EventType::OrderCancelAck);
    CHECK(cx->cl_ord_id == n.cl_ord_id);
    CHECK(cx->hdr.instrument == InstrumentId{0});
    CHECK(cx->venue_order_id.view() == "4293153");
    CHECK(cx->cum_qty == Qty::from_decimal("0.0004").value());
    CHECK(cx->hdr.exch_ts.ns == 1789295200200LL * 1'000'000);
    CHECK(venue.shadow_count() == 0);
    // Then the open orders are read again, over REST while the channel is down.
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::Reconcile) >= reconciles + 2;
    }));
    CHECK(h.rest_open_orders.load() == rest_snapshots + 1);
    venue.disconnect();
    reactor.run_once(0);
  }
  api.stop();
  h.srv.stop();
}

TEST_CASE(
    "binance.venue: an order sent over REST while the order connection is down stays in flight") {
  // The order connection drops and a reconciliation is asked for; its execution replay goes out
  // over REST first, and an order sent then goes over REST too, queued behind it. The connection
  // comes back, and the replay's reply releases the snapshot, whose watermark is taken there,
  // before the order's reply. Losing the WebSocket connection settles what was sent on it, not a
  // REST request: the order must still hold the watermark back, or the snapshot (which may not
  // list it yet) has the engine cancel it as gone.
  Harness h;
  FakeVenueServer api;  // the WS API on its own thread, so it answers while REST is held
  h.serve_ws_api(api);
  api.start();
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenueConfig cfg = h.config(false);
    cfg.ws_api_url = api.ws_base() + "/ws-api/v3";
    cfg.cancel_on_order_channel_loss = false;
    cfg.http_timeout_ms = 8000;
    // A fixed reconnect delay, so the REST order goes out while the connection is down.
    cfg.backoff.base_ms = 800;
    cfg.backoff.max_ms = 800;
    cfg.backoff.jitter = 0.0;
    BinanceVenue venue(VenueId{0}, std::move(cfg));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);
    Collected oc;
    const auto count_state = [&](ConnState state) {
      std::size_t n = 0;
      for (const auto& m : oc.all) {
        if (RecordingSink::type_of(m) == EventType::ConnectionState &&
            RecordingSink::as<ConnectionStateMsg>(m).state == state)
          ++n;
      }
      return n;
    };
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return count_state(ConnState::Live) >= 2 && oc.count(EventType::Reconcile) >= 2;
    }));
    const auto place = [&](const char* id) {
      OutNewOrderMsg n{};
      init_header(n, EventType::OutNewOrder, InstrumentId{0}, VenueId{0});
      n.cl_ord_id = decode_cl_ord_id(id).value();
      n.side = Side::Buy;
      n.type = OrderType::PostOnly;
      n.price = Price::from_decimal("70000").value();
      n.qty = Qty::from_decimal("0.001").value();
      REQUIRE(outbound.try_push(&n, n.hdr.len));
      venue.on_wake();
      return n.cl_ord_id;
    };
    const ClientOrderId answered = place("fm000100000001");
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::OrderAck) >= 1;
    }));

    api.close_sessions("/ws-api/v3");
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return count_state(ConnState::Disconnected) >= 2;  // order and user channels
    }));
    const std::size_t reconciles = oc.count(EventType::Reconcile);
    h.hold_trades = true;
    const int asked = h.my_trades.load();
    venue.request_open_orders();
    REQUIRE(pump_until(reactor, [&] { return h.my_trades.load() == asked + 1; }));
    const ClientOrderId over_rest = place("fm000100000002");
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return count_state(ConnState::Live) >= 4;  // back, while the replay is still held
    }));
    h.hold_trades = false;
    REQUIRE(pump_until(
        reactor,
        [&] {
          oc.take(orders);
          return oc.count(EventType::Reconcile) >= reconciles + 2;
        },
        10000));
    REQUIRE(pump_until(reactor, [&] { return h.srv.frames("rest_order").size() == 1; }));
    CHECK(h.srv.frames("rest_order")[0] == "fm000100000002");
    // The first snapshot after the drop.
    const ReconcileMsg* begin = nullptr;
    std::size_t seen = 0;
    for (const auto& m : oc.all) {
      if (RecordingSink::type_of(m) != EventType::Reconcile || seen++ < reconciles) continue;
      if (RecordingSink::as<ReconcileMsg>(m).kind == ReconcileMsg::Kind::Begin) {
        begin = &RecordingSink::as<ReconcileMsg>(m);
        break;
      }
    }
    REQUIRE(begin != nullptr);
    CHECK((begin->flags & ReconcileMsg::kSentWatermark) != 0);
    // Below the REST order: the snapshot (empty here) says nothing about it.
    CHECK(begin->sent_watermark == answered);
    CHECK(begin->sent_watermark.value < over_rest.value);
    venue.disconnect();
    reactor.run_once(0);
  }
  api.stop();
  h.srv.stop();
}

TEST_CASE("binance.venue: market-data copies of the bookTickers, first copy wins") {
  Harness h;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenue venue(VenueId{0}, h.config(true));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    CHECK(venue.md_feed()->ticker_target() == "/stream?streams=btcusdt@bookTicker");
    UpdateFilter filter;
    std::unique_ptr<MdCopy> copy = venue.make_md_copy(md.sink, filter);
    REQUIRE(copy != nullptr);
    venue.connect(reactor);
    copy->connect(reactor);
    REQUIRE(pump_until(reactor, [&] {
      return venue.md_feed()->synced_count() == 1 && h.srv.open_count("/stream") == 2;
    }));
    const auto ticker = [](int u) {
      return std::string(R"({"stream":"btcusdt@bookTicker","data":{"u":)") + std::to_string(u) +
             R"(,"s":"BTCUSDT","b":"70000.00000000","B":"1.50000000","a":"70000.10000000","A":"2.00000000"}})";
    };
    h.srv.send_to("/stream", ticker(200));
    h.srv.send_to("/stream", ticker(201));
    REQUIRE(pump_until(
        reactor, [&] { return venue.md_feed()->stats().stale_tickers + copy->stats().late == 2; }));
    Collected mc;
    mc.take(md);
    CHECK(mc.count(EventType::BookTicker) == 2);
    copy->disconnect();
    venue.disconnect();
  }
  h.srv.stop();
}

namespace {

// ControlCommand::MdDemand for instrument 0 onto the outbound ring.
void push_demand(MsgRing& outbound, bool needed) {
  ControlMsg m{};
  init_header(m, EventType::Control, InstrumentId{0}, VenueId{0});
  m.command = ControlCommand::MdDemand;
  m.arg = needed ? 1 : 0;
  REQUIRE(outbound.try_push(&m, m.hdr.len));
}

std::size_t count_frames(FakeVenueServer& srv, std::string_view what) {
  std::size_t n = 0;
  for (const std::string& f : srv.frames("/stream")) n += f == what ? 1U : 0U;
  return n;
}

}  // namespace

TEST_CASE("binance.venue: market data released and needed again on the open connections") {
  Harness h;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  const std::string unsub_md =
      R"({"method":"UNSUBSCRIBE","params":["btcusdt@depth@100ms","btcusdt@bookTicker","btcusdt@trade"],"id":1})";
  const std::string unsub_copy =
      R"({"method":"UNSUBSCRIBE","params":["btcusdt@bookTicker"],"id":1})";
  const std::string sub_md =
      R"({"method":"SUBSCRIBE","params":["btcusdt@depth@100ms","btcusdt@bookTicker","btcusdt@trade"],"id":2})";
  const std::string sub_copy = R"({"method":"SUBSCRIBE","params":["btcusdt@bookTicker"],"id":2})";
  {
    BinanceVenue venue(VenueId{0}, h.config(true));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    UpdateFilter filter;
    std::unique_ptr<MdCopy> copy = venue.make_md_copy(md.sink, filter);
    REQUIRE(copy != nullptr);
    venue.connect(reactor);
    copy->connect(reactor);
    REQUIRE(pump_until(reactor, [&] {
      return venue.md_feed()->synced_count() == 1 && h.srv.open_count("/stream") == 2;
    }));
    const int depth_before = h.depth_requests.load();
    md.drain();

    // Released: both connections unsubscribe, the book is reported gone, nothing more arrives.
    push_demand(outbound, false);
    venue.on_wake();
    CHECK(venue.md_feed()->released(InstrumentId{0}));
    CHECK(venue.md_feed()->book_count() == 0);
    CHECK(venue.md_feed()->synced_count() == 0);
    REQUIRE(pump_until(reactor, [&] {
      return count_frames(h.srv, unsub_md) == 1 && count_frames(h.srv, unsub_copy) == 1;
    }));
    Collected mc;
    mc.take(md);
    const auto* gone = mc.last<ConnectionStateMsg>(EventType::ConnectionState);
    REQUIRE(gone != nullptr);
    CHECK(gone->hdr.instrument == InstrumentId{0});
    CHECK(gone->state == ConnState::Disconnected);
    CHECK(gone->channel == 0);
    CHECK(gone->reason_code == ConnectionStateMsg::kMdReleased);
    const auto ticker = [](int u) {
      return std::string(R"({"stream":"btcusdt@bookTicker","data":{"u":)") + std::to_string(u) +
             R"(,"s":"BTCUSDT","b":"70000.00000000","B":"1.50000000","a":"70000.10000000","A":"2.00000000"}})";
    };
    h.srv.send_to("/stream", depth_frame(102, 102, "70000.00", "1.4"));
    h.srv.send_to("/stream", ticker(300));
    REQUIRE(pump_until(reactor, [&] {
      return venue.md_feed()->stats().released == 2 && copy->stats().released == 1;
    }));
    md.drain();
    CHECK(h.depth_requests.load() == depth_before);

    // Needed again: subscribed on both, a snapshot once the stream delivers, the book is back.
    push_demand(outbound, true);
    venue.on_wake();
    CHECK(venue.md_feed()->book_count() == 1);
    REQUIRE(pump_until(reactor, [&] {
      return count_frames(h.srv, sub_md) == 1 && count_frames(h.srv, sub_copy) == 1;
    }));
    h.srv.send_to("/stream", depth_frame(101, 101, "70000.00", "1.5"));
    REQUIRE(pump_until(reactor, [&] { return venue.md_feed()->synced_count() == 1; }));
    CHECK(h.depth_requests.load() == depth_before + 1);
    Collected back;
    back.take(md);
    CHECK(back.count(EventType::BookSnapshot) == 1);

    // Released again, then the connections drop: each new session unsubscribes it again and asks
    // for no snapshot.
    push_demand(outbound, false);
    venue.on_wake();
    REQUIRE(pump_until(reactor, [&] {
      std::size_t unsubs = 0;
      for (const std::string& f : h.srv.frames("/stream"))
        unsubs += f.find("UNSUBSCRIBE") != std::string::npos ? 1U : 0U;
      return unsubs == 4;
    }));
    const int depth_released = h.depth_requests.load();
    h.srv.close_sessions("/stream");
    REQUIRE(pump_until(
        reactor,
        [&] {
          std::size_t unsubs = 0;
          for (const std::string& f : h.srv.frames("/stream"))
            unsubs += f.find("UNSUBSCRIBE") != std::string::npos ? 1U : 0U;
          return h.srv.open_count("/stream") == 4 && unsubs == 6;
        },
        10'000));
    CHECK(venue.md_feed()->synced_count() == 0);
    CHECK(h.depth_requests.load() == depth_released);
    copy->disconnect();
    venue.disconnect();
    CHECK(copy->stats().bytes > 0);
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: [[universe]] hands the engine the matching symbols the table lacks") {
  Harness h;
  {
    const std::size_t at = h.exchange_info.find(R"({"symbol":"BTCUSDT")");
    const std::size_t end = h.exchange_info.rfind("]}");
    REQUIRE(at != std::string::npos);
    const std::string btc = h.exchange_info.substr(at, end - at);
    for (const char* base : {"ETH", "SOL"}) {
      std::string other = btc;
      other.replace(other.find("BTCUSDT"), 7, std::string(base) + "USDT");
      other.replace(
          other.find(R"("baseAsset":"BTC")"), 17, R"("baseAsset":")" + std::string(base) + "\"");
      h.exchange_info.insert(h.exchange_info.rfind("]}"), "," + other);
    }
  }
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  BinanceVenue venue(VenueId{0}, h.config(true));
  CHECK(venue.caps().discovery);
  UniverseRule rule;
  rule.venue = "binance";
  rule.match = "*usdt";
  rule.base = "ETH";
  rule.tier = Tier::Watched;
  rule.refresh_s = 3600;
  UniverseRule btc;
  btc.venue = "binance";
  btc.match = "BTC*";
  venue.set_universe({rule, btc});
  REQUIRE(venue.load_reference_data(instruments));
  REQUIRE(symbols.build(instruments));
  venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
  const InstrumentId ids[] = {InstrumentId{0}};
  venue.subscribe(ids);
  venue.connect(reactor);
  // The first read is at once: ETHUSDT matches the first rule, BTCUSDT is in the table already
  // and SOLUSDT matches neither.
  std::vector<InstrumentListMsg> listed;
  REQUIRE(pump_until(reactor, [&] {
    for (const auto& m : orders.drain()) {
      if (RecordingSink::type_of(m) != EventType::InstrumentList) continue;
      InstrumentListMsg l{};
      std::memcpy(static_cast<void*>(&l), m.data(), sizeof l);
      listed.push_back(l);
    }
    return venue.discovery().reads() == 1 && !venue.discovery().in_flight();
  }));
  REQUIRE(listed.size() == 1);
  CHECK(listed[0].inst.symbol == "ETHUSDT");
  CHECK_FALSE(listed[0].hdr.instrument.valid());
  CHECK(listed[0].tier == Tier::Watched);
  CHECK(listed[0].cause == InstrumentListMsg::kDiscovered);
  CHECK(listed[0].inst.tick.is_positive());
  CHECK(venue.discovery().listed() == 1);
}

TEST_CASE("binance.venue: a symbol listed while the session runs joins the open connection") {
  Harness h;
  // ETHUSDT on the venue, as BTCUSDT.
  {
    const std::size_t at = h.exchange_info.find(R"({"symbol":"BTCUSDT")");
    const std::size_t end = h.exchange_info.rfind("]}");
    REQUIRE(at != std::string::npos);
    std::string eth = h.exchange_info.substr(at, end - at);
    eth.replace(eth.find("BTCUSDT"), 7, "ETHUSDT");
    eth.replace(eth.find(R"("baseAsset":"BTC")"), 17, R"("baseAsset":"ETH")");
    h.exchange_info.insert(end, "," + eth);
  }
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  instruments.reserve(4);
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenue venue(VenueId{0}, h.config(true));
    CHECK(venue.caps().listing);
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);
    REQUIRE(pump_until(reactor, [&] { return venue.md_feed()->synced_count() == 1; }));

    // The engine passes the request on: the venue reads the symbol's rules and hands it back.
    ControlInstrumentMsg req{};
    init_header(req, EventType::Control, InstrumentId{}, VenueId{0});
    req.command = ControlCommand::ListInstrument;
    req.arg = static_cast<std::uint64_t>(Tier::Watched);
    req.symbol = "ETHUSDT";
    REQUIRE(outbound.try_push(&req, req.hdr.len));
    venue.on_wake();
    InstrumentListMsg listed{};
    REQUIRE(pump_until(reactor, [&] {
      for (const auto& m : orders.drain()) {
        if (RecordingSink::type_of(m) != EventType::InstrumentList) continue;
        std::memcpy(static_cast<void*>(&listed), m.data(), sizeof listed);
        return true;
      }
      return false;
    }));
    CHECK_FALSE(listed.hdr.instrument.valid());
    CHECK(listed.inst.symbol == "ETHUSDT");
    CHECK(listed.inst.base == "ETH");
    CHECK(listed.inst.quote == "USDT");
    CHECK(listed.inst.asset_class == AssetClass::Spot);
    CHECK(listed.inst.tick.is_positive());
    CHECK(listed.inst.lot.is_positive());
    CHECK(listed.tier == Tier::Watched);

    // The engine took it as id 1 and published it; then InstrumentListed and the tier's data.
    Instrument eth = listed.inst;
    eth.id = InstrumentId{1};
    REQUIRE(instruments.publish(eth));
    REQUIRE(symbols.add(InstrumentId{1}, VenueId{0}, "ETHUSDT"));
    ControlMsg c{};
    init_header(c, EventType::Control, InstrumentId{1}, VenueId{0});
    c.command = ControlCommand::InstrumentListed;
    REQUIRE(outbound.try_push(&c, c.hdr.len));
    c.command = ControlCommand::MdDemand;
    c.arg = md_demand_arg(MdLevel::Top);
    REQUIRE(outbound.try_push(&c, c.hdr.len));
    venue.on_wake();
    CHECK(venue.md_feed()->level(InstrumentId{1}) == MdLevel::Top);
    CHECK(venue.md_feed()->book_count() == 1);  // no book at the top of book
    const std::string sub_top =
        R"({"method":"SUBSCRIBE","params":["ethusdt@bookTicker","ethusdt@trade"],"id":1})";
    REQUIRE(pump_until(reactor, [&] { return count_frames(h.srv, sub_top) == 1; }));

    // The whole book: the depth stream too, and a snapshot.
    c.arg = md_demand_arg(MdLevel::Full);
    REQUIRE(outbound.try_push(&c, c.hdr.len));
    venue.on_wake();
    CHECK(venue.md_feed()->book_count() == 2);
    const std::string sub_full =
        R"({"method":"SUBSCRIBE","params":["ethusdt@depth@100ms"],"id":2})";
    REQUIRE(pump_until(reactor, [&] { return count_frames(h.srv, sub_full) == 1; }, 5'000));
    venue.disconnect();
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: no market-data copies with md_format = sbe") {
  Harness h;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(1U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  SymbolTable symbols;
  BinanceVenueConfig cfg = h.config(true);
  cfg.md_format = MdFormat::Sbe;
  BinanceVenue venue(VenueId{0}, std::move(cfg));
  REQUIRE(venue.load_reference_data(instruments));
  REQUIRE(symbols.build(instruments));
  venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
  const InstrumentId ids[] = {InstrumentId{0}};
  venue.subscribe(ids);
  UpdateFilter filter;
  CHECK(venue.make_md_copy(md.sink, filter) == nullptr);
  CHECK(venue.md_feed()->update_filter() == nullptr);
  h.srv.stop();
}

TEST_CASE("binance.venue: dry run opens market data only and refuses orders") {
  Harness h;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenue venue(VenueId{0}, h.config(true));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);
    REQUIRE(pump_until(reactor, [&] { return venue.md_feed()->synced_count() == 1; }));
    CHECK(h.srv.open_count("/ws-api/v3") == 0);
    CHECK_FALSE(venue.caps().user_stream);
    OutNewOrderMsg n{};
    init_header(n, EventType::OutNewOrder, InstrumentId{0}, VenueId{0});
    n.cl_ord_id = decode_cl_ord_id("fm000100000009").value();
    n.price = Price::from_decimal("70000").value();
    n.qty = Qty::from_decimal("0.001").value();
    REQUIRE(outbound.try_push(&n, n.hdr.len));
    venue.on_wake();
    Collected oc;
    oc.take(orders);
    REQUIRE(oc.count(EventType::OrderReject) == 1);
    CHECK(oc.last<OrderRejectMsg>(EventType::OrderReject)->reason == RejectReason::VenueKilled);
    CHECK(venue.cancel_all());  // no-op without order entry
    CHECK(h.cancel_all_ok.load() == 0);
    venue.disconnect();
  }
  h.srv.stop();
}

namespace {

// One SBE frame (header + body) built with the generated stream_1_0 writers.
std::vector<std::byte> sbe_depth(std::int64_t first, std::int64_t last, std::int64_t bid_cents) {
  namespace ss = fastmm::venues::binance::sbe_stream;
  std::vector<std::byte> buf(512);
  ss::DepthDiffStreamEventWriter w(std::span<std::byte>(buf).subspan(8));
  w.set_event_time(1789295134334000);
  w.set_first_book_update_id(first);
  w.set_last_book_update_id(last);
  w.set_price_exponent(-2);
  w.set_qty_exponent(-8);
  auto bids = w.bids(1);
  bids[0].set_price(bid_cents);
  bids[0].set_qty(150000000);
  static_cast<void>(w.asks(0));
  static_cast<void>(w.set_symbol("BTCUSDT"));
  ss::DepthDiffStreamEventWriter::header().store(buf.data());
  buf.resize(8 + w.size_bytes());
  return buf;
}
std::vector<std::byte> sbe_trade(std::int64_t id) {
  namespace ss = fastmm::venues::binance::sbe_stream;
  std::vector<std::byte> buf(256);
  ss::TradesStreamEventWriter w(std::span<std::byte>(buf).subspan(8));
  w.set_event_time(1789295134226000);
  w.set_transact_time(1789295134225000);
  w.set_price_exponent(-2);
  w.set_qty_exponent(-8);
  auto t = w.trades(1);
  t[0].set_id(id);
  t[0].set_price(7000010);
  t[0].set_qty(65000);
  t[0].set_is_buyer_maker(ss::boolEnum::False);
  static_cast<void>(w.set_symbol("BTCUSDT"));
  ss::TradesStreamEventWriter::header().store(buf.data());
  buf.resize(8 + w.size_bytes());
  return buf;
}

}  // namespace

TEST_CASE("binance.venue: md_format sbe reads binary frames from the SBE stream url") {
  Harness h;
  h.srv.on_ws_open("/sbe/stream", [&h](net::WsSession& s) {
    h.srv.record("sbe-query", std::string(s.query()));
    s.send_text(R"({"id":null,"result":null})");  // text on an SBE stream: ignored
    s.send_binary(sbe_depth(95, 100, 6999900));   // stale: u <= lastUpdateId
    s.send_binary(sbe_depth(101, 101, 7000000));
  });
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenueConfig cfg = h.config(true);  // dry run: market data only
    cfg.md_format = MdFormat::Sbe;
    cfg.sbe_ws_url = h.srv.ws_base() + "/sbe/stream";
    cfg.credentials.secret.value.clear();
    cfg.credentials.type = KeyType::Ed25519;  // the API key alone opens SBE streams
    BinanceVenue venue(VenueId{0}, std::move(cfg));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);
    Collected mdc;
    REQUIRE(pump_until(reactor, [&] {
      mdc.take(md);
      return venue.md_feed()->synced_count() == 1 && mdc.count(EventType::BookDelta) >= 1;
    }));
    REQUIRE(h.srv.frames("sbe-query").size() == 1);
    CHECK(h.srv.frames("sbe-query")[0] == "streams=btcusdt@depth/btcusdt@bestBidAsk/btcusdt@trade");
    CHECK(h.srv.open_count("/stream") == 0);  // the JSON stream is not used
    CHECK(mdc.count(EventType::BookSnapshot) == 1);
    CHECK(mdc.last<BookDeltaMsg>(EventType::BookDelta)->first_update_id == 101);
    CHECK(mdc.last<BookDeltaMsg>(EventType::BookDelta)->bids()[0].price ==
          Price::from_decimal("70000").value());
    h.srv.send_binary_to("/sbe/stream", sbe_trade(388512));
    REQUIRE(pump_until(reactor, [&] {
      mdc.take(md);
      return mdc.count(EventType::Trade) == 1;
    }));
    CHECK(mdc.last<TradeMsg>(EventType::Trade)->trade_id == 388512);
    CHECK(mdc.last<TradeMsg>(EventType::Trade)->aggressor == Side::Buy);
    CHECK(venue.md_feed()->stats().malformed == 0);
    venue.disconnect();
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: a shutdown during the execution replay opens no REST connection") {
  // disconnect() resets the REST channel, which fails the myTrades request in flight. That used to
  // finish the replay and release the open-order snapshot it held: a GET openOrders on a fresh
  // connection, from a connector that had just been told to stop.
  Harness h;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  BinanceVenue venue(VenueId{0}, h.config(false));
  REQUIRE(venue.load_reference_data(instruments));
  REQUIRE(symbols.build(instruments));
  venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
  const InstrumentId ids[] = {InstrumentId{0}};
  venue.subscribe(ids);
  venue.connect(reactor);
  Collected oc;
  REQUIRE(pump_until(reactor, [&] {
    oc.take(orders);
    return oc.count(EventType::Reconcile) >= 2;  // the start-up sweep
  }));
  h.hold_trades = true;
  const int asked = h.my_trades.load();
  venue.request_open_orders();
  REQUIRE(pump_until(reactor, [&] { return h.my_trades.load() == asked + 1; }));
  venue.disconnect();
  // The reply the reset aborted is nobody's: not a failed query (Spot had no generation on its
  // replay's replies and counted, logged and retried it).
  CHECK(venue.status().execution_query_errors == 0);
  h.hold_trades = false;
  static_cast<void>(pump_until(reactor, [] { return false; }, 500));
  CHECK(h.rest_open_orders.load() == 0);
  oc.take(orders);
  const std::size_t reconciles = oc.count(EventType::Reconcile);
  CHECK(reconciles == 2);  // nothing after the sweep
  h.srv.stop();
}

namespace {

// One row of GET /api/v3/myTrades (rest-api.md "Account trade list").
std::string my_trade(long long id, long long time_ms, long long order_id = 4293153) {
  return R"({"symbol":"BTCUSDT","id":)" + std::to_string(id) + R"(,"orderId":)" +
         std::to_string(order_id) +
         R"(,"orderListId":-1,"price":"70000.00000000","qty":"0.00010000","quoteQty":"7.00000000","commission":"0.00000010","commissionAsset":"BTC","time":)" +
         std::to_string(time_ms) + R"(,"isBuyer":true,"isMaker":true,"isBestMatch":true})";
}

// GET /api/v3/order's answer (rest-api.md "Query order").
std::string order_object(long long order_id, const char* client_order_id) {
  return R"({"symbol":"BTCUSDT","orderId":)" + std::to_string(order_id) +
         R"(,"orderListId":-1,"clientOrderId":")" + client_order_id +
         R"(","price":"70000.00000000","origQty":"0.00010000","executedQty":"0.00010000","cummulativeQuoteQty":"7.00000000","status":"FILLED","timeInForce":"GTC","type":"LIMIT_MAKER","side":"BUY","stopPrice":"0.00000000","icebergQty":"0.00000000","time":1789295199990,"updateTime":1789295199990,"isWorking":true,"workingTime":1789295199990,"origQuoteOrderQty":"0.00000000","selfTradePreventionMode":"NONE"})";
}

// The client order id order_object() gives order 555.
ClientOrderId looked_up_id() {
  const ClientOrderId id = decode_cl_ord_id("fm000500000007").value_or(ClientOrderId{});
  REQUIRE(id.valid());
  return id;
}

// The replayed fills in `c` with this trade id, in the order they came.
std::vector<const OrderFillMsg*> replayed(const Collected& c, std::string_view exec_id) {
  std::vector<const OrderFillMsg*> out;
  for (const auto& m : c.all) {
    if (RecordingSink::type_of(m) != EventType::OrderFill) continue;
    const auto& f = RecordingSink::as<OrderFillMsg>(m);
    if ((f.flags & OrderFillMsg::kReplayed) != 0 && f.exec_id.view() == exec_id) out.push_back(&f);
  }
  return out;
}

// A connector on the harness, resumed from `since` with `known` booked, up to its start-up sweep.
struct Resumed {
  InstrumentTable instruments;
  RecordingSink md{8U << 20};
  RecordingSink orders{4U << 20, SinkPolicy::Spin};
  MsgRing outbound{1U << 16};
  net::Reactor reactor;
  SymbolTable symbols;
  std::unique_ptr<BinanceVenue> venue;
  Collected oc;

  Resumed(Harness& h, std::int64_t since, const std::vector<std::string>& known)
      : Resumed(h.config(false), since, known) {}
  Resumed(BinanceVenueConfig cfg, std::int64_t since, const std::vector<std::string>& known) {
    REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
    venue = std::make_unique<BinanceVenue>(VenueId{0}, std::move(cfg));
    REQUIRE(venue->load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue->attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue->subscribe(ids);
    venue->resume_executions(since, known);
    venue->connect(reactor);
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::Reconcile) >= 2;  // the start-up sweep's Begin and End
    }));
  }
  ~Resumed() {
    venue->disconnect();
    reactor.run_once(0);
  }
  [[nodiscard]] bool first_exact() const {
    const auto* b = oc.first_if<ReconcileMsg>(EventType::Reconcile, [](const ReconcileMsg& m) {
      return m.kind == ReconcileMsg::Kind::Begin;
    });
    return b != nullptr && (b->flags & ReconcileMsg::kExecutionsExact) != 0;
  }
};

}  // namespace

TEST_CASE("binance.venue: a full myTrades page is full by the rows returned, not forwarded") {
  // 1000 trades (the limit), one of them booked by the session resumed from, and the next page
  // cannot be read. Spot counted the trades it forwarded, 999, took the page for the last and
  // called the replay exact; USD-M counted the rows. Now the next page is asked for at once, from
  // the id after the last, and the replay is exact only once it is in.
  Harness h;
  const long long now = wall_now().ns / 1'000'000;
  std::string page = "[";
  for (int i = 0; i < 1000; ++i) page += (i > 0 ? "," : "") + my_trade(5000 + i, now - 1000);
  page += "]";
  {
    const std::lock_guard lock(h.trades_mu);
    h.trades_replies = {{200, page}, {503, "Service Unavailable"}};
  }
  {
    Resumed r(h, now - 60'000, {"5000"});
    CHECK_FALSE(r.first_exact());
    CHECK(r.oc.count(EventType::OrderFill) == 999);
    const auto q = h.srv.frames("myTrades");
    REQUIRE(q.size() >= 2);
    CHECK(query_param(q[0], "startTime") == std::to_string(now - 60'000));
    CHECK(query_param(q[1], "fromId") == "6000");
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: a 429 to one of a pool's accounts pauses the others on the IP") {
  // Binance counts request weight per IP. A pool's accounts share it (share_ip_weight): the
  // account the 429 went to is not the only one that must wait, or the others' next requests
  // earn the 418 ban.
  Harness h;
  const long long now = wall_now().ns / 1'000'000;
  {
    const std::lock_guard lock(h.trades_mu);
    h.trades_replies = {{429, R"({"code":-1003,"msg":"Too many requests."})"}};
  }
  BinanceVenueConfig pooled = h.config(false);
  pooled.share_ip_weight = true;
  BinanceVenueConfig other = pooled;
  other.name = "fake-binance-2";
  const BinanceVenue member(VenueId{1}, other);
  BinanceVenueConfig lone_cfg = h.config(false);
  lone_cfg.name = "fake-binance-3";
  const BinanceVenue lone(VenueId{2}, lone_cfg);  // not in the pool: its own window
  CHECK_FALSE(member.rate_limiter().in_cooldown(net::Reactor::now_ns()));
  {
    Resumed r(pooled, now - 60'000, {});
    REQUIRE(pump_until(r.reactor, [&] { return r.venue->rate_limiter().cooldowns() >= 1; }));
    CHECK(member.rate_limiter().in_cooldown(net::Reactor::now_ns()));
    CHECK(member.rate_limiter().cooldowns() == 0);  // the count is the account's that was told
    CHECK_FALSE(lone.rate_limiter().in_cooldown(net::Reactor::now_ns()));
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: a replay more than 24 hours back walks 24-hour windows") {
  // myTrades takes a range of 24 hours at most. Spot clamped an older start to 24 hours ago, so a
  // restart after a longer outage never asked for the trades before that (and said so: never
  // exact). The history itself is kept.
  Harness h;
  constexpr std::int64_t kDay = 24LL * 3600 * 1000;
  const std::int64_t since = wall_now().ns / 1'000'000 - 30LL * 3600 * 1000;
  {
    Resumed r(h, since, {});
    CHECK(r.first_exact());
    const auto q = h.srv.frames("myTrades");
    REQUIRE(q.size() >= 2);
    CHECK(query_param(q[0], "startTime") == std::to_string(since));
    CHECK(query_param(q[0], "endTime") == std::to_string(since + kDay - 1));
    CHECK(query_param(q[1], "startTime") == std::to_string(since + kDay));
    CHECK(query_param(q[1], "endTime").empty());
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: a replayed trade of an order this process never saw acked names it") {
  // myTrades names the order by orderId only. An order a session placed and never heard back
  // about (it died first; behind fastmm-gateway, a gateway restarted since) is not in the orderId
  // map, so its fill named no order. The connector now asks GET /api/v3/order, once per order,
  // before the fill goes out; an order that is not FastMM's is asked for once.
  Harness h;
  const long long now = wall_now().ns / 1'000'000;
  {
    const std::lock_guard lock(h.trades_mu);
    h.trades_replies = {{200,
                         "[" + my_trade(7001, now - 2000, 555) + "," +
                             my_trade(7002, now - 1500, 555) + "," +
                             my_trade(7003, now - 1000, 556) + "]"}};
    h.order_replies = {{200, order_object(555, "fm000500000007")},
                       {200, order_object(556, "web_7f3a9c")}};
  }
  {
    Resumed r(h, now - 60'000, {});
    CHECK(r.first_exact());
    const auto a = replayed(r.oc, "7001");
    const auto b = replayed(r.oc, "7002");
    const auto c = replayed(r.oc, "7003");
    REQUIRE(a.size() == 1);
    REQUIRE(b.size() == 1);
    REQUIRE(c.size() == 1);
    CHECK(a[0]->cl_ord_id == looked_up_id());
    CHECK(b[0]->cl_ord_id == looked_up_id());
    CHECK(a[0]->venue_order_id.view() == "555");
    CHECK_FALSE(c[0]->cl_ord_id.valid());  // someone else's order on the account, for good
    CHECK((c[0]->flags & OrderFillMsg::kUnresolved) == 0);
    const auto q = h.srv.frames("order");
    REQUIRE(q.size() == 2);
    CHECK(query_param(q[0], "orderId") == "555");
    CHECK(query_param(q[0], "symbol") == "BTCUSDT");
    CHECK(query_param(q[1], "orderId") == "556");
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: a failed order lookup is asked again at the next replay") {
  // The lookup fails: the fill goes out naming no order (as before), and the retry 5 s later asks
  // again and sends the fill once more, naming its order; the engine keeps one of the two.
  Harness h;
  const long long now = wall_now().ns / 1'000'000;
  {
    const std::lock_guard lock(h.trades_mu);
    h.trades_replies = {{200, "[" + my_trade(7001, now - 2000, 555) + "]"}};
    h.order_replies = {{503, "Service Unavailable"}, {200, order_object(555, "fm000500000007")}};
  }
  {
    Resumed r(h, now - 60'000, {});
    CHECK(r.first_exact());  // every execution was read
    {
      const auto first = replayed(r.oc, "7001");
      REQUIRE(first.size() == 1);
      CHECK_FALSE(first[0]->cl_ord_id.valid());
      CHECK((first[0]->flags & OrderFillMsg::kUnresolved) != 0);  // to be sent again
    }
    REQUIRE(pump_until(
        r.reactor,
        [&] {
          r.oc.take(r.orders);
          return replayed(r.oc, "7001").size() == 2;
        },
        10'000));
    const auto both = replayed(r.oc, "7001");
    CHECK(both[1]->cl_ord_id == looked_up_id());
    CHECK(both[1]->venue_order_id.view() == "555");
    CHECK((both[1]->flags & OrderFillMsg::kUnresolved) == 0);
    CHECK(h.srv.frames("order").size() == 2);
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: with the order table full an order or replace is refused, not sent") {
  // Before, the order went out untracked: its reply carried no instrument and a replace of it was
  // refused as unknown; a replace that found no room went out and left its new order untracked.
  Harness h;
  // Thousands of orders within seconds: windows that hold them (the fake's replies report counts
  // of 1 and 3, which the limiter takes only as low as what it sent in the last 2 s), the account's
  // order limit among them, which the replies name.
  h.orders_limit_10s = 100000;
  for (const auto& [from, to] :
       {std::pair<std::string, std::string>{R"("intervalNum":10,"limit":50})",
                                            R"("intervalNum":10,"limit":100000})"},
        std::pair<std::string, std::string>{R"("intervalNum":1,"limit":6000})",
                                            R"("intervalNum":1,"limit":100000})"}}) {
    REQUIRE(h.exchange_info.find(from) != std::string::npos);
    h.exchange_info.replace(h.exchange_info.find(from), from.size(), to);
  }
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(4U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenue venue(VenueId{0}, h.config(false));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);
    Collected oc;
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::Reconcile) >= 2;  // the start-up sweep, over the order connection
    }));
    constexpr std::size_t kRoom = kShadowSlots - kShadowSlots / 8;
    const auto id_of = [](std::size_t k) {
      return make_cl_ord_id(2, static_cast<std::uint32_t>(k));
    };
    const auto push_new = [&](ClientOrderId id) {
      OutNewOrderMsg n{};
      init_header(n, EventType::OutNewOrder, InstrumentId{0}, VenueId{0});
      n.cl_ord_id = id;
      n.side = Side::Buy;
      n.type = OrderType::PostOnly;
      n.price = Price::from_decimal("70000").value();
      n.qty = Qty::from_decimal("0.001").value();
      REQUIRE(outbound.try_push(&n, n.hdr.len));
    };
    // Acks from the replies (the fake's execution reports name another order).
    std::size_t acked = 0;
    const auto count_acks = [&] {
      oc.take(orders);
      acked = 0;
      for (const auto& m : oc.all) {
        if (RecordingSink::type_of(m) == EventType::OrderAck &&
            cl_ord_id_epoch(RecordingSink::as<OrderAckMsg>(m).cl_ord_id) == 2)
          ++acked;
      }
    };
    // In batches, the replies keeping up.
    for (std::size_t k = 1; k <= kRoom; k += 40) {
      const std::size_t end = std::min(kRoom + 1, k + 40);
      for (std::size_t j = k; j < end; ++j) push_new(id_of(j));
      venue.on_wake();
      REQUIRE(pump_until(reactor, [&] {
        count_acks();
        return acked == end - 1;
      }));
    }
    REQUIRE(venue.shadow_count() == kRoom);

    push_new(id_of(kRoom + 1));
    OutReplaceMsg r{};
    init_header(r, EventType::OutReplace, InstrumentId{0}, VenueId{0});
    r.cl_ord_id = id_of(kRoom + 2);
    r.orig_cl_ord_id = id_of(1);
    r.venue_order_id.assign("4293153");
    r.price = Price::from_decimal("70001").value();
    r.qty = Qty::from_decimal("0.001").value();
    REQUIRE(outbound.try_push(&r, r.hdr.len));
    venue.on_wake();
    const auto refused = [&](ClientOrderId id) {
      return oc.first_if<OrderRejectMsg>(EventType::OrderReject, [&](const OrderRejectMsg& m) {
        return m.cl_ord_id == id && m.reason == RejectReason::OrderTableFull;
      });
    };
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return refused(id_of(kRoom + 1)) != nullptr && refused(id_of(kRoom + 2)) != nullptr;
    }));
    CHECK(refused(id_of(kRoom + 1))->hdr.instrument == InstrumentId{0});

    // The snapshot names none of them: swept, and the next order goes. Its reply comes after every
    // frame sent before it on the order connection.
    const std::size_t reconciles = oc.count(EventType::Reconcile);
    venue.request_open_orders();
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::Reconcile) == reconciles + 2;
    }));
    CHECK(venue.shadow_count() == 0);
    push_new(id_of(kRoom + 3));
    venue.on_wake();
    REQUIRE(pump_until(reactor, [&] {
      count_acks();
      return acked == kRoom + 1;
    }));
    std::size_t places = 0;
    std::size_t replaces = 0;
    for (const auto& f : h.srv.frames("/ws-api/v3")) {
      places += f.find("\"order.place\"") != std::string::npos ? 1U : 0U;
      replaces += f.find("\"order.cancelReplace\"") != std::string::npos ||
                          f.find("\"order.amend") != std::string::npos
                      ? 1U
                      : 0U;
    }
    CHECK(places == kRoom + 1);
    CHECK(replaces == 0);
    venue.on_timer(net::Reactor::now_ns());
    CHECK(venue.status().shadows_refused == 2);
    venue.disconnect();
    reactor.run_once(0);
  }
  h.srv.stop();
}

namespace {

// The BalanceMsg records among `c`, in order.
std::vector<BalanceMsg> balances_of(const Collected& c) {
  std::vector<BalanceMsg> out;
  for (const auto& m : c.all) {
    if (RecordingSink::type_of(m) == EventType::Balance)
      out.push_back(RecordingSink::as<BalanceMsg>(m));
  }
  return out;
}

bool reconcile_ended(const Collected& c) {
  return c.first_if<ReconcileMsg>(EventType::Reconcile, [](const ReconcileMsg& m) {
    return m.kind == ReconcileMsg::Kind::End;
  }) != nullptr;
}

}  // namespace

TEST_CASE("binance.venue: the start-up balance snapshot and a stream update") {
  Harness h;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenue venue(VenueId{0}, h.config(false));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    const std::int64_t before_ms = venue.venue_time_ms();
    venue.connect(reactor);
    Collected oc;
    // After the start-up sweep, account.status on the order connection: the documented reply
    // lists BNB, BTC and USDT; the engine keeps BTC and USDT.
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      const auto b = balances_of(oc);
      return reconcile_ended(oc) && !b.empty() && (b.back().flags & BalanceMsg::kSnapshotEnd) != 0;
    }));
    const std::int64_t after_ms = venue.venue_time_ms();
    CHECK(h.account_requests.load() == 1);
    CHECK(h.srv.frames("account").empty());  // the WS API, not REST
    const std::vector<BalanceMsg> snap = balances_of(oc);
    REQUIRE(snap.size() == 2);
    CHECK(snap[0].asset.view() == "BTC");
    CHECK(snap[0].free == Notional::from_decimal("1.3447112").value());
    CHECK(snap[0].locked == Notional::from_decimal("0.086").value());
    CHECK(snap[0].total == Notional::from_decimal("1.4307112").value());
    CHECK(snap[1].asset.view() == "USDT");
    CHECK(snap[1].free == Notional::from_decimal("1021.21").value());
    for (const BalanceMsg& b : snap) {
      CHECK((b.flags & BalanceMsg::kSnapshot) != 0);
      CHECK((b.flags & BalanceMsg::kAccount) == 0);
      CHECK(b.hdr.venue == VenueId{0});
      // The venue clock when the reply arrived.
      CHECK(b.hdr.exch_ts.ns >= before_ms * 1'000'000);
      CHECK(b.hdr.exch_ts.ns <= after_ms * 1'000'000);
    }
    CHECK((snap[0].flags & BalanceMsg::kSnapshotEnd) == 0);
    CHECK((snap[1].flags & BalanceMsg::kSnapshotEnd) != 0);

    // outboundAccountPosition: an update of the kept assets it names, stamped with u.
    h.srv.run_on_server([&] {
      if (h.user_session == nullptr) return;
      h.user_session->send_text(
          R"({"subscriptionId":0,"event":{"e":"outboundAccountPosition","E":1789295201001,"u":1789295200990,"B":[{"a":"USDT","f":"950.00000000","l":"71.21000000"},{"a":"BNB","f":"1.00000000","l":"0.00000000"}]}})");
    });
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return balances_of(oc).size() == 3;
    }));
    const BalanceMsg upd = balances_of(oc).back();
    CHECK(upd.asset.view() == "USDT");
    CHECK(upd.flags == 0);
    CHECK(upd.free == Notional::from_decimal("950").value());
    CHECK(upd.locked == Notional::from_decimal("71.21").value());
    CHECK(upd.total == Notional::from_decimal("1021.21").value());
    CHECK(upd.hdr.exch_ts.ns == 1789295200990LL * 1'000'000);
    // position_from_balance is off: no PositionUpdate reaches the engine.
    CHECK(oc.count(EventType::PositionUpdate) == 0);
    venue.disconnect();
    reactor.run_once(0);
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: a failed balance fetch does not hold up the order snapshot") {
  // REST order entry: the snapshot and the balances go over REST (GET /api/v3/account).
  Harness h;
  h.account_fails = true;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenueConfig cfg = h.config(false);
    cfg.ws_order_api = false;
    BinanceVenue venue(VenueId{0}, cfg);
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);
    Collected oc;
    const auto snapshot_ended = [&] {
      const auto b = balances_of(oc);
      return !b.empty() && (b.back().flags & BalanceMsg::kSnapshotEnd) != 0;
    };
    // No order connection, so no start-up sweep: the engine asks.
    venue.request_open_orders();
    // The open orders are reconciled; the balance request after it fails.
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return reconcile_ended(oc) && h.account_requests.load() >= 1;
    }));
    CHECK(h.rest_open_orders.load() >= 1);
    CHECK(balances_of(oc).empty());
    const std::vector<std::string> queries = h.srv.frames("account");
    REQUIRE_FALSE(queries.empty());
    CHECK(queries[0].starts_with("omitZeroBalances=true&recvWindow="));
    // Asked again after ReconcileDriver::kRetryNs (5 s); now it answers: BTC (LTC is not kept).
    h.account_fails = false;
    REQUIRE(pump_until(
        reactor,
        [&] {
          oc.take(orders);
          return snapshot_ended();
        },
        10'000));
    CHECK(h.account_requests.load() >= 2);
    const std::vector<BalanceMsg> snap = balances_of(oc);
    REQUIRE(snap.size() == 1);
    CHECK(snap[0].asset.view() == "BTC");
    CHECK(snap[0].free == Notional::from_decimal("4723846.89208129").value());
    CHECK(snap[0].flags == (BalanceMsg::kSnapshot | BalanceMsg::kSnapshotEnd));
    venue.disconnect();
    reactor.run_once(0);
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: a REST order queued behind a slow one past recvWindow is accepted") {
  // The REST orders go one at a time on their connection. An order sent while the one before is
  // still being answered waits behind it; signed when queued, it arrived older than recvWindow:
  // -1021 (live, behind a sweep's 85 myTrades on 4 accounts, when replays and orders shared one
  // connection). It is signed when it goes out.
  Harness h;
  h.recv_window_ms = 300;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  {
    BinanceVenueConfig cfg = h.config(false);
    cfg.ws_order_api = false;
    cfg.recv_window_ms = 300;
    BinanceVenue venue(VenueId{0}, cfg);
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue.subscribe(ids);
    venue.connect(reactor);
    Collected oc;
    auto send_order = [&](const char* id) {
      OutNewOrderMsg n{};
      init_header(n, EventType::OutNewOrder, InstrumentId{0}, VenueId{0});
      n.cl_ord_id = decode_cl_ord_id(id).value();
      n.side = Side::Buy;
      n.type = OrderType::PostOnly;
      n.price = Price::from_decimal("70000").value();
      n.qty = Qty::from_decimal("0.001").value();
      REQUIRE(outbound.try_push(&n, n.hdr.len));
      venue.on_wake();
    };
    h.hold_rest_orders = true;
    send_order("fm000100000001");
    REQUIRE(pump_until(reactor, [&] { return h.rest_orders_seen.load() == 1; }));
    send_order("fm000100000002");
    // Three recvWindows behind the first order.
    static_cast<void>(pump_until(reactor, [] { return false; }, 900));
    CHECK(h.rest_orders_seen.load() == 1);
    h.hold_rest_orders = false;
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::OrderAck) + oc.count(EventType::OrderReject) >= 2;
    }));
    CHECK(oc.count(EventType::OrderAck) == 2);
    CHECK(oc.count(EventType::OrderReject) == 0);
    CHECK(h.srv.frames("rest_order") ==
          std::vector<std::string>{"fm000100000001", "fm000100000002"});
    CHECK(h.stale.load() == 0);
    venue.disconnect();
    reactor.run_once(0);
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: a fill audit reads myTrades apart from the replay and emits nothing") {
  Harness h;
  const long long now = wall_now().ns / 1'000'000;
  {
    Resumed r(h, now - 60'000, {});
    const int before = h.my_trades.load();
    const std::size_t fills = r.oc.count(EventType::OrderFill);
    {
      const std::lock_guard lock(h.trades_mu);
      h.trades_replies = {{200,
                           "[" + my_trade(9001, now - 50'000) + "," + my_trade(9002, now - 20'000) +
                               "," + my_trade(9003, now - 1'000, 555) + "]"}};
    }
    bool done = false;
    bool complete = false;
    std::vector<AuditFill> rows;
    REQUIRE(r.venue->can_audit_executions());
    REQUIRE(
        r.venue->audit_executions(now - 30'000, now - 500, [&](bool c, std::vector<AuditFill> got) {
          done = true;
          complete = c;
          rows = std::move(got);
        }));
    // One at a time.
    CHECK_FALSE(r.venue->audit_executions(now - 30'000, now, [](bool, std::vector<AuditFill>) {}));
    REQUIRE(pump_until(r.reactor, [&] { return done; }));
    CHECK(complete);
    REQUIRE(rows.size() == 2);  // 9001 is before the window
    CHECK(rows[0].exec_id == "9002");
    CHECK(rows[0].venue == "fake-binance");
    CHECK(rows[0].symbol == "BTCUSDT");
    CHECK(rows[0].order_id == "4293153");
    CHECK(rows[0].side == Side::Buy);
    CHECK(rows[0].price_raw == Price::from_decimal("70000").value().raw);
    CHECK(rows[0].qty_raw == Qty::from_decimal("0.0001").value().raw);
    CHECK(rows[0].fee_raw == 10);
    CHECK(rows[0].fee_asset == "BTC");
    CHECK(rows[0].time_ms == now - 20'000);
    CHECK(rows[1].order_id == "555");
    const auto q = h.srv.frames("myTrades");
    REQUIRE(q.size() == static_cast<std::size_t>(before) + 1);
    CHECK(query_param(q.back(), "startTime") == std::to_string(now - 30'000));
    // Nothing reached the engine, and no order was looked up for the audit's rows.
    static_cast<void>(pump_until(r.reactor, [] { return false; }, 100));
    r.oc.take(r.orders);
    CHECK(r.oc.count(EventType::OrderFill) == fills);
    CHECK(h.srv.frames("order").empty());

    // A query that fails ends the audit incomplete; the next one starts afresh.
    {
      const std::lock_guard lock(h.trades_mu);
      h.trades_replies = {{500, R"({"code":-1001,"msg":"Internal error."})"}};
    }
    done = false;
    REQUIRE(r.venue->audit_executions(now - 30'000, now, [&](bool c, std::vector<AuditFill> got) {
      done = true;
      complete = c;
      rows = std::move(got);
    }));
    REQUIRE(pump_until(r.reactor, [&] { return done; }));
    CHECK_FALSE(complete);
    done = false;
    REQUIRE(r.venue->audit_executions(now - 30'000, now, [&](bool c, std::vector<AuditFill>) {
      done = true;
      complete = c;
    }));
    REQUIRE(pump_until(r.reactor, [&] { return done; }));
    CHECK(complete);
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: a disconnect ends a fill audit incomplete") {
  Harness h;
  const long long now = wall_now().ns / 1'000'000;
  {
    Resumed r(h, now - 60'000, {});
    h.hold_trades = true;
    bool done = false;
    bool complete = true;
    const int before = h.my_trades.load();
    REQUIRE(r.venue->audit_executions(now - 30'000, now, [&](bool c, std::vector<AuditFill>) {
      done = true;
      complete = c;
    }));
    REQUIRE(pump_until(r.reactor, [&] { return h.my_trades.load() > before; }));
    r.venue->disconnect();
    CHECK(done);
    CHECK_FALSE(complete);
    CHECK_FALSE(r.venue->audit_executions(now - 30'000, now, [](bool, std::vector<AuditFill>) {}));
    h.hold_trades = false;
  }
  h.srv.stop();
}

namespace {

// Five more spot symbols in the fake's exchangeInfo, copies of BTCUSDT; the six bases.
std::vector<std::string> six_symbols(Harness& h) {
  const std::vector<std::string> names{"BTC", "ETH", "SOL", "XRP", "BNB", "ADA"};
  const std::size_t at = h.exchange_info.find(R"({"symbol":"BTCUSDT")");
  const std::size_t end = h.exchange_info.rfind("]}");
  REQUIRE(at != std::string::npos);
  const std::string btc = h.exchange_info.substr(at, end - at);
  std::string more;
  for (std::size_t i = 1; i < names.size(); ++i) {
    std::string s = btc;
    s.replace(s.find("BTCUSDT"), 7, names[i] + "USDT");
    s.replace(s.find(R"("baseAsset":"BTC")"), 17, R"("baseAsset":")" + names[i] + "\"");
    more += "," + s;
  }
  h.exchange_info.insert(end, more);
  return names;
}

void add_instruments(InstrumentTable& instruments, const std::vector<std::string>& bases) {
  for (const std::string& b : bases) {
    const std::string symbol = b + "USDT";
    REQUIRE(instruments.add(make_instrument(symbol.c_str(), 0, b.c_str(), "USDT")));
  }
}

}  // namespace

TEST_CASE("binance.venue: a fill audit reads the symbols with executions in its window") {
  // Five accounts of one IP quoted 85 symbols each, and every fill audit read myTrades of all 85
  // (weight 20 each) behind the replays doing the same: the IP's bulk weight was spent, and live
  // nine audits in ten were not done. Orders on a symbol are no sign of an execution; a fill is.
  Harness h;
  const std::vector<std::string> names = six_symbols(h);
  InstrumentTable instruments;
  add_instruments(instruments, names);
  RecordingSink md(8U << 20);
  RecordingSink orders(4U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  Collected oc;
  {
    BinanceVenue venue(VenueId{0}, h.config(false));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    std::vector<InstrumentId> ids;
    for (std::size_t i = 0; i < names.size(); ++i)
      ids.push_back(InstrumentId{static_cast<std::uint32_t>(i)});
    venue.subscribe(ids);
    venue.resume_executions(wall_now().ns / 1'000'000 - 60'000, {});
    venue.connect(reactor);
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::Reconcile) >= 2;  // the start-up sweep
    }));
    // The audit's window starts 1.5 s before the orders, as FillAuditor's starts kMarginMs before
    // its own: a fill is noted at its receive time in the connector's venue time, and the clock
    // offset it took from the fake's GET /api/v3/time is behind by however late that reply was
    // read (tens of ms with the machine loaded), which put a fill a few ms after a window start
    // taken on the wall clock before it. 3 s after the start: the window starts after the
    // connector began counting, so the symbols without a fill in it are quiet.
    std::this_thread::sleep_for(std::chrono::seconds(3));
    const long long from = wall_now().ns / 1'000'000 - 1'500;

    // An order on every symbol; the venue fills the one on BTCUSDT (the fake's TRADE report).
    for (std::size_t i = 0; i < names.size(); ++i) {
      OutNewOrderMsg n{};
      init_header(
          n, EventType::OutNewOrder, InstrumentId{static_cast<std::uint32_t>(i)}, VenueId{0});
      n.cl_ord_id = decode_cl_ord_id("fm00010000000" + std::to_string(i + 1)).value();
      n.side = Side::Buy;
      n.type = OrderType::PostOnly;
      n.price = Price::from_decimal("70000").value();
      n.qty = Qty::from_decimal("0.001").value();
      REQUIRE(outbound.try_push(&n, n.hdr.len));
    }
    venue.on_wake();
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::OrderFill) >= names.size();
    }));

    bool done = false;
    bool complete = false;
    REQUIRE(venue.audit_executions(
        from, wall_now().ns / 1'000'000, [&](bool c, std::vector<AuditFill>) {
          done = true;
          complete = c;
        }));
    REQUIRE(pump_until(reactor, [&] { return done; }));
    CHECK(complete);
    // The audit's queries, by their window's start (the replay's sweep asks from its watermarks).
    std::vector<std::string> audited;
    for (const std::string& f : h.srv.frames("myTrades")) {
      if (query_param(f, "startTime") == std::to_string(from))
        audited.push_back(query_param(f, "symbol"));
    }
    CHECK(audited == std::vector<std::string>{"BTCUSDT"});
    venue.disconnect();
    reactor.run_once(0);
  }
  h.srv.stop();
}

TEST_CASE(
    "binance.venue: a cancel that finds its order over reconciles without reading every symbol") {
  // Live (anchor-live23): the cancel that races the fill finishing its order is refused,
  // -2011 "Unknown order sent.", and asks for a reconciliation. The fill had ended the order's
  // shadow and the error names no symbol, so the connector named no instrument and read every
  // symbol's myTrades for it: 85 queries every few minutes on the accounts that trade most, which
  // held the IP's bulk weight for a minute or two each time while the others' replays and fill
  // audits gave up. The fill that ended the order was heard of, and noted, already.
  Harness h;
  const std::vector<std::string> names = six_symbols(h);
  InstrumentTable instruments;
  add_instruments(instruments, names);
  RecordingSink md(8U << 20);
  RecordingSink orders(4U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  Collected oc;
  {
    BinanceVenue venue(VenueId{0}, h.config(false));
    REQUIRE(venue.load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
    std::vector<InstrumentId> ids;
    for (std::size_t i = 0; i < names.size(); ++i)
      ids.push_back(InstrumentId{static_cast<std::uint32_t>(i)});
    venue.subscribe(ids);
    // Watermarks ten minutes ahead: within the test's seconds no symbol has had an execution
    // since its watermark (in its first minutes a connector counts every symbol as active).
    venue.resume_executions(wall_now().ns / 1'000'000 + 600'000, {});
    venue.connect(reactor);
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::Reconcile) >= 2;  // the start-up sweep
    }));
    const std::size_t read = h.srv.frames("myTrades").size();
    CHECK(read == names.size());  // the connection's first replay reads every symbol

    // A cancel of an order the connector holds nothing of any more, refused as unknown.
    h.cancel_unknown = true;
    const std::size_t reconciles = oc.count(EventType::Reconcile);
    OutCancelMsg c{};
    init_header(c, EventType::OutCancel, InstrumentId{1}, VenueId{0});
    c.cl_ord_id = decode_cl_ord_id("fm000100000009").value();
    c.venue_order_id.assign("4293199");
    REQUIRE(outbound.try_push(&c, c.hdr.len));
    venue.on_wake();
    REQUIRE(pump_until(reactor, [&] {
      oc.take(orders);
      return oc.count(EventType::OrderCancelReject) == 1 &&
             oc.count(EventType::Reconcile) >= reconciles + 2;
    }));
    // The reconciliation it asked for read no symbol's myTrades.
    CHECK(h.srv.frames("myTrades").size() == read);
    venue.disconnect();
    reactor.run_once(0);
  }
  h.srv.stop();
}

TEST_CASE("binance.venue: a failed query of the account's order limits keeps exchangeInfo's") {
  Harness h;
  h.order_limits_fail = true;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  RecordingSink md(8U << 20);
  RecordingSink orders(1U << 20, SinkPolicy::Spin);
  MsgRing outbound(1U << 16);
  net::Reactor reactor;
  SymbolTable symbols;
  BinanceVenue venue(VenueId{0}, h.config(false));
  REQUIRE(venue.load_reference_data(instruments));
  REQUIRE(symbols.build(instruments));
  venue.attach(symbols, instruments, md.sink, orders.sink, &outbound);
  const InstrumentId ids[] = {InstrumentId{0}};
  venue.subscribe(ids);
  venue.connect(reactor);
  REQUIRE(pump_until(reactor, [&] {
    return h.order_limit_requests.load() == 1 && venue.status().rest_errors >= 1;
  }));
  const OrderBudget b = venue.budget_source().load();
  CHECK(b.orders_10s.limit == 50);
  CHECK(b.orders_1d.limit == 160'000);
  CHECK_FALSE(venue.fatal());
  venue.disconnect();
  h.srv.stop();
}

namespace {

// A connected venue on one instrument, BTCUSDT, that reads its rules only when asked.
struct RulesVenue {
  Harness h;
  InstrumentTable instruments;
  RecordingSink md{8U << 20};
  RecordingSink orders{1U << 20, SinkPolicy::Spin};
  MsgRing outbound{1U << 16};
  net::Reactor reactor;
  SymbolTable symbols;
  std::unique_ptr<BinanceVenue> venue;
  Collected oc;

  RulesVenue() {
    REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
    BinanceVenueConfig c = h.config(false);
    c.rules_refresh_ns = 0;
    venue = std::make_unique<BinanceVenue>(VenueId{0}, c);
    REQUIRE(venue->load_reference_data(instruments));
    REQUIRE(symbols.build(instruments));
    venue->attach(symbols, instruments, md.sink, orders.sink, &outbound);
    const InstrumentId ids[] = {InstrumentId{0}};
    venue->subscribe(ids);
    venue->connect(reactor);
    REQUIRE(pump_until(reactor, [&] {
      static_cast<void>(md.drain());
      oc.take(orders);
      std::size_t live = 0;
      for (const auto& m : oc.all) {
        if (RecordingSink::type_of(m) == EventType::ConnectionState &&
            RecordingSink::as<ConnectionStateMsg>(m).state == ConnState::Live)
          ++live;
      }
      return live >= 2;
    }));
  }
  ~RulesVenue() {
    venue->disconnect();
    reactor.run_once(0);
  }
  // One read, to its reply.
  void read() {
    const std::uint64_t reads = venue->rules().reads();
    REQUIRE(venue->refresh_rules());
    REQUIRE(venue->rules().reads() == reads + 1);
    REQUIRE(pump_until(reactor, [&] {
      static_cast<void>(md.drain());
      oc.take(orders);
      return !venue->rules().in_flight();
    }));
  }
};

}  // namespace

TEST_CASE("binance.venue: a new lot step and a halt are read again and reported to the engine") {
  RulesVenue f;
  const InstrumentId btc{0};
  CHECK(f.venue->rules().seeded(btc));
  CHECK(f.venue->rules().trading(btc));
  CHECK(f.instruments.get(btc).status == TradingStatus::Trading);

  f.read();  // nothing changed: nothing reported
  CHECK(f.oc.count(EventType::InstrumentRules) == 0);

  // A split moves the lot step and the minimum; the symbol is in a break meanwhile.
  f.h.edit_info(R"("minQty":"0.00001000","maxQty":"9000.00000000","stepSize":"0.00001000")",
                R"("minQty":"0.01000000","maxQty":"9000.00000000","stepSize":"0.01000000")");
  f.h.edit_info(R"("status":"TRADING")", R"("status":"BREAK")");
  f.read();
  REQUIRE(f.oc.count(EventType::InstrumentRules) == 1);
  const auto* m = f.oc.last<InstrumentRulesMsg>(EventType::InstrumentRules);
  CHECK(m->hdr.instrument == btc);
  CHECK(m->hdr.venue == VenueId{0});
  CHECK(m->lot == Qty::from_decimal("0.01").value());
  CHECK(m->min_qty == Qty::from_decimal("0.01").value());
  CHECK(m->tick == Price::from_decimal("0.01").value());
  CHECK(m->status == TradingStatus::Halted);
  CHECK(m->changed ==
        (InstrumentRulesMsg::kLot | InstrumentRulesMsg::kMinQty | InstrumentRulesMsg::kStatus));
  CHECK(m->cause == InstrumentRulesMsg::kRefresh);
  CHECK_FALSE(f.venue->rules().trading(btc));

  // The kill switch does not ask the venue to cancel on a symbol it refuses cancels for.
  CHECK(f.venue->cancel_all());
  CHECK(f.h.cancel_all_ok.load() == 0);
  CHECK(f.h.cancel_all_bad.load() == 0);

  // Trading again: only the status changed.
  f.h.edit_info(R"("status":"BREAK")", R"("status":"TRADING")");
  f.read();
  REQUIRE(f.oc.count(EventType::InstrumentRules) == 2);
  m = f.oc.last<InstrumentRulesMsg>(EventType::InstrumentRules);
  CHECK(m->changed == InstrumentRulesMsg::kStatus);
  CHECK(m->status == TradingStatus::Trading);
  CHECK(m->lot == Qty::from_decimal("0.01").value());
  CHECK(f.venue->rules().trading(btc));
  CHECK(f.venue->cancel_all());
  CHECK(f.h.cancel_all_ok.load() == 1);
}

TEST_CASE("binance.venue: a LOT_SIZE refusal asks for the rules again") {
  RulesVenue f;
  const std::int64_t now = net::Reactor::now_ns();
  CHECK_FALSE(f.venue->rules().due(now + 3'600'000'000'000));  // no period: only when asked
  f.h.place_lot_error = true;
  f.h.edit_info(R"("minQty":"0.00001000","maxQty":"9000.00000000","stepSize":"0.00001000")",
                R"("minQty":"0.01000000","maxQty":"9000.00000000","stepSize":"0.01000000")");
  OutNewOrderMsg n{};
  init_header(n, EventType::OutNewOrder, InstrumentId{0}, VenueId{0});
  n.cl_ord_id = decode_cl_ord_id("fm000100000001").value();
  n.side = Side::Buy;
  n.type = OrderType::PostOnly;
  n.price = Price::from_decimal("70000").value();
  n.qty = Qty::from_decimal("0.001").value();
  REQUIRE(f.outbound.try_push(&n, n.hdr.len));
  f.venue->on_wake();
  REQUIRE(pump_until(f.reactor, [&] {
    f.oc.take(f.orders);
    return f.oc.count(EventType::OrderReject) == 1;
  }));
  CHECK(f.oc.last<OrderRejectMsg>(EventType::OrderReject)->reason == RejectReason::InvalidLot);
  // Due once the refusal gap has passed since the last read: at once, as none was made yet. The
  // connector's housekeeping makes the read; the test makes it if the housekeeping has not.
  CHECK(f.venue->rules().due(net::Reactor::now_ns() + RulesWatch::kRefusalGapNs));
  REQUIRE(pump_until(f.reactor, [&] {
    f.oc.take(f.orders);
    if (f.venue->rules().reads() == 0) static_cast<void>(f.venue->refresh_rules());
    return f.oc.count(EventType::InstrumentRules) == 1;
  }));
  const auto* m = f.oc.last<InstrumentRulesMsg>(EventType::InstrumentRules);
  CHECK(m->cause == InstrumentRulesMsg::kRefusal);
  CHECK(m->lot == Qty::from_decimal("0.01").value());
  CHECK(m->status == TradingStatus::Trading);
}

TEST_CASE("binance.venue: a delisted symbol in the batched rules read is found and closed") {
  Harness h;
  const std::vector<std::string> bases = six_symbols(h);
  InstrumentTable instruments;
  add_instruments(instruments, {bases[0], bases[1], bases[2]});
  BinanceVenueConfig c = h.config(false);
  c.rules_refresh_ns = 0;
  auto venue = std::make_unique<BinanceVenue>(VenueId{0}, c);
  REQUIRE(venue->load_reference_data(instruments));
  SymbolTable symbols;
  REQUIRE(symbols.build(instruments));
  RecordingSink md{8U << 20};
  RecordingSink orders{1U << 20, SinkPolicy::Spin};
  MsgRing outbound{1U << 16};
  net::Reactor reactor;
  Collected oc;
  venue->attach(symbols, instruments, md.sink, orders.sink, &outbound);
  const InstrumentId ids[] = {InstrumentId{0}, InstrumentId{1}, InstrumentId{2}};
  venue->subscribe(ids);
  venue->connect(reactor);
  const auto pump = [&](auto&& done) {
    return pump_until(
        reactor,
        [&] {
          static_cast<void>(md.drain());
          oc.take(orders);
          return done();
        },
        15000);
  };
  REQUIRE(pump([&] {
    std::size_t live = 0;
    for (const auto& m : oc.all) {
      if (RecordingSink::type_of(m) == EventType::ConnectionState &&
          RecordingSink::as<ConnectionStateMsg>(m).state == ConnState::Live)
        ++live;
    }
    return live >= 2;
  }));
  const InstrumentId eth{1};
  {
    const std::lock_guard lock(h.info_mu);
    h.delisted.push_back("ETHUSDT");
  }
  // SOL goes into a break meanwhile: its one-symbol read reports it.
  h.edit_info(R"("symbol":"SOLUSDT","status":"TRADING")", R"("symbol":"SOLUSDT","status":"BREAK")");
  const int batch0 = h.info_batch.load();
  // The batch is refused; the connector reads the three one by one on its own, closes ETH, and
  // takes SOL's break from its one-symbol read.
  REQUIRE(venue->refresh_rules());
  REQUIRE(pump([&] {
    return !venue->rules().in_flight() && h.info_single.load() >= 3 && !venue->rules().trading(eth);
  }));
  CHECK(h.info_batch.load() == batch0 + 1);
  CHECK(h.info_single.load() == 3);
  CHECK(venue->rules().trading(InstrumentId{0}));
  CHECK_FALSE(venue->rules().trading(InstrumentId{2}));
  CHECK(venue->rules().last(eth).status == TradingStatus::Closed);
  std::size_t eth_closed = 0;
  for (const auto& m : oc.all) {
    if (RecordingSink::type_of(m) != EventType::InstrumentRules) continue;
    const auto& r = RecordingSink::as<InstrumentRulesMsg>(m);
    if (r.hdr.instrument == eth && r.status == TradingStatus::Closed) ++eth_closed;
  }
  CHECK(eth_closed == 1);

  // The batch goes on without ETH, and the venue answers it.
  h.edit_info(R"("symbol":"SOLUSDT","status":"BREAK")", R"("symbol":"SOLUSDT","status":"TRADING")");
  REQUIRE(pump([&] { return !venue->rules().in_flight(); }));
  REQUIRE(venue->refresh_rules());
  REQUIRE(
      pump([&] { return !venue->rules().in_flight() && venue->rules().trading(InstrumentId{2}); }));
  CHECK(h.info_batch.load() == batch0 + 2);
  CHECK(h.info_single.load() == 3);
  CHECK_FALSE(venue->rules().trading(eth));
  venue->disconnect();
  reactor.run_once(0);
}

TEST_CASE("binance.venue: the first periodic rules read comes a period after the start-up read") {
  Harness h;
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  BinanceVenue venue(VenueId{0}, h.config(false));
  REQUIRE(venue.load_reference_data(instruments));
  const std::int64_t now = net::Reactor::now_ns();
  CHECK_FALSE(venue.rules().due(now));
  CHECK_FALSE(venue.rules().due(now + RulesWatch::kDefaultPeriodNs / 2));
  CHECK(venue.rules().due(now + RulesWatch::kDefaultPeriodNs));
}

TEST_CASE("binance.venue: a symbol not trading at start-up is kept, halted, not disabled") {
  Harness h;
  h.edit_info(R"("status":"TRADING")", R"("status":"BREAK")");
  InstrumentTable instruments;
  REQUIRE(instruments.add(make_instrument("BTCUSDT", 0, "BTC", "USDT")));
  BinanceVenue venue(VenueId{0}, h.config(false));
  REQUIRE(venue.load_reference_data(instruments));
  const Instrument& inst = instruments.get(InstrumentId{0});
  CHECK(inst.enabled());
  CHECK(inst.status == TradingStatus::Halted);
  CHECK_FALSE(venue.rules().trading(InstrumentId{0}));
}

TEST_CASE("binance.venue: rules_refresh_s") {
  VenueSectionView v;
  v.name = "b";
  std::map<std::string, std::string> extra;
  v.extra = &extra;
  CHECK(make_binance_config(v, true).rules_refresh_ns == 60'000'000'000);
  extra["rules_refresh_s"] = "0";
  CHECK(make_binance_config(v, true).rules_refresh_ns == 0);
  extra["rules_refresh_s"] = "300";
  CHECK(make_binance_config(v, true).rules_refresh_ns == 300'000'000'000);
  extra["rules_refresh_s"] = "5";
  CHECK_THROWS_AS(static_cast<void>(make_binance_config(v, true)), std::invalid_argument);
}

TEST_CASE("binance.venue: an IP ban holds REST until its end, then the venue reconciles") {
  // A 418 stopped REST until a restart: nothing reconciled the account again, and the venue's
  // cancel-all could not go. Now nothing goes out until the end the venue names, then the
  // executions and open orders are read again.
  Harness h;
  const long long now = wall_now().ns / 1'000'000;
  const long long until = now + 1500;
  {
    const std::lock_guard lock(h.trades_mu);
    h.trades_replies = {
        {418,
         R"({"code":-1003,"msg":"Way too many requests; IP(127.0.0.1) banned until )" +
             std::to_string(until) + R"(. Please use the websocket for live updates."})"}};
  }
  {
    Resumed r(h, now - 60'000, {});
    const auto* kill = r.oc.first_if<ControlMsg>(EventType::Control, [](const ControlMsg& m) {
      return m.command == ControlCommand::TripVenueKill;
    });
    REQUIRE(kill != nullptr);
    CHECK(static_cast<KillReason>(kill->arg) == KillReason::VenueHardStop);
    CHECK(h.srv.frames("myTrades").size() == 1);
    // Once the ban is over: the trades are read again and the open orders reconciled.
    REQUIRE(pump_until(
        r.reactor,
        [&] {
          r.oc.take(r.orders);
          return r.oc.count(EventType::Reconcile) >= 4;
        },
        10000));
    CHECK(wall_now().ns / 1'000'000 >= until);
    CHECK(h.srv.frames("myTrades").size() >= 2);
    CHECK_FALSE(r.venue->fatal());
  }
  h.srv.stop();
}
