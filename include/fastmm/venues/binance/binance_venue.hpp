#pragma once
// BinanceVenue: the Binance Spot (testnet / Binance-compatible simulator) connector (6.4).
//
// Channels on one reactor thread:
//   md    wss://<stream>/stream?streams=...          combined market-data stream (BinanceMdFeed);
//         md_format = "sbe": wss://<stream-sbe>/stream?streams=... binary SBE frames, the API
//         key (Ed25519) in the X-MBX-APIKEY upgrade header
//   user  wss://<ws-api>/ws-api/v3                   user data stream via the WebSocket API
//         (userDataStream.subscribe.signature for HMAC keys, session.logon +
//         userDataStream.subscribe for Ed25519 keys), or the legacy listenKey stream
//         wss://<stream>/ws/<listenKey> for the local simulator (user_stream = "listen_key").
//         Binance testnet answers POST /api/v3/userDataStream with HTTP 410 since the
//         listenKey removal (CHANGELOG 2025-04-07 / 2025-08-12), observed 2026-09-13.
//   order wss://<ws-api>/ws-api/v3                   order.place / order.cancel /
//         order.cancelReplace / openOrders.cancelAll / openOrders.status, REST fallback
//   rest  https://<rest>                             exchangeInfo, depth snapshots, time,
//         openOrders, account, listenKey keepalive (RestChannel on the reactor)
//
// Balances: after every open-order snapshot, account.status on the order connection (else GET
// /api/v3/account), omitZeroBalances=true, is the balance snapshot (ReconcileDriver's balance
// leg); the user stream's outboundAccountPosition updates it (BinanceUserParser).
// cancel_all() uses an independent BlockingHttp connection so the kill switch works even if
// the reactor thread is wedged (6.7).
//
// Rate limits: REQUEST_WEIGHT / ORDERS buckets from exchangeInfo.rateLimits, the ORDERS ones
// resized to the account's own limits (GET /api/v3/rateLimit/order when the private session
// starts and the order channel comes back, and the limits every WS API reply names); WS API
// responses carry `rateLimits[]` and REST responses X-MBX-USED-WEIGHT-1M /
// X-MBX-ORDER-COUNT-10S; 429 -> Retry-After cooldown, longer for one soon after another; 418 ->
// REST hard stop. The start's snapshots, history queries and order lookups, one per symbol, take
// the rate limiter's bulk share of the weight (RateLimiter::kBulkShare) and wait for the rest.
//
// Trading rules (venues/instrument_rules.hpp): GET /api/v3/exchangeInfo for the session's symbols
// again every rules_refresh_s, and after the venue refused an order or a cancel for a filter
// (-1013 LOT_SIZE, PRICE_FILTER, NOTIONAL; -1111) or for the symbol's status ("Market is closed"),
// at most once in RulesWatch::kRefusalGapNs. The period counts from the start-up read. A batch
// refused with -1121 (a symbol no longer listed) is read again one symbol at a time; the symbols
// refused alone are closed and left out of the batch.
// A symbol whose status is not TRADING is halted (BREAK, HALT, AUCTION_MATCH, PRE_TRADING,
// POST_TRADING) or closed (END_OF_DAY); the kill switch's cancel-all skips it.
//
// Market data on demand ([engine] md_on_demand, venues/md_demand.hpp): ControlCommand::MdDemand on
// the outbound ring releases an instrument (UNSUBSCRIBE of its streams on the open market-data
// connection and on every md copy, its book reported gone) or asks for it again (SUBSCRIBE, and
// the book sync starts over with a snapshot). The connections stay up.
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/containers/open_hash_map.hpp"
#include "fastmm/core/containers/recent_map.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/seqlock.hpp"
#include "fastmm/net/connection.hpp"
#include "fastmm/venues/binance/binance_auth.hpp"
#include "fastmm/venues/binance/binance_error_map.hpp"
#include "fastmm/venues/binance/binance_md_feed.hpp"
#include "fastmm/venues/binance/binance_order_encoder.hpp"
#include "fastmm/venues/binance/binance_rest_decoder.hpp"
#include "fastmm/venues/binance/binance_transfer.hpp"
#include "fastmm/venues/binance/binance_user_parser.hpp"
#include "fastmm/venues/connection_slot.hpp"
#include "fastmm/venues/discovery.hpp"
#include "fastmm/venues/execution_audit.hpp"
#include "fastmm/venues/instrument_rules.hpp"
#include "fastmm/venues/order_commands.hpp"
#include "fastmm/venues/rate_limiter.hpp"
#include "fastmm/venues/raw_recorder.hpp"
#include "fastmm/venues/reconcile_driver.hpp"
#include "fastmm/venues/replay_scheduler.hpp"
#include "fastmm/venues/rest_channel.hpp"
#include "fastmm/venues/venue.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fastmm::venues::binance {

enum class UserStreamMode : std::uint8_t {
  Auto = 0,       // WsApi when credentials are usable, None otherwise
  WsApi = 1,      // userDataStream.subscribe(.signature) on a WS API connection
  ListenKey = 2,  // POST /api/v3/userDataStream + /ws/<listenKey> (simulator)
  None = 3,       // dry-run
};

struct BinanceVenueConfig {
  std::string name = "binance";
  std::string ws_url;      // stream base: wss://stream.testnet.binance.vision[/stream]
  std::string ws_api_url;  // wss://ws-api.testnet.binance.vision/ws-api/v3
  MdFormat md_format = MdFormat::Json;
  std::string sbe_ws_url;  // SBE stream base (md_format = sbe); derived from ws_url when empty
  std::string rest_url;    // https://testnet.binance.vision
  Credentials credentials;
  int recv_window_ms = kDefaultRecvWindowMs;
  bool insecure_tls = false;
  std::string ca_file;
  // [venues.<name>] source_ip / source_interface: every connection goes out from it.
  net::SourceAddress source;
  // [venues.<name>] endpoint_select: nullopt follows [engine] endpoint_select.
  std::optional<bool> select_endpoint;
  UserStreamMode user_stream = UserStreamMode::Auto;
  bool dry_run = false;  // public market data only: no user/order channels
  // A pool member ([venues.<x>] pool_of): the venue whose instruments this account trades. The
  // connector runs its order, user and REST sessions only, opens no market-data stream, looks
  // symbols up on that venue's id and stamps its own id on every event. Invalid: a venue of its
  // own.
  VenueId pool_of{};
  // One of a pool's accounts: the IP's request weight is counted with the others' (share_ip).
  bool share_ip_weight = false;
  bool ws_order_api = true;  // false: REST order entry only
  bool emit_ack_from_response = true;
  bool position_from_balance = false;  // forward outboundAccountPosition as PositionUpdate
  bool fetch_fees = false;             // account_fees(): GET /api/v3/account/commission per symbol
  bool cancel_on_order_channel_loss = true;
  bool allow_offline_reference_data = false;  // keep config tick/lot if exchangeInfo fails
  // exchangeInfo read again this often while running (rules_refresh_s); 0: only after a refusal.
  std::int64_t rules_refresh_ns = RulesWatch::kDefaultPeriodNs;
  bool supports_replace = true;  // cancelReplace
  // PUT /api/v3/order/amend/keepPriority for a replace that only reduces the quantity at the
  // same price: the order keeps its id and its place in the queue. Everything else, and this
  // set to false, uses order.cancelReplace, which starts again at the back of the queue.
  bool amend_keep_priority = true;
  // Amendments allowed on one order before falling back to cancelReplace; the venue's own
  // MAX_NUM_ORDER_AMENDS filter is 10 where it is published.
  std::uint16_t max_order_amends = kDefaultMaxOrderAmends;
  // GET /api/v3/depth limit. 0: by the subscribed symbols (auto_depth_limit): 1000 (weight 50) up
  // to kDeepBookSymbols of them, else 100 (weight 5), since every book is snapshotted at start.
  int depth_limit = 0;
  std::uint32_t stale_ms = 2000;
  std::uint32_t dead_ms = 10'000;
  std::uint64_t max_lifetime_ms = 23ULL * 3600 * 1000;  // roll over before the 24 h cut
  double rate_threshold = 0.9;
  // The share of the order-count limits (10 s, 1 d) the limiter fills (order_rate_threshold).
  double order_rate_threshold = 0.9;
  std::int64_t min_snapshot_interval_ns = BinanceDepthSync::kDefaultMinInterval;
  std::string record_raw_dir;
  std::uint32_t http_timeout_ms = 5000;
  net::BackoffConfig backoff{};
  // Internal transfers between the pool's accounts (Venue::transfer, binance_transfer.hpp): the
  // master key, this account's sub-account email. Without a key the connector has none.
  TransferSettings transfer;
};

// The depth a session of `symbols` snapshots with when depth_limit is 0 (BinanceVenueConfig).
inline constexpr std::size_t kDeepBookSymbols = 10;
[[nodiscard]] inline int auto_depth_limit(std::size_t symbols) noexcept {
  return symbols <= kDeepBookSymbols ? 1000 : 100;
}

class BinanceVenue final : public Venue, private ReconcileHooks {
 public:
  BinanceVenue(VenueId id, BinanceVenueConfig cfg);
  ~BinanceVenue() override;

  // ---- Venue ---------------------------------------------------------------------------------
  [[nodiscard]] VenueId id() const noexcept override { return id_; }
  [[nodiscard]] std::string_view name() const noexcept override { return cfg_.name; }
  [[nodiscard]] VenueCaps caps() const noexcept override;
  Result<void, std::string> load_reference_data(InstrumentTable& instruments) override;
  bool refresh_rules() override;
  void set_universe(std::vector<UniverseRule> rules) override;
  Result<std::vector<VenueFee>, std::string> account_fees(
      const InstrumentTable& instruments) override;
  void attach(const SymbolTable& symbols,
              const InstrumentTable& instruments,
              EventSink& md_sink,
              EventSink& order_sink,
              MsgRing* outbound) override;
  void connect(net::Reactor& reactor) override;
  void disconnect() override;
  bool defer_private() override;
  void enable_private() override;
  void subscribe(std::span<const InstrumentId> instruments) override;
  std::unique_ptr<MdCopy> make_md_copy(EventSink& sink, UpdateFilter& filter) override;
  void on_timer(std::int64_t now_ns) override;
  void resync_books() override;
  void on_wake() override;
  void send_now(std::span<const EventHeader* const> batch) override;
  void request_open_orders() override;
  bool request_executions(std::int64_t since_venue_ms = 0) override;
  // Orders the connector still keeps a shadow for (tests: a lost terminal event leaks one).
  [[nodiscard]] std::size_t shadow_count() const noexcept { return shadows_.size(); }
  void resume_executions(std::int64_t since_venue_ms,
                         const std::vector<std::string>& known) override;
  void resume_trade_ids(
      const std::vector<std::pair<InstrumentId, std::int64_t>>& next_ids) override;
  void resume_known_trade_ids(
      const std::vector<std::pair<InstrumentId, std::vector<std::int64_t>>>& known) override;
  bool audit_executions(std::int64_t start_ms,
                        std::int64_t end_ms,
                        std::function<void(bool, std::vector<AuditFill>)> done) override;
  [[nodiscard]] bool can_audit_executions() const noexcept override { return true; }
  bool cancel_all() override;
  [[nodiscard]] VenueStatus status() const noexcept override;
  TransferResult transfer(const TransferRequest& req) override;
  TransferResult transfer_status(const TransferRequest& req) override;
  [[nodiscard]] std::string transfer_account() const override { return cfg_.transfer.email; }
  void request_balances() override { reconcile_.request_balances(); }

  // ---- introspection (tests / stats) --------------------------------------------------------
  [[nodiscard]] const BinanceMdFeed* md_feed() const noexcept { return md_feed_.get(); }
  [[nodiscard]] const RateLimiter& rate_limiter() const noexcept { return rate_; }
  [[nodiscard]] std::int64_t clock_offset_ms() const noexcept { return clock_offset_ms_; }
  [[nodiscard]] const BinanceVenueConfig& config() const noexcept { return cfg_; }
  [[nodiscard]] bool fatal() const noexcept { return fatal_; }
  // Replaces sent as order.amend.keepPriority rather than order.cancelReplace.
  [[nodiscard]] std::uint64_t amends_sent() const noexcept { return amends_sent_; }
  // The trading rules as the connector last read them (refresh_rules).
  [[nodiscard]] const RulesWatch& rules() const noexcept { return rules_; }
  [[nodiscard]] const Discovery& discovery() const noexcept { return discovery_; }
  // Venue time in ms (local wall clock + measured offset).
  [[nodiscard]] std::int64_t venue_time_ms() const noexcept;

 private:
  enum class Channel : std::uint8_t { Md = 0, User = 1, Order = 2 };

  struct MdHandler {
    BinanceVenue* v;
    void on_state(net::ConnState s) { v->on_md_state(s); }
    void on_text(std::string_view t, std::int64_t ts) { v->on_md_text(t, ts); }
    void on_binary(std::span<const std::byte> b, std::int64_t ts) { v->on_md_binary(b, ts); }
    void on_connected_send_subscriptions() { v->on_md_open(); }
  };
  struct UserHandler {
    BinanceVenue* v;
    void on_state(net::ConnState s) { v->on_user_state(s); }
    void on_text(std::string_view t, std::int64_t ts) { v->on_user_text(t, ts); }
    void on_binary(std::span<const std::byte>, std::int64_t) {}
    void on_connected_send_subscriptions() { v->on_user_open(); }
  };
  struct OrderHandler {
    BinanceVenue* v;
    void on_state(net::ConnState s) { v->on_order_state(s); }
    void on_text(std::string_view t, std::int64_t ts) { v->on_order_text(t, ts); }
    void on_binary(std::span<const std::byte>, std::int64_t) {}
    void on_connected_send_subscriptions() { v->on_order_open(); }
  };
  friend struct MdHandler;
  friend struct UserHandler;
  friend struct OrderHandler;

  // channel callbacks (reactor thread)
  void on_md_state(net::ConnState s);
  void on_md_text(std::string_view t, std::int64_t ts);
  void on_md_binary(std::span<const std::byte> b, std::int64_t ts);
  void note_md_status(ParseStatus st, std::int64_t ts);
  void on_md_open();
  void on_user_state(net::ConnState s);
  void on_user_text(std::string_view t, std::int64_t ts);
  void on_user_open();
  void on_order_state(net::ConnState s);
  void on_order_text(std::string_view t, std::int64_t ts);
  void on_order_open();

  // helpers
  void open_md();
  // connect()'s work: REST, the clock, market data, and with `with_private` connect_private().
  void open_channels(bool with_private);
  // The account's side: the open-order sweep, the execution replay, order entry, the user stream.
  void connect_private();
  void open_user();
  void open_order();
  void open_rest();
  void emit_connection_state(Channel ch,
                             ConnState state,
                             std::int32_t reason = 0,
                             std::uint8_t flags = 0);
  // ControlCommand::MdDemand: what of `id`'s market data the engine needs.
  void on_md_demand(InstrumentId id, MdLevel level);
  // fastmm-ctl universe add (ControlCommand::ListInstrument): reads the symbol's rules and hands
  // the instrument to the engine, which lists it (InstrumentListed) and asks for its data.
  void on_list_request(const ControlInstrumentMsg& m);
  void on_list_reply(const net::HttpResponse& r, const Symbol& symbol, std::uint64_t tier);
  void on_instrument_listed(InstrumentId id);
  // [[universe]]: the venue's whole list (GET /api/v3/exchangeInfo), the matching symbols offered.
  void discover();
  void on_discovery_reply(const net::HttpResponse& r);
  // The next SUBSCRIBE / UNSUBSCRIBE frame the market-data connection owes the demand, if due.
  void follow_md_demand();
  void drain_outbound();
  // Encodes and writes the orders `ring` holds (the outbound MsgRing or an OutboundBatch).
  template <class Ring>
  void write_orders(Ring& ring);
  void send_command(const OrderCommand& cmd);
  void send_command_rest(const OrderCommand& cmd, const OrderShadow* shadow, bool amend_in_place);
  // uncork() failed: the batch never left, so its orders are rejected (see BatchedOrders).
  void fail_batch();
  void handle_ws_api_response(const WsApiResponse& r, std::string_view raw);
  void handle_order_response(RequestKind kind, ClientOrderId id, const WsApiResponse& r);
  void handle_rest_order_response(const OrderCommand& cmd,
                                  const net::HttpResponse& r,
                                  bool amend_in_place);
  // Sends ControlCommand::TripVenueKill to the engine, once per session.
  void trip_venue_kill(KillReason reason);
  // Re-sends session.logon on `ch` after a transient failure (kLogonRetryNs).
  void schedule_logon_retry(Channel ch);
  void apply_action(VenueAction action,
                    int code,
                    std::string_view msg,
                    std::int64_t retry_after_ms);
  // The exchangeInfo reply of a refresh_rules() read: of the batch, or with `probed` valid, of the
  // one-symbol read of that instrument.
  void on_rules_reply(const net::HttpResponse& r, InstrumentId probed);
  // The rules `info` gives each instrument it is asked for (`only` valid: that one alone).
  void apply_rules(const ExchangeInfo& info, InstrumentId only);
  // The batch target again, without the delisted instruments; empty when none is left.
  void build_rules_target();
  // A venue refusal for an instrument's rules or status asks for a read (RulesWatch::want).
  void note_refusal(RejectReason reason, int code) noexcept;
  void emit_reject(
      InstrumentId inst, ClientOrderId id, RejectReason reason, int code, std::string_view text);
  void emit_cancel_reject(
      InstrumentId inst, ClientOrderId id, RejectReason reason, int code, std::string_view text);
  // `venue_ms`: the response's transactTime (0: none), stamped on the event.
  void emit_ack(InstrumentId inst,
                ClientOrderId id,
                std::int64_t order_id,
                std::int64_t venue_ms,
                bool amended_in_place = false);
  void emit_cancel_ack(InstrumentId inst,
                       ClientOrderId id,
                       std::int64_t order_id,
                       std::string_view executed_qty,
                       std::int64_t venue_ms);
  void request_snapshot(InstrumentId id);
  void request_server_time();
  // GET /api/v3/rateLimit/order: the account's own order-count limits, which the order windows
  // take (adopt_order_limit). A failed query leaves the limits the windows have.
  void request_order_limits();
  // The account's limit on the order window of `window_ns`, from that query or a WS API reply's
  // rateLimits[]: the window is resized, and the change logged, when it differs.
  void adopt_order_limit(std::int64_t window_ns, std::int64_t limit);
  // The rate limiter's windows on the venue's clock (clock_offset_ms_), after each sync.
  void align_rate_windows() noexcept;
  void request_listen_key();
  void keepalive_listen_key();
  void cancel_all_async();
  void ban_rest(std::string_view msg, std::int64_t retry_after_ms);
  void end_ban();
  // An IP ban (ban_rest) is on: no REST request goes out.
  [[nodiscard]] bool rest_banned() const noexcept { return now_ns() < rest_ban_until_ns_; }
  void on_cancel_all_reply(InstrumentId id, const net::HttpResponse& r);
  // ReconcileHooks: openOrders.status on the order connection, else GET /api/v3/openOrders.
  bool fetch_snapshot(std::uint64_t generation) override;
  // ReconcileHooks: account.status on the order connection, else GET /api/v3/account.
  bool fetch_balances(std::uint64_t generation) override;
  // The account reply (either envelope) into the driver's balance rows.
  void on_account(std::uint64_t generation, std::string_view json);
  bool replay_executions() override;
  void shadow_ids(std::vector<SentShadow>& out) override;
  void drop_shadow(ClientOrderId id) override;
  // Decodes the whole reply into the driver's rows before anything reaches the engine.
  void on_open_orders(std::uint64_t generation, std::string_view json, bool rest_array);
  // Execution replay (ReplayScheduler): GET /api/v3/myTrades for one subscribed instrument, and a
  // row of it forwarded as a replayed fill.
  [[nodiscard]] bool exec_ready() const noexcept;
  // `audit`: the fill audit's query (audit_), not the replay's.
  bool query_executions(const ReplayQuery& q, bool audit = false);
  // A myTrades row as an execution of the fill audit.
  bool audit_row(std::size_t stream, const MyTradeRow& t, AuditFill& out) const;
  bool emit_execution(std::size_t stream, const MyTradeRow& t);
  // GET /api/v3/order?orderId= for a replayed execution whose order order_ids_ does not name.
  bool lookup_order(const ReplayLookup& l);
  // A history or lookup query the venue refused: 429 and 418 by their status, else by the body.
  // `then`: what follows the failure, for the log: a query is asked again, an order lookup leaves
  // its fill naming no order yet.
  void replay_query_failed(std::string_view what,
                           const net::HttpResponse& r,
                           std::string_view then = "asked again");
  void publish_status() noexcept;
  // An order the shadow table had no room for goes back as OrderTableFull.
  void refuse_untracked(const OrderCommand& cmd);
  void note_rate_headers(const net::HttpResponse& r);
  [[nodiscard]] std::int64_t now_ns() const noexcept { return net::Reactor::now_ns(); }
  static void snapshot_requester(void* ctx, InstrumentId id) noexcept {
    static_cast<BinanceVenue*>(ctx)->request_snapshot(id);
  }
  [[nodiscard]] InstrumentId instrument_of(std::string_view symbol) const noexcept;
  [[nodiscard]] std::string api_headers() const;
  // A signed request's target, stamped and signed when it is written (binance::signed_rest_target).
  [[nodiscard]] std::function<std::string()> signed_target(const RestRequest& rr) const {
    return binance::signed_rest_target(signer_, rr, [this] { return venue_time_ms(); });
  }
  // A replay's query goes out only while the REST connection holds fewer requests than this: the
  // rest wait for a reply or a housekeeping tick, not in the connection's queue, where an order
  // or a snapshot sent meanwhile would wait behind them all.
  static constexpr std::size_t kReplayQueueDepth = 4;
  void note_execution(InstrumentId id) noexcept;
  // executions_ on stream `stream` at or after venue time `since_ms` (Hooks::active).
  [[nodiscard]] bool executed_since(std::size_t stream, std::int64_t since_ms) const noexcept;
  [[nodiscard]] bool replay_room() const noexcept {
    return rest_ == nullptr || rest_->queued() < kReplayQueueDepth;
  }
  net::ConnectionConfig ws_config(const std::string& url, bool manual_subscribe) const;
  // A pool member: no market data, the primary's instruments (cfg_.pool_of).
  [[nodiscard]] bool pool_member() const noexcept { return cfg_.pool_of.valid(); }

  VenueId id_;
  BinanceVenueConfig cfg_;
  // The venue the instruments and symbols belong to: id_, or the pool's primary.
  VenueId md_venue_;
  Signer signer_;
  const SymbolTable* symbols_ = nullptr;
  const InstrumentTable* instruments_ = nullptr;
  EventSink* md_sink_ = nullptr;
  EventSink* order_sink_ = nullptr;
  MsgRing* outbound_ = nullptr;
  net::Reactor* reactor_ = nullptr;

  std::unique_ptr<BinanceMdFeed> md_feed_;
  std::uint32_t md_copies_ = 0;  // made by make_md_copy, for their names
  std::unique_ptr<BinanceUserParser> user_parser_;
  std::unique_ptr<BinanceOrderEncoder> encoder_;
  std::unique_ptr<BinanceWsApiDecoder> ws_api_decoder_;
  std::unique_ptr<RestChannel> rest_;
  MdHandler md_handler_{this};
  UserHandler user_handler_{this};
  OrderHandler order_handler_{this};
  ConnectionSlot<MdHandler> md_conn_;
  StreamSubscriptions md_subs_;  // md_conn_'s streams per instrument (market data on demand)
  std::string md_frame_;
  ConnectionSlot<UserHandler> user_conn_;
  ConnectionSlot<OrderHandler> order_conn_;
  RateLimiter rate_;
  OpenHashMap<ClientOrderId, OrderShadow, kShadowSlots> shadows_;
  ShadowOverflow shadow_overflow_;
  alignas(64) std::byte scratch_[kDecoderScratchBytes];
  char request_buf_[kMaxRequestBytes];
  RawRecorder raw_md_;
  RawRecorder raw_user_;
  RawRecorder raw_order_;

  std::vector<InstrumentId> subscribed_;
  // The instruments' rules as last read, and the exchangeInfo target that reads them again (the
  // one load_reference_data() used).
  RulesWatch rules_;
  std::string rules_target_;
  // After -1121 on the batched read, the instruments still to read one by one (the last first),
  // and those the venue no longer lists: closed, and left out of the batch from then on.
  std::vector<InstrumentId> rules_probe_;
  FixedArray<bool> delisted_{max_instruments()};
  // [[universe]]: the rules, and whether the venue took symbolStatus=TRADING on the whole-list read
  // (a venue that refuses it is read without).
  Discovery discovery_;
  bool discovery_status_filter_ = true;

  int depth_limit_ = 1000;  // the snapshot depth in use (cfg_.depth_limit or auto_depth_limit)
  // Venue order id -> the client order id this session gave it, so an execution the trade history
  // reports (which names only orderId) reaches the order it belongs to. A restarted process starts
  // empty: the execution replay asks the venue for an order it names that is not here
  // (lookup_order) and keeps the answer here.
  RecentMap<std::uint64_t, ClientOrderId, 8192> order_ids_;
  // Execution replay, one stream per subscribed_ instrument: from the trade id after the last one
  // forwarded (fromId), else from the time watermark.
  ReplayScheduler<MyTradeRow> exec_replay_;
  // The fill audit's read of myTrades (audit_executions), apart from the replay.
  ExecutionAudit<MyTradeRow> audit_;
  // Signs of an execution per instrument (note_execution): a fill reported or replayed, a cancel
  // that found the order traded or gone, an order whose fate the venue did not say. The replay
  // reads these instruments' myTrades and the others once in kMyTradesFullReadNs; the fill audit
  // reads these alone. Orders sent are no sign: a market maker sends them on every symbol, and the
  // replays of five accounts on one IP, each reading 85 symbols at every reconciliation, spent
  // the IP's bulk weight and held the rest for minutes.
  OrderActivity executions_;
  // The first trade id per instrument an earlier session left off at (resume_trade_ids): handed
  // to exec_replay_ at connect(), once subscribed_ gives the instruments their streams.
  std::vector<std::pair<InstrumentId, std::int64_t>> resume_from_ids_;
  // The trade ids at or after those starts that are booked already (resume_known_trade_ids).
  std::vector<std::pair<InstrumentId, std::vector<std::int64_t>>> resume_known_ids_;
  std::string listen_key_;
  std::int64_t listen_key_refresh_ns_ = 0;
  std::atomic<std::int64_t> clock_offset_ms_{0};  // read by cancel_all() from any thread
  std::int64_t clock_sync_ns_ = 0;
  std::int64_t time_request_sent_ns_ = 0;
  bool time_request_pending_ = false;
  bool order_limits_pending_ = false;
  bool clock_resync_wanted_ = false;
  bool session_logged_on_ = false;
  bool user_subscribed_ = false;
  bool fatal_ = false;
  bool venue_kill_sent_ = false;  // TripVenueKill emitted
  bool connected_ = false;
  bool private_deferred_ = false;       // defer_private() until enable_private()
  std::int64_t rest_ban_until_ns_ = 0;  // reactor clock; ban_rest
  bool cancel_all_after_ban_ = false;   // cancel_all_async() asked for during a ban
  bool ban_to_end_ = false;             // a ban began; end_ban() has not run since
  ConnState md_state_ = ConnState::Disconnected;
  ConnState user_state_ = ConnState::Disconnected;
  ConnState order_state_ = ConnState::Disconnected;
  bool order_was_live_ = false;
  bool user_was_live_ = false;
  SentWatermark sent_;
  std::uint64_t amends_sent_ = 0;
  BatchedOrders batch_;  // orders written into the corked order connection
  ReconcileDriver reconcile_{*this, sent_};
  // The generation of the openOrders.status request on the order connection (0: none).
  std::uint64_t oo_ws_generation_ = 0;
  // The generation of the account.status request on the order connection (0: none).
  std::uint64_t bal_ws_generation_ = 0;
  net::TimerId housekeeping_timer_ = net::kInvalidTimer;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);

  WireLatencyRecorder wire_;  // reactor thread; summarized into stats_ by publish_status()
  VenueStatus stats_{};
  Seqlocked<VenueStatus> published_{};
};

// Builds a BinanceVenueConfig from a config section (fastmm::VenueSection); shared by the
// live app and the tests. `extra` keys: user_stream, key_type, private_key_file,
// private_key_env, md_format ("json"|"sbe"), sbe_ws_url,
// depth_limit, position_from_balance, stale_ms, dead_ms, order_api ("ws"|"rest"),
// allow_offline_reference_data, cancel_on_order_channel_loss.
struct VenueSectionView {
  std::string name;
  std::string ws_url;
  std::string ws_api_url;
  std::string rest_url;
  std::string api_key;
  std::string api_secret;
  bool supports_replace = true;
  bool insecure_tls = false;
  std::string ca_file;
  int recv_window_ms = 3000;
  const std::map<std::string, std::string>* extra = nullptr;
};
BinanceVenueConfig make_binance_config(const VenueSectionView& section, bool dry_run);

// SBE stream base for a JSON stream base: stream.<x> -> stream-sbe.<x>, demo-stream.<x> ->
// demo-stream-sbe.<x> (scheme, port and path kept). Empty when the host follows neither pattern.
std::string derive_sbe_ws_url(std::string_view ws_url);

// Ed25519 private key PEM from `path` or the environment variable `env` (env wins). Throws
// std::invalid_argument when it is not a PKCS#8 Ed25519 private key, unless `dry_run` (then logs);
// the message says which `keys` should have named one.
std::string load_ed25519_pem(
    const std::string& venue,
    const std::string& path,
    const std::string& env,
    bool dry_run,
    std::string_view keys = "key_type = ed25519 needs private_key_file or private_key_env");

}  // namespace fastmm::venues::binance
