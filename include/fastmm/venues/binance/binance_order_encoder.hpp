#pragma once
// Binance Spot order encoding + WebSocket API response decoding (6.4).
//
// Primary path: WebSocket API (web-socket-api.md, wss://ws-api.testnet.binance.vision/ws-api/v3)
//   order.place            symbol, side, type (LIMIT | LIMIT_MAKER | MARKET), timeInForce
//                          (GTC/IOC/FOK, LIMIT only), price, quantity, newClientOrderId,
//                          newOrderRespType=ACK, apiKey, recvWindow, timestamp, signature
//   order.cancel           symbol, orderId | origClientOrderId
//   order.cancelReplace    cancelReplaceMode=STOP_ON_FAILURE, cancelOrigClientOrderId |
//                          cancelOrderId, side, type, timeInForce, price, quantity,
//                          newClientOrderId, newOrderRespType=ACK
//   order.amend.keepPriority  symbol, orderId | origClientOrderId, newQty, newClientOrderId.
//                          Reduces the quantity of a resting order without giving up its place
//                          in the queue: the venue keeps the orderId and the executed quantity
//                          and only shrinks the remainder. Quantity down only — there is no
//                          price parameter, and newQty at or above the current quantity is
//                          refused (-2038). A replace that is not a pure size-down falls back
//                          to order.cancelReplace, which does go to the back of the queue.
//   openOrders.cancelAll   symbol
//   openOrders.status      symbol
//   session.logon          apiKey, timestamp, signature (Ed25519 only)
//   userDataStream.subscribe.signature  apiKey, timestamp, signature (any key type)
//   userDataStream.subscribe            (after session.logon)
// Params are emitted in alphabetical order because the signature payload must be sorted
// ("SIGNED request security"); values are strings for decimals and integers for
// timestamp/recvWindow, matching the docs examples. After session.logon apiKey/signature
// are omitted.
//
// REST fallback (rest-api.md): POST /api/v3/order, DELETE /api/v3/order,
// POST /api/v3/order/cancelReplace, PUT /api/v3/order/amend/keepPriority,
// DELETE /api/v3/openOrders, GET /api/v3/openOrders with
// every parameter in the query string and X-MBX-APIKEY in the headers.
//
// Request ids: "<kind><cl_ord_id>" with kind n/c/r/a (request_id.hpp). The WS API id is
// "INT / STRING / null", echoed back verbatim (websocket-api general-api-information), so a
// response maps back to the command with no lookup table.
#include "fastmm/core/fixed_string.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/net/url.hpp"
#include "fastmm/venues/binance/binance_auth.hpp"
#include "fastmm/venues/binance/binance_params.hpp"
#include "fastmm/venues/feed.hpp"
#include "fastmm/venues/order_commands.hpp"
#include "fastmm/venues/request_id.hpp"
#include "fastmm/venues/symbology.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace fastmm::venues::binance {

inline constexpr int kDefaultRecvWindowMs = 3000;  // plan 6.4 (docs default 5000, max 60000)
// PUT /api/v3/order/amend/keepPriority: "Weight: 4", "Unfilled Order Count: 0".
inline constexpr std::uint32_t kAmendWeight = 4;
// exchangeInfo's MAX_NUM_ORDER_AMENDS filter caps amendments per order (10 on the symbols that
// publish it); past it the venue answers -2038 "Filter failure: MAX_NUM_ORDER_AMENDS".
inline constexpr std::uint16_t kDefaultMaxOrderAmends = 10;

// What the encoder must remember about a working order to build a cancelReplace (the
// engine's OutReplaceMsg carries only ids/price/qty; Binance wants side/type/tif again), and
// its last requested price/quantity, which decide whether a replace can be an amend.
struct OrderShadow {
  Side side = Side::Buy;
  OrderType type = OrderType::Limit;
  TimeInForce tif = TimeInForce::Gtc;
  InstrumentId instrument{};
  Price price{};
  Qty qty{};
  std::uint16_t amends = 0;    // keepPriority amendments applied to this venue order so far
  std::uint64_t sent_seq = 0;  // SentWatermark send sequence of its New or Replace
};

// True when the replace is a pure quantity reduction at the order's price, the only amendment
// `order.amend.keepPriority` accepts. Anything else (a price change, a size-up, an unknown
// resting size) has to go through cancelReplace and loses the queue position.
[[nodiscard]] inline bool is_quantity_reduction(const OrderCommand& cmd,
                                                const OrderShadow& shadow) noexcept {
  return cmd.kind == OrderCommandKind::Replace && shadow.price == cmd.price &&
         shadow.qty.is_positive() && cmd.qty.is_positive() && cmd.qty < shadow.qty;
}

struct RestRequest {
  std::string_view method;
  std::string_view path;
  net::QueryBuilder<kMaxRequestBytes> query;  // signed; send as "<path>?<query>"
  std::uint32_t weight = 1;
  bool is_order = false;
};

// The target "<path>?<query>" of the signed request `rr`, made when the request is written
// (RestChannel): stamped with `now_ms()` then and signed again. One connection carries one request
// at a time, so a request queued behind others (a replay's queries, each a database read at the
// venue) can wait past recvWindow after it was encoded, and the venue refuses it (-1021). The query
// as encoded when it cannot be restamped.
template <class Clock>
[[nodiscard]] std::function<std::string()> signed_rest_target(const Signer& signer,
                                                              const RestRequest& rr,
                                                              Clock now_ms) {
  return [&signer,
          now_ms = std::move(now_ms),
          path = std::string(rr.path),
          query = std::string(rr.query.view())] {
    net::QueryBuilder<kMaxRequestBytes> fresh;
    std::string target = path;
    target += '?';
    target += restamp_signed_query(signer, query, now_ms(), fresh) ? fresh.view()
                                                                   : std::string_view(query);
    return target;
  };
}

class BinanceOrderEncoder {
 public:
  BinanceOrderEncoder(const Signer& signer,
                      const SymbolTable& symbols,
                      int recv_window_ms = kDefaultRecvWindowMs) noexcept
      : signer_(signer), symbols_(symbols), recv_window_ms_(recv_window_ms) {}

  // Ed25519 sessions: after session.logon apiKey/signature are omitted per request.
  void set_session_authenticated(bool v) noexcept { session_auth_ = v; }
  [[nodiscard]] bool session_authenticated() const noexcept { return session_auth_; }

  // ---- WebSocket API frames (bytes written; 0 = unsupported command / overflow) ----------
  // `amend_in_place`: encode a Replace as order.amend.keepPriority instead of
  // order.cancelReplace. Only valid when is_quantity_reduction(cmd, *shadow).
  std::size_t encode_ws(const OrderCommand& cmd,
                        const OrderShadow* shadow,  // required for Replace
                        std::int64_t timestamp_ms,
                        std::span<char> out,
                        bool amend_in_place = false) noexcept;
  std::size_t encode_ws_cancel_all(std::string_view symbol,
                                   std::string_view request_id,
                                   std::int64_t timestamp_ms,
                                   std::span<char> out) noexcept;
  std::size_t encode_ws_open_orders(std::string_view symbol,
                                    std::string_view request_id,
                                    std::int64_t timestamp_ms,
                                    std::span<char> out) noexcept;
  // account.status with omitZeroBalances=true (web-socket-api.md "Account information"). Weight 20.
  std::size_t encode_ws_account_status(std::string_view request_id,
                                       std::int64_t timestamp_ms,
                                       std::span<char> out) noexcept;
  std::size_t encode_ws_logon(std::string_view request_id,
                              std::int64_t timestamp_ms,
                              std::span<char> out);
  std::size_t encode_ws_user_stream_subscribe(std::string_view request_id,
                                              std::int64_t timestamp_ms,
                                              bool with_signature,
                                              std::span<char> out);
  static std::size_t encode_ws_ping(std::string_view request_id, std::span<char> out) noexcept;

  // ---- REST fallback -----------------------------------------------------------------------
  bool encode_rest(const OrderCommand& cmd,
                   const OrderShadow* shadow,
                   std::int64_t timestamp_ms,
                   RestRequest& out,
                   bool amend_in_place = false) noexcept;
  bool encode_rest_cancel_all(std::string_view symbol, std::int64_t timestamp_ms, RestRequest& out);
  bool encode_rest_open_orders(std::string_view symbol,
                               std::int64_t timestamp_ms,
                               RestRequest& out);
  // GET /api/v3/myTrades: the account's executions on `symbol`. `from_id` > 0 asks for trades from
  // that trade id on (what a connector that has seen one uses); otherwise `start_ms` and `end_ms`
  // (0: none) bound the window, which may span 24 hours at most. The two cannot be combined -
  // rest-api.md lists the legal parameter combinations - so from_id wins. Weight 20.
  bool encode_rest_my_trades(std::string_view symbol,
                             std::int64_t from_id,
                             std::int64_t start_ms,
                             std::int64_t end_ms,
                             int limit,
                             std::int64_t timestamp_ms,
                             RestRequest& out);

  // GET /api/v3/order?orderId=: one order of the account by the venue's id, which gives its
  // clientOrderId (rest-api.md "Query order"). Weight 4.
  bool encode_rest_query_order(std::string_view symbol,
                               std::int64_t order_id,
                               std::int64_t timestamp_ms,
                               RestRequest& out);

  // GET /api/v3/account?omitZeroBalances=true: the account's balances (rest-api.md "Account
  // information"). Weight 20.
  bool encode_rest_account(std::int64_t timestamp_ms, RestRequest& out);

  // GET /api/v3/account/commission: the account's fee rates on `symbol`. Weight 20.
  bool encode_rest_commission(std::string_view symbol, std::int64_t timestamp_ms, RestRequest& out);

  // GET /api/v3/rateLimit/order: the account's own order-count limits and counts (rest-api.md
  // "Query Unfilled Order Count"), which exchangeInfo does not show for an account whose limits
  // were raised. Weight 40.
  bool encode_rest_order_rate_limits(std::int64_t timestamp_ms, RestRequest& out);

  // Sorted parameter list for one request; builds both the signature payload and the JSON.
  // Public so the .cpp helpers can build lists; not part of the stable API.
  using ParamList = BinanceParams<20>;  // cancelReplace is the widest request

  [[nodiscard]] static std::string_view side_text(Side s) noexcept {
    return s == Side::Buy ? "BUY" : "SELL";
  }
  [[nodiscard]] static std::string_view type_text(OrderType t) noexcept {
    switch (t) {
      case OrderType::Limit:
        return "LIMIT";
      case OrderType::Market:
        return "MARKET";
      case OrderType::PostOnly:
        return "LIMIT_MAKER";  // rest-api.md: LIMIT_MAKER "is also known as a POST-ONLY order"
    }
    return "LIMIT";
  }
  [[nodiscard]] static std::string_view tif_text(TimeInForce t) noexcept {
    switch (t) {
      case TimeInForce::Gtc:
      case TimeInForce::Day:
        return "GTC";
      case TimeInForce::Ioc:
        return "IOC";
      case TimeInForce::Fok:
        return "FOK";
    }
    return "GTC";
  }

 private:
  std::size_t finish_ws(ParamList& params,
                        std::string_view method,
                        std::string_view request_id,
                        std::span<char> out);
  bool finish_rest(ParamList& params, RestRequest& out);

  const Signer& signer_;
  const SymbolTable& symbols_;
  int recv_window_ms_;
  bool session_auth_ = false;
};

// ---- WebSocket API response ---------------------------------------------------------------

// One ORDERS entry of rateLimits[]: the account's limit on that window and its count.
struct OrderWindowInfo {
  std::int64_t window_s = 0;
  std::int64_t limit = -1;
  std::int64_t count = -1;
};

struct RateLimitInfo {
  static constexpr std::size_t kMaxOrderWindows = 4;
  std::int64_t used_weight = -1;  // REQUEST_WEIGHT count (first entry)
  std::int64_t weight_limit = -1;
  std::int64_t order_count = -1;  // ORDERS count (shortest interval entry)
  std::int64_t order_limit = -1;
  // Every ORDERS entry, in the order listed (10 s and 1 day on Spot).
  std::array<OrderWindowInfo, kMaxOrderWindows> orders{};
  std::size_t order_windows = 0;
};

struct WsApiResponse {
  std::string_view id;
  int status = 0;
  bool is_error = false;
  int code = 0;
  std::string_view msg;
  std::int64_t retry_after_ms = 0;  // error.data.retryAfter (epoch ms) when present
  int new_order_code = 0;           // error.data.newOrderResponse.code (cancelReplace)
  std::string_view new_order_msg;
  // result (order.place / order.cancel / cancelReplace.newOrderResponse)
  std::string_view symbol;
  std::string_view client_order_id;
  std::string_view orig_client_order_id;
  std::int64_t order_id = 0;
  std::string_view order_status;
  std::string_view executed_qty;
  // transactTime (USDⓈ-M: updateTime; Unix ms, 0: absent): the venue's time of the placement or
  // cancel, the T its execution report carries. Stamped on the ack the response produces.
  std::int64_t transact_time_ms = 0;
  // order.amend.keepPriority: the fields above come from result.amendedOrder.
  bool amended = false;
  // cancelReplace
  std::string_view cancel_result;
  std::string_view new_order_result;
  std::string_view cancel_client_order_id;
  std::int64_t cancel_order_id = 0;
  std::string_view cancel_executed_qty;
  std::int64_t cancel_transact_time_ms = 0;
  // session / user stream
  std::int64_t subscription_id = -1;
  bool result_is_array = false;  // openOrders.status / cancelAll
  RateLimitInfo rate;
};

// One execution as returned by GET /api/v3/myTrades (or USDⓈ-M GET /fapi/v1/userTrades, where
// `is_buyer` comes from `buyer`). Binance Spot identifies a trade by `id`,
// unique per symbol, and names the order only by `orderId`: there is no clientOrderId, so a
// connector maps it back through the order ids its own acks carried. `side` is not reported either
// - `isBuyer` carries it.
struct MyTradeRecord {
  std::string_view symbol;
  std::int64_t id = 0;
  std::int64_t order_id = 0;
  std::string_view price;
  std::string_view qty;
  std::string_view commission;
  std::string_view commission_asset;
  std::int64_t time_ms = 0;
  bool is_buyer = false;
  bool is_maker = false;
};

// A MyTradeRecord that owns its text: the execution replay keeps rows past the reply they came in
// (while it asks for the order a row names, ReplayScheduler's lookups).
struct MyTradeRow {
  std::int64_t id = 0;
  std::int64_t order_id = 0;
  std::string price;
  std::string qty;
  std::string commission;
  std::string commission_asset;
  std::int64_t time_ms = 0;
  bool is_buyer = false;
  bool is_maker = false;

  static MyTradeRow of(const MyTradeRecord& t) {
    return MyTradeRow{t.id,
                      t.order_id,
                      std::string(t.price),
                      std::string(t.qty),
                      std::string(t.commission),
                      std::string(t.commission_asset),
                      t.time_ms,
                      t.is_buyer,
                      t.is_maker};
  }
  // Views into this row (symbol empty: the stream names it).
  [[nodiscard]] MyTradeRecord view() const noexcept {
    MyTradeRecord t;
    t.id = id;
    t.order_id = order_id;
    t.price = price;
    t.qty = qty;
    t.commission = commission;
    t.commission_asset = commission_asset;
    t.time_ms = time_ms;
    t.is_buyer = is_buyer;
    t.is_maker = is_maker;
    return t;
  }
};

// One open order as returned by openOrders.status / GET /api/v3/openOrders.
struct OpenOrderRecord {
  std::string_view symbol;
  std::int64_t order_id = 0;
  std::string_view client_order_id;
  std::string_view price;
  std::string_view orig_qty;
  std::string_view executed_qty;
  std::string_view status;
  std::string_view side;
  std::string_view type;
  std::string_view tif;
};

// One order of the array DELETE /api/v3/openOrders answers with (Spot cancel-all). The order's own
// id is origClientOrderId; clientOrderId is the cancel request's. An order list (OCO) row has no
// origClientOrderId at the top and is skipped.
struct CancelledOrderRecord {
  std::string_view symbol;
  std::int64_t order_id = 0;
  std::string_view orig_client_order_id;
  std::string_view executed_qty;
  std::int64_t transact_time_ms = 0;
};

class BinanceWsApiDecoder {
 public:
  explicit BinanceWsApiDecoder(std::size_t capacity = 1U << 20);
  ~BinanceWsApiDecoder();
  BinanceWsApiDecoder(const BinanceWsApiDecoder&) = delete;
  BinanceWsApiDecoder& operator=(const BinanceWsApiDecoder&) = delete;

  // Ignored when the frame is not a response (no "id"/"status"). Views point into `json`.
  ParseStatus decode(std::string_view json, WsApiResponse& out) noexcept;
  // Iterates result[] of an openOrders.status response (or a bare REST array when
  // `rest_array` is true). Control path: std::function is fine.
  ParseStatus decode_open_orders(std::string_view json,
                                 bool rest_array,
                                 const std::function<void(const OpenOrderRecord&)>& fn) noexcept;
  // Iterates the array DELETE /api/v3/openOrders returns: the orders the cancel-all took out.
  // Views point into `json`, which must carry simdjson's padding.
  ParseStatus decode_cancel_all(
      std::string_view json, const std::function<void(const CancelledOrderRecord&)>& fn) noexcept;
  // Iterates the bare array GET /api/v3/myTrades returns, oldest trade id first. Views point
  // into `json`.
  ParseStatus decode_my_trades(std::string_view json,
                               const std::function<void(const MyTradeRecord&)>& fn) noexcept;
  // The order object GET /api/v3/order (Spot) and GET /fapi/v1/order (USDⓈ-M) return: its orderId
  // and clientOrderId (a view into `json`).
  ParseStatus decode_order_ids(std::string_view json,
                               std::int64_t& order_id,
                               std::string_view& client_order_id) noexcept;
  // The same for GET /fapi/v1/userTrades (Binance USDⓈ-M): `buyer`/`maker` instead of
  // `isBuyer`/`isMaker`, otherwise the fields MyTradeRecord keeps are the same.
  ParseStatus decode_user_trades(std::string_view json,
                                 const std::function<void(const MyTradeRecord&)>& fn) noexcept;

 private:
  ParseStatus decode_trades(std::string_view json,
                            bool futures,
                            const std::function<void(const MyTradeRecord&)>& fn) noexcept;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace fastmm::venues::binance
