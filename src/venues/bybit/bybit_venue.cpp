#include "fastmm/venues/bybit/bybit_venue.hpp"

#include "fastmm/venues/blocking_control.hpp"
#include "fastmm/venues/blocking_http.hpp"
#include "fastmm/venues/bybit/bybit_rest_decoder.hpp"
#include "fastmm/venues/connector_common.hpp"
#include "fastmm/venues/decimal.hpp"
#include "fastmm/venues/order_events.hpp"
#include "fastmm/venues/padded_json.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace fastmm::venues::bybit {

namespace {

constexpr std::int64_t kNsPerMs = 1'000'000;
constexpr std::int64_t kHousekeepingNs = 1'000'000'000;
constexpr std::int64_t kClockResyncNs = 30LL * 60 * 1'000'000'000;
constexpr std::int64_t kDefaultCooldownNs = 10'000'000'000;
// 50 open orders per page; more than this many pages is a runaway, not a book we can reconcile.
constexpr std::size_t kMaxReconcilePages = 40;
// GET /v5/execution/list: "endTime - startTime <= 7 days", "limit [1, 100]", and two years of
// history (https://bybit-exchange.github.io/docs/v5/order/execution).
constexpr std::int64_t kExecWindowMs = 7LL * 24 * 3600 * 1000;
constexpr std::int64_t kExecHistoryMs = 730LL * 24 * 3600 * 1000;
constexpr int kExecPageLimit = 100;
// A window that needs more pages than this is narrowed to end at its oldest row seen; a replay
// that needs more requests than the budget stops and reports itself incomplete.
constexpr std::size_t kMaxExecPagesPerWindow = 20;
constexpr std::size_t kMaxExecRequests = 100;
// Linear: a position-topic value is compared with the fills once neither changed for this long.
constexpr std::int64_t kPositionSettleNs = 1'000'000'000;
// GET /v5/position/list by settle coin, 200 rows a page (the documented maximum).
constexpr std::size_t kMaxPositionPages = 20;

// Spot fee currency (enum page, "Spot Fee Currency Instruction"): feeCurrency names it when
// present; otherwise a buy pays in the base coin and a sell in the quote coin, the other way
// round for a maker with a negative rate. A linear fee is in the settlement coin, the
// instrument's quote. The private parser applies the same rules.
FeeAsset fee_asset_of(const Instrument& in,
                      Notional fee,
                      std::string_view ccy,
                      std::string_view rate,
                      Side side,
                      bool maker,
                      bool linear) noexcept {
  if (fee.is_zero()) return FeeAsset::Quote;
  if (ccy.empty() && linear) ccy = in.quote.view();
  if (!ccy.empty()) {
    if (iequals_symbol(in.quote.view(), ccy)) return FeeAsset::Quote;
    if (iequals_symbol(in.base.view(), ccy)) return FeeAsset::Base;
    return FeeAsset::Other;
  }
  const bool rebate = maker && !rate.empty() && rate.front() == '-';
  return (side == Side::Buy) != rebate ? FeeAsset::Base : FeeAsset::Quote;
}

// Replaces the path of a ws(s) URL: wss://host/v5/public/spot -> wss://host/v5/private.
std::string with_path(const std::string& url, std::string_view path) {
  const auto u = net::Url::parse(url);
  if (!u) return {};
  return origin_of(*u) + std::string(path);
}

}  // namespace

// ---- construction ---------------------------------------------------------------------------

BybitVenue::BybitVenue(VenueId id, BybitVenueConfig cfg)
    : id_(id), cfg_(std::move(cfg)), signer_(cfg_.credentials), rate_(cfg_.rate_threshold) {
  rate_.add_weight_bucket(0, 1'000'000'000);  // limits come from X-Bapi-Limit headers
  if (cfg_.orders_per_second > 0) rate_.add_order_bucket(cfg_.orders_per_second, 1'000'000'000);
  std::memset(scratch_, 0, sizeof scratch_);
  ReplayLimits limits;
  limits.window_ms = kExecWindowMs;
  limits.history_ms = kExecHistoryMs;
  limits.newest_first = true;
  limits.window_pages = kMaxExecPagesPerWindow;
  limits.max_pages = kMaxExecRequests;
  exec_replay_.setup(cfg_.name,
                     "execution(s)",
                     limits,
                     {[this] { return replay_ready(); },
                      [this] { return venue_time_ms(); },
                      [this](const ReplayQuery& q) { return query_executions(q); },
                      [this](bool complete) { reconcile_.replay_done(complete); },
                      {},  // rows carry orderLinkId: no lookup,
                      {}},
                     [this](std::size_t, const ExecRow& e) { return emit_execution(e); });
  exec_replay_.set_streams(1);
}

BybitVenue::~BybitVenue() {
  if (housekeeping_timer_ != net::kInvalidTimer && reactor_ != nullptr)
    reactor_->cancel_timer(housekeeping_timer_);
}

VenueCaps BybitVenue::caps() const noexcept {
  VenueCaps c;
  c.supports_replace = cfg_.supports_replace;
  c.supports_post_only = true;
  c.ws_order_entry = cfg_.ws_order_api;
  c.user_stream = !cfg_.dry_run && signer_.usable();
  return c;
}

std::int64_t BybitVenue::venue_time_ms() const noexcept {
  return wall_now().ns / kNsPerMs + clock_offset_ms_.load(std::memory_order_relaxed);
}

net::ConnectionConfig BybitVenue::ws_config(const std::string& url,
                                            bool manual_auth,
                                            bool manual_subscribe) const {
  net::ConnectionConfig c;
  c.url = url;
  c.tls.ca_file = cfg_.ca_file;
  c.source = cfg_.source;
  c.select_endpoint = cfg_.select_endpoint;
  c.tls.insecure = cfg_.insecure_tls;
  c.stale_ms = cfg_.stale_ms;
  // Our own {"op":"ping"} every ping_interval_ms is answered, so the dead threshold must
  // exceed it for quiet private/trade channels.
  c.dead_ms = std::max<std::uint32_t>(cfg_.dead_ms, cfg_.ping_interval_ms * 2 + 5000);
  c.backoff = cfg_.backoff;
  c.max_lifetime_ms = 0;  // no documented connection lifetime; auth is per session
  c.manual_auth = manual_auth;
  c.manual_subscribe = manual_subscribe;
  return c;
}

// ---- reference data (blocking, main thread) -------------------------------------------------

Result<void, std::string> BybitVenue::load_reference_data(InstrumentTable& instruments) {
  std::vector<Instrument*> mine;
  for (const Instrument& inst : instruments) {
    if (inst.venue == id_) mine.push_back(&instruments.get(inst.id));
  }
  if (mine.empty()) return {};
  BlockingHttpOptions opts;
  opts.ca_file = cfg_.ca_file;
  opts.source = cfg_.source;
  opts.select_endpoint = cfg_.select_endpoint;
  opts.insecure_tls = cfg_.insecure_tls;
  opts.timeout_ms = cfg_.http_timeout_ms;
  try {
    BlockingHttp http(cfg_.rest_url, opts);
    {
      const HttpReply t = http.get("/v5/market/time");
      std::int64_t server_ms = 0;
      if (t.ok() && decode_server_time(t.body, server_ms).empty()) {
        const std::int64_t recv_ms = wall_now().ns / kNsPerMs;
        // The first request on a new connection includes TCP connect + TLS handshake, so
        // a send/receive midpoint overstates the skew by half the handshake. Using the
        // receive time biases the estimate only by the one-way network latency.
        clock_offset_ms_.store(server_ms - recv_ms);
        clock_sync_ns_ = now_ns();
      }
    }
    const bool linear = cfg_.category == BybitCategory::Linear;
    for (Instrument* inst : mine) {
      // GET /v5/market/instruments-info?category=..&symbol=SYM (market/instrument page).
      const HttpReply reply =
          http.get(fmt::format("/v5/market/instruments-info?category={}&symbol={}",
                               to_string(cfg_.category),
                               inst->symbol.view()));
      if (!reply.ok()) {
        const std::string why =
            reply.error.empty() ? fmt::format("HTTP {} {}", reply.status, reply.body.substr(0, 200))
                                : reply.error;
        if (!cfg_.allow_offline_reference_data)
          return fail(fmt::format("{}: instruments-info failed: {}", cfg_.name, why));
        FASTMM_LOG_WARN(
            "{}: instruments-info failed ({}); keeping configured tick/lot", cfg_.name, why);
        continue;
      }
      std::vector<InstrumentInfo> infos;
      if (const std::string err = decode_instruments(reply.body, infos); !err.empty())
        return fail(fmt::format("{}: {}", cfg_.name, err));
      const InstrumentInfo* f = nullptr;
      for (const InstrumentInfo& i : infos) {
        if (iequals_symbol(i.symbol, inst->symbol.view())) f = &i;
      }
      if (f == nullptr)
        return fail(
            fmt::format("{}: symbol {} not in instruments-info", cfg_.name, inst->symbol.view()));
      if (!f->tick.is_positive() || !f->base_precision.is_positive())
        return fail(fmt::format(
            "{}: {} has invalid tickSize/basePrecision", cfg_.name, inst->symbol.view()));
      if (linear && f->contract_type != "LinearPerpetual")
        return fail(fmt::format("{}: {} is a {} contract; only LinearPerpetual is supported",
                                cfg_.name,
                                inst->symbol.view(),
                                f->contract_type.empty() ? "?" : f->contract_type));
      if (inst->tick != f->tick || inst->lot != f->base_precision) {
        FASTMM_LOG_WARN(
            "{}: {} tick/lot from instruments-info override config ({} / {} -> {} / {})",
            cfg_.name,
            inst->symbol.view(),
            inst->tick,
            inst->lot,
            f->tick,
            f->base_precision);
      }
      inst->tick = f->tick;
      inst->lot = f->base_precision;
      inst->min_qty = f->min_qty.is_positive() ? f->min_qty : f->base_precision;
      inst->max_qty = f->max_qty;
      inst->min_notional = f->min_amount;
      inst->max_notional = f->max_amount;
      if (linear) {
        // qty is in the base coin and priced in the settle coin: notional = price * qty.
        inst->contract_multiplier = Qty::from_int(1);
        // The tickers topic states the interval too (fundingIntervalHour); this covers a frame
        // without it.
        if (inst->id.value < positions_.size())
          funding_interval_[inst->id.value] = Duration{f->funding_interval_min * 60'000'000'000LL};
        inst->expiry_ns = 0;
        inst->flags = static_cast<std::uint8_t>((inst->flags | Instrument::kReduceOnlySupported) &
                                                ~Instrument::kInverse);
        if (inst->asset_class != AssetClass::Perpetual) {
          FASTMM_LOG_WARN("{}: {} is a perpetual; asset_class set to perpetual",
                          cfg_.name,
                          inst->symbol.view());
          inst->asset_class = AssetClass::Perpetual;
        }
        // [accounting] settles a linear instrument in its quote: that has to be the settle coin
        // (USDT for BTCUSDT, USDC for BTCPERP).
        const std::string& settle = f->settle_coin.empty() ? f->quote_coin : f->settle_coin;
        if (settle.empty())
          return fail(fmt::format("{}: {} has no settleCoin", cfg_.name, inst->symbol.view()));
        if (!inst->quote.empty() && !iequals_symbol(inst->quote.view(), settle))
          FASTMM_LOG_WARN("{}: {} settles in {}, not the configured quote {}; using {}",
                          cfg_.name,
                          inst->symbol.view(),
                          settle,
                          inst->quote.view(),
                          settle);
        if (!inst->quote.assign(settle) ||
            (!f->base_coin.empty() && !inst->base.assign(f->base_coin)))
          return fail(fmt::format("{}: {} coin names too long", cfg_.name, inst->symbol.view()));
      }
      if (f->status != "Trading") {
        FASTMM_LOG_ERROR("{}: {} status is {} (not Trading): disabled",
                         cfg_.name,
                         inst->symbol.view(),
                         f->status);
        inst->flags = static_cast<std::uint8_t>(inst->flags & ~Instrument::kEnabled);
      }
    }
  } catch (const std::exception& e) {
    if (!cfg_.allow_offline_reference_data)
      return fail(
          fmt::format("{}: reference data failed: {}", cfg_.name, std::string_view(e.what())));
    FASTMM_LOG_WARN("{}: reference data failed ({}); keeping the configured values",
                    cfg_.name,
                    std::string_view(e.what()));
  }
  const std::int64_t off = clock_offset_ms_.load();
  stats_.clock_offset_ms = off;
  publish_status();  // the offset is known before the venue connects (fastmm-gateway reads it)
  if (off > 1000 || off < -1000)
    FASTMM_LOG_WARN("{}: clock offset to venue is {} ms", cfg_.name, off);
  FASTMM_LOG_INFO("{}: reference data loaded for {} symbols ({})",
                  cfg_.name,
                  mine.size(),
                  to_string(cfg_.category));
  if (cfg_.category == BybitCategory::Linear && !cfg_.dry_run && signer_.usable()) {
    if (std::string err = check_position_mode(mine); !err.empty()) {
      refused_account_settings_ = true;
      return fail(std::move(err));
    }
    check_margin_mode();
  }
  return {};
}

void BybitVenue::check_margin_mode() {
  account_row_ = true;
  BlockingHttpOptions opts;
  opts.ca_file = cfg_.ca_file;
  opts.source = cfg_.source;
  opts.select_endpoint = cfg_.select_endpoint;
  opts.insecure_tls = cfg_.insecure_tls;
  opts.timeout_ms = cfg_.http_timeout_ms;
  std::string err;
  std::string mode;
  try {
    BlockingHttp http(cfg_.rest_url, opts);
    RestRequest rr;
    BybitOrderEncoder::encode_rest_account_info(rr);
    const std::string headers =
        signer_.rest_headers(venue_time_ms(), cfg_.recv_window_ms, rr.payload(), false);
    const HttpReply reply = http.request("GET", rr.target(), headers);
    err = reply.ok() ? decode_margin_mode(reply.body, mode)
                     : fmt::format("HTTP {} {}", reply.status, reply.error);
  } catch (const std::exception& e) {
    err = e.what();
  }
  if (!err.empty()) {
    FASTMM_LOG_WARN("{}: margin mode unknown ({}); taken as cross margin", cfg_.name, err);
    return;
  }
  account_row_ = mode != "ISOLATED_MARGIN";
  FASTMM_LOG_INFO("{}: margin mode {}", cfg_.name, mode);
}

// Bybit has no "get position mode": the mode is per symbol (symbol > coin > default, "Switch
// Position Mode"), and GET /v5/position/list?symbol= answers "regardless of having position or
// not", one row in one-way mode (positionIdx 0) and one per side in hedge mode (1 and 2). A mode
// that cannot be read is refused too: orders sent with positionIdx 0 to a hedge-mode symbol are
// rejected, and a position the connector cannot represent is worse.
std::string BybitVenue::check_position_mode(const std::vector<Instrument*>& mine) {
  BlockingHttpOptions opts;
  opts.ca_file = cfg_.ca_file;
  opts.source = cfg_.source;
  opts.select_endpoint = cfg_.select_endpoint;
  opts.insecure_tls = cfg_.insecure_tls;
  opts.timeout_ms = cfg_.http_timeout_ms;
  try {
    BlockingHttp http(cfg_.rest_url, opts);
    for (const Instrument* inst : mine) {
      RestRequest rr;
      if (!BybitOrderEncoder::encode_rest_positions(cfg_.category, inst->symbol.view(), {}, {}, rr))
        return fmt::format("{}: cannot encode position/list", cfg_.name);
      const std::string headers =
          signer_.rest_headers(venue_time_ms(), cfg_.recv_window_ms, rr.payload(), false);
      const HttpReply reply = http.request("GET", rr.target(), headers);
      if (!reply.ok())
        return fmt::format("{}: position mode of {} unknown: {}",
                           cfg_.name,
                           inst->symbol.view(),
                           reply.error.empty()
                               ? fmt::format("HTTP {} {}", reply.status, reply.body.substr(0, 200))
                               : reply.error);
      std::vector<PositionRecord> rows;
      std::string cursor;
      if (const std::string err = decode_positions(reply.body, rows, cursor); !err.empty())
        return fmt::format(
            "{}: position mode of {} unknown: {}", cfg_.name, inst->symbol.view(), err);
      for (const PositionRecord& p : rows) {
        if (!iequals_symbol(p.symbol, inst->symbol.view())) continue;
        if (p.position_idx != 0)
          return fmt::format(
              "{}: {} is in hedge mode (positionIdx {}); the bybit connector trades one-way "
              "mode only: switch the symbol with POST /v5/position/switch-mode (mode 0)",
              cfg_.name,
              inst->symbol.view(),
              p.position_idx);
        FASTMM_LOG_INFO("{}: {} position mode one-way, position {} @ {}",
                        cfg_.name,
                        inst->symbol.view(),
                        p.qty,
                        p.avg_px);
      }
    }
  } catch (const std::exception& e) {
    return fmt::format("{}: position mode check failed: {}", cfg_.name, std::string_view(e.what()));
  }
  return {};
}

// ---- wiring ---------------------------------------------------------------------------------

void BybitVenue::attach(const SymbolTable& symbols,
                        const InstrumentTable& instruments,
                        EventSink& md_sink,
                        EventSink& order_sink,
                        MsgRing* outbound) {
  symbols_ = &symbols;
  instruments_ = &instruments;
  md_sink_ = &md_sink;
  order_sink_ = &order_sink;
  outbound_ = outbound;
  md_feed_ =
      std::make_unique<BybitMdFeed>(symbols,
                                    id_,
                                    md_sink,
                                    ResubscribeRequester{&BybitVenue::resubscribe_requester, this},
                                    cfg_.depth);
  md_feed_->set_log_name(cfg_.name);
  private_parser_ =
      std::make_unique<BybitPrivateParser>(symbols, instruments, id_, 1U << 20, cfg_.category);
  encoder_ =
      std::make_unique<BybitOrderEncoder>(signer_, symbols, cfg_.recv_window_ms, cfg_.category);
  decoder_ = std::make_unique<BybitResponseDecoder>();
  reconcile_.attach(cfg_.name, id_, order_sink_, &instruments);
  private_parser_->set_balances(&reconcile_.assets(), account_row_);
}

void BybitVenue::subscribe(std::span<const InstrumentId> instruments) {
  for (InstrumentId id : instruments) {
    if (symbols_ == nullptr || symbols_->venue_of(id) != id_) continue;
    if (std::find(subscribed_.begin(), subscribed_.end(), id) != subscribed_.end()) continue;
    subscribed_.push_back(id);
    if (md_feed_) {
      // Linear instruments are LinearPerpetual (load_reference_data): their tickers are read.
      md_feed_->add_instrument(id, cfg_.category == BybitCategory::Linear);
      if (id.value < positions_.size())
        md_feed_->set_funding_interval(id, funding_interval_[id.value]);
    }
    if (cfg_.category == BybitCategory::Linear && instruments_ != nullptr) {
      const std::string coin(instruments_->get(id).quote.view());
      if (!coin.empty() &&
          std::find(settle_coins_.begin(), settle_coins_.end(), coin) == settle_coins_.end())
        settle_coins_.push_back(coin);
    }
  }
  stats_.books_total = static_cast<std::uint32_t>(subscribed_.size());
  if (rest_ != nullptr) rest_->set_max_queue(rest_queue_for(subscribed_.size()));
  if (connected_ && md_conn_.opened()) {
    md_conn_.close();
    open_md();
  }
}

void BybitVenue::connect(net::Reactor& reactor) {
  if (connected_) return;
  if (md_feed_ == nullptr) throw std::logic_error("BybitVenue::connect before attach");
  reactor_ = &reactor;
  connected_ = true;
  reconcile_.open(!cfg_.dry_run && signer_.usable());
  // Nobody said where the execution replay should start, so it starts here: this session can only
  // have missed what happened after it connected.
  exec_replay_.start_at(venue_time_ms());
  exec_replay_.open(!cfg_.dry_run && signer_.usable());
  if (!cfg_.record_raw_dir.empty()) {
    raw_md_.open(cfg_.record_raw_dir, cfg_.name, "md");
    if (!cfg_.dry_run) {
      raw_private_.open(cfg_.record_raw_dir, cfg_.name, "private");
      raw_trade_.open(cfg_.record_raw_dir, cfg_.name, "trade");
    }
  }
  open_rest();
  request_server_time();
  open_md();
  if (!cfg_.dry_run && signer_.usable()) {
    open_private();
    if (cfg_.ws_order_api) open_trade();
  }
  last_ping_ns_ = now_ns();
  std::weak_ptr<int> alive = alive_;
  housekeeping_timer_ = reactor.add_timer_after(kHousekeepingNs, [this, alive] {
    if (alive.expired()) return;
    housekeeping_timer_ = net::kInvalidTimer;
    on_timer(now_ns());
  });
  FASTMM_LOG_INFO("{}: connecting (dry_run={}, private={}, ws_orders={})",
                  cfg_.name,
                  cfg_.dry_run,
                  !cfg_.dry_run && signer_.usable(),
                  cfg_.ws_order_api);
}

void BybitVenue::disconnect() {
  if (!connected_) return;
  connected_ = false;
  reconcile_.close();  // before the reset below: nothing it aborts asks again
  exec_replay_.close();
  if (housekeeping_timer_ != net::kInvalidTimer && reactor_ != nullptr) {
    reactor_->cancel_timer(housekeeping_timer_);
    housekeeping_timer_ = net::kInvalidTimer;
  }
  md_conn_.close();
  private_conn_.close();
  trade_conn_.close();
  if (rest_) rest_->reset();
  md_feed_->on_disconnected();
  raw_md_.flush();
  raw_private_.flush();
  raw_trade_.flush();
  publish_status();
}

void BybitVenue::open_rest() {
  rest_ = std::make_unique<RestChannel>(*reactor_, rest_channel_config(cfg_, subscribed_.size()));
}

void BybitVenue::open_md() {
  md_conn_.open(*reactor_, ws_config(cfg_.ws_public_url, false, false), md_handler_);
  md_conn_.connect();
}

void BybitVenue::open_private() {
  private_conn_.open(*reactor_, ws_config(cfg_.ws_private_url, true, true), private_handler_);
  private_conn_.connect();
}

void BybitVenue::open_trade() {
  trade_conn_.open(*reactor_, ws_config(cfg_.ws_trade_url, true, false), trade_handler_);
  trade_conn_.connect();
}

void BybitVenue::send_auth(ConnectionSlot<PrivateHandler>* priv,
                           ConnectionSlot<TradeHandler>* trade) {
  const std::size_t n =
      encoder_->encode_ws_auth(venue_time_ms() + cfg_.auth_expires_ms, request_buf_);
  const std::string_view frame(request_buf_, n);
  const bool ok = n > 0 && (priv != nullptr ? priv->send_text(frame) : trade->send_text(frame));
  if (!ok) FASTMM_LOG_ERROR("{}: could not send the auth request", cfg_.name);
}

// ---- market data ------------------------------------------------------------------------------

void BybitVenue::on_md_state(net::ConnState s) {
  const ConnState mapped = map_conn_state(s);
  stats_.md = channel_state(s);
  if (s == net::ConnState::Backoff) ++stats_.reconnects;
  if (mapped == md_state_) return;
  const ConnState prev = md_state_;
  md_state_ = mapped;
  switch (mapped) {
    case ConnState::Live:
      emit_connection_state(*md_sink_, id_, 0, ConnState::Live);
      FASTMM_LOG_INFO("{}: md channel -> Live", cfg_.name);
      break;
    case ConnState::Stale:
      // The engine clears books on any non-Live md state: resubscribe for fresh snapshots.
      emit_connection_state(*md_sink_, id_, 0, ConnState::Stale);
      for (InstrumentId id : subscribed_) {
        if (BybitBookSync* sync = md_feed_->sync(id)) sync->resync(SyncReason::Explicit, now_ns());
      }
      break;
    case ConnState::Disconnected:
    case ConnState::Connecting:
      if (prev == ConnState::Live || prev == ConnState::Stale) {
        md_feed_->on_disconnected();
        emit_connection_state(*md_sink_, id_, 0, ConnState::Disconnected);
        FASTMM_LOG_WARN("{}: md channel lost", cfg_.name);
      }
      break;
    default:
      break;
  }
}

void BybitVenue::on_md_open() {
  for (const std::string& p : md_feed_->subscription_payloads()) {
    if (!md_conn_.send_text(p)) FASTMM_LOG_ERROR("{}: could not send a subscription", cfg_.name);
  }
  md_feed_->on_connected();
}

// A new consumer (a strategy attached to fastmm-gateway) needs whole books: every syncer asks for
// a snapshot again, which the engine receives after a Resyncing state. Nothing to do before the
// channel is live: its first snapshots are on the way.
void BybitVenue::resync_books() {
  if (md_feed_ == nullptr || md_state_ != ConnState::Live) return;
  for (InstrumentId id : subscribed_) {
    if (BybitBookSync* sync = md_feed_->sync(id)) sync->resync(SyncReason::Explicit, now_ns());
  }
}

void BybitVenue::on_md_text(std::string_view t, std::int64_t ts) {
  if (raw_md_.enabled()) raw_md_.record(ts, t);
  const std::uint64_t sub_errors = md_feed_->stats().subscribe_errors;
  const ParseStatus st = md_feed_->on_message(t, ts);
  ++stats_.md_messages;
  if (md_feed_->stats().subscribe_errors != sub_errors)
    FASTMM_LOG_ERROR("{}: market-data subscribe rejected: {}", cfg_.name, t.substr(0, 200));
  stats_.last_md_rx_ns = ts;
  if (st == ParseStatus::Malformed) {
    ++stats_.md_malformed;
    if (stats_.md_malformed <= 5 || stats_.md_malformed % 1000 == 0)
      FASTMM_LOG_WARN(
          "{}: malformed market-data frame ({} so far)", cfg_.name, stats_.md_malformed);
  }
}

void BybitVenue::request_resubscribe(InstrumentId id) {
  if (!md_conn_.is_live()) return;  // the reconnect subscribes everything again
  for (const std::string& p : md_feed_->resubscribe_payloads(id))
    static_cast<void>(md_conn_.send_text(p));
  FASTMM_LOG_INFO(
      "{}: resubscribing {} for a fresh snapshot", cfg_.name, symbols_->venue_symbol(id));
}

// ---- private stream -------------------------------------------------------------------------

void BybitVenue::on_private_state(net::ConnState s) {
  if (s == net::ConnState::Authenticating) send_auth(&private_conn_, nullptr);
  const ConnState mapped = map_conn_state(s);
  stats_.user = private_channel_state(s);
  if (mapped == private_state_) return;
  const ConnState prev = private_state_;
  private_state_ = mapped;
  if (mapped == ConnState::Live) {
    // Stale is not reported for these channels, so neither is the return from it.
    if (prev != ConnState::Stale) {
      emit_connection_state(*order_sink_, id_, 1, ConnState::Live);
      FASTMM_LOG_INFO("{}: private channel -> Live", cfg_.name);
    }
    // 6.7: reconcile after a reconnect, not when a quiet channel returns from Stale. On the first
    // connect, sweep for orders a session that died left resting (Bybit's disconnect-cancel-all
    // is off unless the account has it): their ids belong to an earlier epoch, so the engine
    // cancels them. The replay before the snapshot also books what happened while nothing ran.
    if (private_was_live_ && prev != ConnState::Stale) {
      reconcile_.request();
    } else if (!private_was_live_) {
      reconcile_.sweep();
    }
    private_was_live_ = true;
  } else if ((mapped == ConnState::Disconnected || mapped == ConnState::Connecting) &&
             (prev == ConnState::Live || prev == ConnState::Stale)) {
    emit_connection_state(*order_sink_, id_, 1, ConnState::Disconnected);
    FASTMM_LOG_WARN("{}: private channel lost", cfg_.name);
  }
}

void BybitVenue::on_private_open() {
  // DCP only fires for connections that subscribed a `dcp.*` topic: "for those private
  // connections subscribing 'dcp' topic are all dead, then DCP will be triggered". Without the
  // subscription the account setting exists and does nothing.
  // The wallet carries the balances (and spot's position_from_wallet); linear adds the position
  // topic.
  const bool dcp = cfg_.dead_mans_switch_s > 0;
  std::string_view topics[5] = {"order", "execution", {}, {}, {}};
  std::size_t count = 2;
  if (cfg_.category == BybitCategory::Linear) topics[count++] = "position";
  topics[count++] = "wallet";
  if (dcp) topics[count++] = dcp_topic(cfg_.category);
  const std::size_t n = BybitOrderEncoder::encode_subscribe(
      "private", std::span<const std::string_view>(topics, count), request_buf_);
  if (n == 0 || !private_conn_.send_text(std::string_view(request_buf_, n)))
    FASTMM_LOG_ERROR("{}: could not subscribe the private topics", cfg_.name);
  if (dcp) set_dcp();
}

// Bybit's dead man's switch is a persistent account setting, not a countdown to refresh: Bybit
// starts the clock when every private connection that subscribed a `dcp.*` topic has died, and
// resets it when one comes back. So this goes out once per private connect and that is all.
// There is nothing to disarm on a clean shutdown either — with no connection subscribed there is
// no "all dead" transition to trigger on, and Session::stop cancels the orders itself.
void BybitVenue::set_dcp() {
  if (rest_ == nullptr || !signer_.usable() || cfg_.dry_run) return;
  RestRequest rr;
  if (!encoder_->encode_rest_set_dcp(dcp_product(cfg_.category), cfg_.dead_mans_switch_s, rr))
    return;
  const std::string headers = encoder_->rest_headers(rr, venue_time_ms());
  std::weak_ptr<int> alive = alive_;
  static_cast<void>(rest_->request(
      "POST", rr.target(), headers, rr.body, [this, alive](const net::HttpResponse& r) {
        if (alive.expired() || r.error == net::NetError::Canceled) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        int code = -1;
        std::string msg;
        if (r.ok() && decode_envelope(r.body, code, msg) && code == 0) {
          FASTMM_LOG_INFO("{}: disconnect-cancel-all armed, window {} s ({})",
                          cfg_.name,
                          cfg_.dead_mans_switch_s,
                          dcp_product(cfg_.category));
          return;
        }
        ++stats_.rest_errors;
        // Not fatal: quoting without it is what every account that is not an Ins client does.
        FASTMM_LOG_ERROR(
            "{}: disconnect-cancel-all refused: status={} retCode={} {} (the "
            "account has to be configured for DCP by Bybit first)",
            cfg_.name,
            r.status,
            code,
            msg);
      }));
}

ClientOrderId BybitVenue::current_id(ClientOrderId link) const noexcept {
  if (const ClientOrderId* cur = aliases_.find(link)) return *cur;
  return link;
}

void BybitVenue::forget_order(ClientOrderId id) noexcept {
  if (const OrderShadow* s = shadows_.find(id)) {
    if (s->link_id.valid() && s->link_id != id) aliases_.erase(s->link_id);
  }
  shadows_.erase(id);
}

void BybitVenue::on_private_text(std::string_view t, std::int64_t ts) {
  if (raw_private_.enabled()) raw_private_.record(ts, t);
  const Cycles t0 = rdtscp();
  const MdDecodeResult r = private_parser_->decode(t, wall_now(), t0, scratch_);
  if (r.status == ParseStatus::Ok) {
    std::uint32_t off = 0;
    for (std::uint32_t i = 0; i < r.count; ++i) {
      auto* h = reinterpret_cast<EventHeader*>(scratch_ + off);
      off += h->len;
      h->t1_delta = static_cast<std::uint32_t>(rdtscp() - t0);
      switch (h->type) {
        case EventType::PositionUpdate:
          if (cfg_.category == BybitCategory::Linear) {
            // Compared with the fills in check_positions(), not forwarded as is: the position and
            // execution topics are not ordered against each other.
            const auto& p = *reinterpret_cast<const PositionUpdateMsg*>(h);
            if (cfg_.position_from_stream && p.hdr.instrument.value < positions_.size()) {
              PositionCheck& pc = positions_[p.hdr.instrument.value];
              // Bybit publishes the position on every order create/amend/cancel "regardless if
              // there's any actual change": only a change restarts the settle clock.
              if (!pc.pending || pc.venue != p.qty) pc.last_event_ns = now_ns();
              pc.venue = p.qty;
              pc.venue_avg = p.avg_px;
              pc.pending = true;
            }
            continue;
          }
          if (!cfg_.position_from_wallet) continue;
          break;
        case EventType::OrderAck: {
          auto* m = reinterpret_cast<OrderAckMsg*>(h);
          m->cl_ord_id = current_id(m->cl_ord_id);
          break;
        }
        case EventType::OrderReject: {
          auto* m = reinterpret_cast<OrderRejectMsg*>(h);
          m->cl_ord_id = current_id(m->cl_ord_id);
          forget_order(m->cl_ord_id);
          break;
        }
        case EventType::OrderCancelAck: {
          auto* m = reinterpret_cast<OrderCancelAckMsg*>(h);
          m->cl_ord_id = current_id(m->cl_ord_id);
          forget_order(m->cl_ord_id);
          break;
        }
        case EventType::OrderExpired: {
          auto* m = reinterpret_cast<OrderExpiredMsg*>(h);
          m->cl_ord_id = current_id(m->cl_ord_id);
          forget_order(m->cl_ord_id);
          break;
        }
        case EventType::OrderFill: {
          auto* m = reinterpret_cast<OrderFillMsg*>(h);
          m->cl_ord_id = current_id(m->cl_ord_id);
          if (m->leaves_qty.raw <= 0) forget_order(m->cl_ord_id);
          note_fill(*m);
          break;
        }
        default:
          break;
      }
      sent_.answered(*h);
      static_cast<void>(order_sink_->push(*h));
      ++stats_.order_events;
    }
    return;
  }
  switch (r.control) {
    case ControlOp::Auth:
      if (r.control_success) {
        FASTMM_LOG_INFO("{}: private stream authenticated", cfg_.name);
        private_conn_.auth_done();
      } else {
        FASTMM_LOG_ERROR("{}: private auth failed: {}", cfg_.name, r.ret_msg);
        apply_action(VenueAction::Fatal, 0, r.ret_msg, 0);
      }
      return;
    case ControlOp::Subscribe:
      if (r.control_success) {
        private_conn_.subscribe_done();
      } else {
        FASTMM_LOG_ERROR("{}: private subscribe failed: {}", cfg_.name, r.ret_msg);
      }
      return;
    default:
      break;
  }
  if (private_parser_->stats().hedge_positions != 0 && !fatal_) {
    // Someone switched a symbol to hedge mode while the session ran.
    FASTMM_LOG_ERROR("{}: the position topic reports a hedge-mode position", cfg_.name);
    apply_action(VenueAction::Fatal, 0, "hedge-mode position", 0);
  }
  if (r.status == ParseStatus::Malformed) FASTMM_LOG_WARN("{}: malformed private frame", cfg_.name);
}

// ---- trade channel --------------------------------------------------------------------------

void BybitVenue::on_trade_state(net::ConnState s) {
  if (s == net::ConnState::Authenticating) send_auth(nullptr, &trade_conn_);
  const ConnState mapped = map_conn_state(s);
  stats_.order = private_channel_state(s);
  if (mapped == trade_state_) return;
  const ConnState prev = trade_state_;
  trade_state_ = mapped;
  // Requests in flight on a connection that is gone are never answered on it: they no longer
  // hold the snapshot watermark back (the reconnect's snapshot settles them).
  if (mapped != ConnState::Live && mapped != ConnState::Stale) sent_.connection_lost();
  if (mapped == ConnState::Live) {
    // 6.7: orders were cancelled over REST while the trade channel was down; reconcile on a real
    // reconnect (not the first connect, not a return from Stale).
    const bool reconnected = trade_was_live_ && prev != ConnState::Stale;
    trade_was_live_ = true;
    // Stale is not reported for these channels, so neither is the return from it.
    if (prev != ConnState::Stale) {
      emit_connection_state(*order_sink_, id_, 1, ConnState::Live);
      FASTMM_LOG_INFO("{}: trade channel -> Live", cfg_.name);
    }
    drain_outbound();
    if (reconnected && !cfg_.dry_run) request_open_orders();
    return;
  }
  if (mapped == ConnState::Stale) return;
  if (prev == ConnState::Live || prev == ConnState::Stale) {
    emit_connection_state(*order_sink_, id_, 1, ConnState::Disconnected);
    FASTMM_LOG_WARN("{}: trade channel lost", cfg_.name);
    // disconnect() clears connected_ before closing the channels: a requested shutdown already
    // runs the synchronous cancel_all(), and an async request would only be aborted.
    if (cfg_.cancel_on_order_channel_loss && !cfg_.dry_run && connected_) cancel_all_async();
  }
}

void BybitVenue::on_trade_text(std::string_view t, std::int64_t ts) {
  if (raw_trade_.enabled()) raw_trade_.record(ts, t);
  TradeResponse r;
  const ParseStatus st = decoder_->decode_ws(t, r);
  if (st == ParseStatus::Malformed) {
    FASTMM_LOG_WARN("{}: malformed trade frame", cfg_.name);
    return;
  }
  if (st != ParseStatus::Ok) return;
  if (r.op == "auth") {
    if (r.success) {
      FASTMM_LOG_INFO("{}: trade stream authenticated", cfg_.name);
      trade_conn_.auth_done();
    } else {
      FASTMM_LOG_ERROR("{}: trade auth failed: {} {}", cfg_.name, r.ret_code, r.ret_msg);
      apply_action(map_error(r.ret_code, r.ret_msg).action == VenueAction::None
                       ? VenueAction::Fatal
                       : map_error(r.ret_code, r.ret_msg).action,
                   r.ret_code,
                   r.ret_msg,
                   0);
    }
    return;
  }
  if (r.is_op_ack || r.op == "ping" || r.op == "pong") return;
  if (const auto req = parse_request_id(r.req_id)) {
    handle_order_response(req->first, req->second, r);
    return;
  }
  if (!r.success)
    FASTMM_LOG_WARN("{}: trade error for '{}': {} {}", cfg_.name, r.req_id, r.ret_code, r.ret_msg);
}

void BybitVenue::handle_order_response(RequestKind kind, ClientOrderId id, const TradeResponse& r) {
  // The venue answered a placement: the order no longer holds the snapshot watermark back.
  if (kind != RequestKind::Cancel) sent_.answered(id);
  rate_.on_remaining(r.limit, r.limit_status, now_ns());
  const OrderShadow* shadow = shadows_.find(id);
  const InstrumentId inst = shadow != nullptr ? shadow->instrument : InstrumentId::invalid();
  const ErrorMapping m = map_error(r.ret_code, r.ret_msg);
  switch (kind) {
    case RequestKind::New:
      if (r.success) {
        if (cfg_.emit_ack_from_response)
          emit_order_ack(*order_sink_, id_, inst, id, r.order_id, 0, ts_from_ms(r.time_ms));
      } else {
        emit_order_reject(*order_sink_, id_, inst, id, m.reason, r.ret_code, r.ret_msg);
        forget_order(id);
        apply_action(m.action, r.ret_code, r.ret_msg, r.limit_reset_ms);
      }
      ++stats_.order_events;
      return;
    case RequestKind::Cancel:
      if (r.success) {
        // With the private stream up the `order` topic reports the cancel with cumExecQty;
        // otherwise the response is all we will get.
        if (!private_conn_.is_live()) {
          emit_cancel_ack(*order_sink_, id_, inst, id, r.order_id, Qty{}, ts_from_ms(r.time_ms));
          forget_order(id);
          ++stats_.order_events;
        }
      } else {
        emit_cancel_reject(*order_sink_, id_, inst, id, m.reason, r.ret_code, r.ret_msg);
        apply_action(m.action, r.ret_code, r.ret_msg, r.limit_reset_ms);
        ++stats_.order_events;
      }
      return;
    case RequestKind::Replace:
      if (r.success) {
        if (shadow != nullptr) {
          const ClientOrderId link = shadow->link_id;
          const ClientOrderId orig = shadow->replaces;
          if (link.valid() && link != id) aliases_.assign(link, id);
          if (orig.valid() && orig != id) shadows_.erase(orig);
        }
        emit_order_ack(*order_sink_, id_, inst, id, r.order_id, 0, ts_from_ms(r.time_ms));
      } else {
        emit_order_reject(*order_sink_, id_, inst, id, m.reason, r.ret_code, r.ret_msg);
        shadows_.erase(id);
        apply_action(m.action, r.ret_code, r.ret_msg, r.limit_reset_ms);
      }
      ++stats_.order_events;
      return;
    // No connector but Binance Spot sends an amend, so a response carrying that kind here is a
    // request id this venue never minted.
    case RequestKind::Amend:
    case RequestKind::Other:
      return;
  }
}

// ---- outbound ---------------------------------------------------------------------------------

void BybitVenue::on_wake() {
  drain_outbound();
}

// The orders the ring holds go out as one write of all their WebSocket frames.
template <class Ring>
void BybitVenue::write_orders(Ring& ring) {
  drain_outbound_coalesced(
      ring,
      wire_,
      [this] {
        trade_conn_.cork();
        batch_.clear();
      },
      [this](const EventHeader& h) {
        if (const auto cmd = OrderCommand::from(h)) {
          sent_.note(*cmd, now_ns());
          send_command(*cmd);
        } else if (is_reconcile_request(h)) {
          request_open_orders();
        }
      },
      [this] {
        if (trade_conn_.uncork()) return true;
        fail_batch();
        return false;
      });
}

void BybitVenue::fail_batch() {
  for (const BatchedOrders::Entry& e : batch_.entries()) {
    ++stats_.order_send_failures;
    unsend(stats_, e.kind);
    ++stats_.order_events;
    if (e.kind == OrderCommandKind::Cancel) {
      emit_cancel_reject(*order_sink_,
                         id_,
                         e.instrument,
                         e.cl_ord_id,
                         RejectReason::TransportFull,
                         0,
                         "order batch not written");
    } else {
      emit_order_reject(*order_sink_,
                        id_,
                        e.instrument,
                        e.cl_ord_id,
                        RejectReason::TransportFull,
                        0,
                        "order batch not written");
      shadows_.erase(e.cl_ord_id);
    }
  }
  batch_.clear();
}

void BybitVenue::drain_outbound() {
  if (outbound_ != nullptr) write_orders(*outbound_);
}

void BybitVenue::send_now(std::span<const EventHeader* const> batch) {
  OutboundBatch b(batch);
  write_orders(b);
}

void BybitVenue::refuse_untracked(const OrderCommand& cmd) {
  shadow_overflow_.refused(cfg_.name, shadows_.size());
  sent_.answered(cmd.cl_ord_id);  // the refusal is its answer: it holds no snapshot back
  emit_order_reject(*order_sink_,
                    id_,
                    cmd.instrument,
                    cmd.cl_ord_id,
                    RejectReason::OrderTableFull,
                    0,
                    "order table full");
  ++stats_.order_events;
}

void BybitVenue::send_command(const OrderCommand& cmd) {
  note_taken(cmd);
  const std::int64_t now = now_ns();
  const bool is_cancel = cmd.kind == OrderCommandKind::Cancel;
  auto refuse = [&](RejectReason reason, std::string_view why) {
    if (is_cancel) {
      emit_cancel_reject(*order_sink_, id_, cmd.instrument, cmd.cl_ord_id, reason, 0, why);
    } else {
      emit_order_reject(*order_sink_, id_, cmd.instrument, cmd.cl_ord_id, reason, 0, why);
    }
    ++stats_.order_events;
  };
  if (cfg_.dry_run) return refuse(RejectReason::VenueKilled, "dry-run: orders disabled");
  // A venue-fatal error and a REST hard stop stop new orders, never cancels: the kill path's
  // whole remedy is to cancel, so a cancel goes out on whatever transport is still usable.
  if (fatal_ && !is_cancel) return refuse(RejectReason::VenueKilled, "venue fatal");
  const OrderShadow* shadow = nullptr;
  if (cmd.kind == OrderCommandKind::New) {
    if (!rate_.can_send(1, now, true)) {
      ++stats_.rate_limit_cooldowns;
      return refuse(RejectReason::VenueRateLimit, "local rate limit");
    }
    shadow = shadows_.assign(
        cmd.cl_ord_id,
        OrderShadow{
            cmd.instrument, cmd.side, cmd.type, cmd.tif, cmd.cl_ord_id, {}, sent_.last_seq()});
    if (FASTMM_UNLIKELY(shadow == nullptr)) return refuse_untracked(cmd);
  } else if (cmd.kind == OrderCommandKind::Replace) {
    const OrderShadow* orig = shadows_.find(cmd.orig_cl_ord_id);
    if (orig == nullptr) return refuse(RejectReason::UnknownOrder, "amend: original unknown");
    if (!rate_.can_send(1, now, true)) {
      ++stats_.rate_limit_cooldowns;
      return refuse(RejectReason::VenueRateLimit, "local rate limit");
    }
    OrderShadow copy = *orig;
    copy.replaces = cmd.orig_cl_ord_id;
    copy.sent_seq = sent_.last_seq();
    shadow = shadows_.assign(cmd.cl_ord_id, copy);
    if (FASTMM_UNLIKELY(shadow == nullptr)) return refuse_untracked(cmd);
  } else {
    shadow = shadows_.find(cmd.cl_ord_id);
  }
  if (cfg_.ws_order_api && trade_conn_.is_live()) {
    const Cycles before_encode = rdtscp();
    const std::size_t n = encoder_->encode_ws(cmd, shadow, venue_time_ms(), request_buf_);
    const Cycles after_encode = rdtscp();
    if (n > 0 && trade_conn_.send_text(std::string_view(request_buf_, n))) {
      wire_.record(cmd.t0_cycles(), before_encode, after_encode, rdtscp());
      batch_.note(cmd);
      rate_.on_sent(1, now, !is_cancel);
      switch (cmd.kind) {
        case OrderCommandKind::New:
          ++stats_.orders_sent;
          break;
        case OrderCommandKind::Cancel:
          ++stats_.cancels_sent;
          break;
        case OrderCommandKind::Replace:
          ++stats_.replaces_sent;
          break;
      }
      return;
    }
    ++stats_.order_send_failures;
  }
  send_command_rest(cmd, shadow);
}

void BybitVenue::send_command_rest(const OrderCommand& cmd, const OrderShadow* shadow) {
  const bool is_cancel = cmd.kind == OrderCommandKind::Cancel;
  RestRequest rr;
  const Cycles before_encode = rdtscp();
  if (rest_ == nullptr || (rest_hard_stopped_ && !is_cancel) ||
      !encoder_->encode_rest(cmd, shadow, rr)) {
    if (is_cancel) {
      emit_cancel_reject(*order_sink_,
                         id_,
                         cmd.instrument,
                         cmd.cl_ord_id,
                         RejectReason::VenueReject,
                         0,
                         "no order channel");
    } else {
      emit_order_reject(*order_sink_,
                        id_,
                        cmd.instrument,
                        cmd.cl_ord_id,
                        RejectReason::VenueReject,
                        0,
                        "no order channel");
      shadows_.erase(cmd.cl_ord_id);
    }
    ++stats_.order_send_failures;
    return;
  }
  const std::string headers = encoder_->rest_headers(rr, venue_time_ms());
  const Cycles after_encode = rdtscp();
  OrderCommand copy = cmd;
  copy.venue_order_id = nullptr;
  copy.header = nullptr;
  std::weak_ptr<int> alive = alive_;
  const bool queued = rest_->request(
      rr.method,
      rr.target(),
      headers,
      rr.body,
      [this, alive, copy](const net::HttpResponse& r) {
        if (alive.expired()) return;
        handle_rest_order_response(copy, r);
      },
      RestLane::Orders);
  if (!queued) {
    if (is_cancel) {
      emit_cancel_reject(*order_sink_,
                         id_,
                         cmd.instrument,
                         cmd.cl_ord_id,
                         RejectReason::TransportFull,
                         0,
                         "rest queue full");
    } else {
      emit_order_reject(*order_sink_,
                        id_,
                        cmd.instrument,
                        cmd.cl_ord_id,
                        RejectReason::TransportFull,
                        0,
                        "rest queue full");
    }
    ++stats_.order_send_failures;
    return;
  }
  wire_.record(cmd.t0_cycles(), before_encode, after_encode, rdtscp());
  // Its reply comes over REST: losing the WebSocket order connection does not settle it.
  if (cmd.kind != OrderCommandKind::Cancel) sent_.sent_over_rest(cmd.cl_ord_id);
  rate_.on_sent(1, now_ns(), rr.is_order);
  switch (cmd.kind) {
    case OrderCommandKind::New:
      ++stats_.orders_sent;
      break;
    case OrderCommandKind::Cancel:
      ++stats_.cancels_sent;
      break;
    case OrderCommandKind::Replace:
      ++stats_.replaces_sent;
      break;
  }
}

void BybitVenue::handle_rest_order_response(const OrderCommand& cmd, const net::HttpResponse& r) {
  ++stats_.rest_requests;
  note_rate_headers(r);
  const RequestKind kind = cmd.kind == OrderCommandKind::New      ? RequestKind::New
                           : cmd.kind == OrderCommandKind::Cancel ? RequestKind::Cancel
                                                                  : RequestKind::Replace;
  TradeResponse tr;
  if (r.error != net::NetError::None) {
    ++stats_.rest_errors;
    tr.ret_code = -1;
    tr.ret_msg = net::to_string(r.error);
    handle_order_response(kind, cmd.cl_ord_id, tr);
    request_open_orders();  // send status unknown: reconcile rather than guess
    return;
  }
  const PaddedJson padded(r.body);
  RestResponse rest;
  if (decoder_->decode_rest(padded.view(), rest) != ParseStatus::Ok) {
    ++stats_.rest_errors;
    const ErrorMapping hm = map_http_status(r.status);
    tr.ret_code = r.status;
    tr.ret_msg = "unparseable REST reply";
    handle_order_response(kind, cmd.cl_ord_id, tr);
    apply_action(hm.action, r.status, tr.ret_msg, 0);
    return;
  }
  tr.ret_code = rest.ret_code;
  tr.success = rest.ret_code == 0 && r.status == 200;
  tr.ret_msg = rest.ret_msg;
  tr.order_id = rest.order_id;
  tr.order_link_id = rest.order_link_id;
  tr.limit = header_int(r, "X-Bapi-Limit");
  tr.limit_status = header_int(r, "X-Bapi-Limit-Status");
  tr.limit_reset_ms = header_int(r, "X-Bapi-Limit-Reset-Timestamp");
  tr.time_ms = rest.time_ms;
  handle_order_response(kind, cmd.cl_ord_id, tr);
}

void BybitVenue::note_rate_headers(const net::HttpResponse& r) {
  // guide "Rate Limit": X-Bapi-Limit, X-Bapi-Limit-Status (remaining),
  // X-Bapi-Limit-Reset-Timestamp.
  rate_.on_remaining(header_int(r, "X-Bapi-Limit"), header_int(r, "X-Bapi-Limit-Status"), now_ns());
  if (r.status == 403) {
    // IP limit (600 requests / 5 s per IP): "403, access too frequent", lifted after about
    // 10 minutes (https://bybit-exchange.github.io/docs/v5/rate-limit).
    rate_.cooldown(600'000'000'000, now_ns());
    ++stats_.rate_limit_cooldowns;
    FASTMM_LOG_ERROR("{}: HTTP 403 (IP rate limit): REST paused for 10 minutes", cfg_.name);
  }
}

// First HardStop / Fatal error: the engine trips this venue's kill switch (quotes pulled,
// new orders refused by risk); the other venues keep trading.
void BybitVenue::trip_venue_kill(KillReason reason) {
  if (trip_venue_kill_once(venue_kill_sent_, order_sink_, id_, reason))
    FASTMM_LOG_ERROR("{}: asking the engine to kill this venue ({})", cfg_.name, reason);
}

void BybitVenue::apply_action(VenueAction action,
                              int code,
                              std::string_view msg,
                              std::int64_t reset_epoch_ms) {
  switch (action) {
    case VenueAction::None:
      break;
    case VenueAction::Backoff:
      rate_.cooldown(1'000'000'000, now_ns());
      break;
    case VenueAction::RateLimit: {
      std::int64_t wait = kDefaultCooldownNs;
      if (reset_epoch_ms > 0)
        wait = std::max<std::int64_t>(0, reset_epoch_ms - venue_time_ms()) * kNsPerMs;
      rate_.cooldown(wait, now_ns());
      ++stats_.rate_limit_cooldowns;
      FASTMM_LOG_WARN(
          "{}: rate limited ({} {}); cooling down {} ms", cfg_.name, code, msg, wait / kNsPerMs);
      break;
    }
    case VenueAction::ResyncClock:
      clock_resync_wanted_ = true;
      request_server_time();
      break;
    case VenueAction::Reconcile:
      request_open_orders();
      break;
    case VenueAction::DisableInstrument:
      FASTMM_LOG_ERROR("{}: venue rejected a precision/filter rule ({} {}); check tick/lot config",
                       cfg_.name,
                       code,
                       msg);
      break;
    case VenueAction::HardStop:
      rate_.hard_stop();
      rest_hard_stopped_ = true;
      FASTMM_LOG_ERROR("{}: REST hard stop ({} {})", cfg_.name, code, msg);
      trip_venue_kill(KillReason::VenueHardStop);
      break;
    case VenueAction::Fatal:
      fatal_ = true;
      FASTMM_LOG_ERROR("{}: fatal venue error ({} {}); order entry disabled", cfg_.name, code, msg);
      trip_venue_kill(KillReason::VenueFatal);
      break;
  }
}

// ---- reconciliation ---------------------------------------------------------------------------

// The account's executions are replayed first (request_executions), then the open-order snapshot
// is read (ReconcileDriver).
void BybitVenue::request_open_orders() {
  reconcile_.request();
}

bool BybitVenue::replay_executions() {
  return exec_replay_.run();
}

// Nothing reaches the engine before every page parsed: Oms::reconcile_end() cancels every order
// the snapshot does not name, so a truncated or unparsed snapshot would cancel orders that are
// still resting at the venue.
bool BybitVenue::fetch_snapshot(std::uint64_t generation) {
  if (!connected_ || rest_ == nullptr || rest_hard_stopped_) return false;
  reconcile_pages_ = 0;
  reconcile_coin_ = 0;
  reconcile_positions_.clear();
  return request_open_orders_page(generation, {});
}

bool BybitVenue::request_open_orders_page(std::uint64_t generation, const std::string& cursor) {
  if (!connected_ || rest_ == nullptr || rest_hard_stopped_) return false;
  const bool linear = cfg_.category == BybitCategory::Linear;
  if (linear && reconcile_coin_ >= settle_coins_.size()) return false;
  RestRequest rr;
  if (!encoder_->encode_rest_open_orders(
          {}, linear ? std::string_view(settle_coins_[reconcile_coin_]) : "", cursor, rr))
    return false;
  const std::string headers = encoder_->rest_headers(rr, venue_time_ms());
  std::weak_ptr<int> alive = alive_;
  return rest_->request(
      "GET", rr.target(), headers, {}, [this, alive, generation](const net::HttpResponse& r) {
        if (alive.expired() || !reconcile_.current(generation)) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        if (!r.ok()) {
          ++stats_.rest_errors;
          FASTMM_LOG_WARN("{}: GET order/realtime failed: status={} err={}",
                          cfg_.name,
                          r.status,
                          net::to_string(r.error));
          reconcile_.fetched(generation, false);
          return;
        }
        std::string next_cursor;
        const PaddedJson padded(r.body);
        const ParseStatus st =
            decoder_->decode_open_orders(padded.view(), next_cursor, [&](const OpenOrderRecord& o) {
              const InstrumentId inst = symbols_->find(id_, o.symbol);
              if (!inst.valid()) return;
              ReconcileMsg& m = reconcile_.add_order(inst);
              m.side = o.side == "Sell" ? Side::Sell : Side::Buy;
              m.state =
                  o.status == "PartiallyFilled" ? OrderState::PartiallyFilled : OrderState::Live;
              if (const auto cl = decode_cl_ord_id(o.order_link_id)) m.cl_ord_id = current_id(*cl);
              m.venue_order_id.assign(o.order_id);
              if (const auto p = parse_price(o.price)) m.price = *p;
              if (const auto q = parse_qty(o.qty)) m.orig_qty = *q;
              if (!o.cum_exec_qty.empty()) {
                if (const auto q = parse_qty(o.cum_exec_qty)) m.cum_qty = *q;
              }
            });
        if (st != ParseStatus::Ok) {
          // retCode != 0 comes back with HTTP 200: rate limits (10006/10018) and clock or
          // signature errors (10002/10004) among others.
          ++stats_.rest_errors;
          FASTMM_LOG_WARN("{}: open orders reply rejected ({})",
                          cfg_.name,
                          st == ParseStatus::Error ? "retCode != 0" : "malformed");
          reconcile_.fetched(generation, false);
          return;
        }
        if (!next_cursor.empty()) {
          if (++reconcile_pages_ >= kMaxReconcilePages) {
            FASTMM_LOG_WARN("{}: more than {} pages of open orders", cfg_.name, kMaxReconcilePages);
            reconcile_.fetched(generation, false);
          } else if (!request_open_orders_page(generation, next_cursor)) {
            reconcile_.fetched(generation, false);
          }
          return;
        }
        if (cfg_.category != BybitCategory::Linear) {
          finish_snapshot(generation);
          return;
        }
        // The next settle coin's orders, then the positions of every settle coin.
        reconcile_pages_ = 0;
        bool sent = false;
        if (++reconcile_coin_ < settle_coins_.size()) {
          sent = request_open_orders_page(generation, {});
        } else {
          reconcile_coin_ = 0;
          sent = request_positions_page(generation, {});
        }
        if (!sent) reconcile_.fetched(generation, false);
      });
}

bool BybitVenue::request_positions_page(std::uint64_t generation, const std::string& cursor) {
  if (!connected_ || rest_ == nullptr || rest_hard_stopped_ ||
      reconcile_coin_ >= settle_coins_.size())
    return false;
  RestRequest rr;
  if (!BybitOrderEncoder::encode_rest_positions(
          cfg_.category, {}, settle_coins_[reconcile_coin_], cursor, rr))
    return false;
  const std::string headers = encoder_->rest_headers(rr, venue_time_ms());
  std::weak_ptr<int> alive = alive_;
  return rest_->request(
      "GET", rr.target(), headers, {}, [this, alive, generation](const net::HttpResponse& r) {
        if (alive.expired() || !reconcile_.current(generation)) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        std::string next_cursor;
        std::string err;
        if (!r.ok()) {
          err = fmt::format("status={} err={}", r.status, net::to_string(r.error));
        } else {
          err = decode_positions(r.body, reconcile_positions_, next_cursor);
        }
        if (!err.empty()) {
          // Positions are part of the snapshot: without them nothing is emitted.
          ++stats_.rest_errors;
          FASTMM_LOG_WARN("{}: GET position/list failed ({})", cfg_.name, err);
          reconcile_.fetched(generation, false);
          return;
        }
        if (!next_cursor.empty()) {
          if (++reconcile_pages_ >= kMaxPositionPages) {
            FASTMM_LOG_WARN("{}: more than {} pages of positions", cfg_.name, kMaxPositionPages);
            reconcile_.fetched(generation, false);
          } else if (!request_positions_page(generation, next_cursor)) {
            reconcile_.fetched(generation, false);
          }
          return;
        }
        reconcile_pages_ = 0;
        if (++reconcile_coin_ < settle_coins_.size()) {
          if (!request_positions_page(generation, {})) reconcile_.fetched(generation, false);
          return;
        }
        finish_snapshot(generation);
      });
}

void BybitVenue::finish_snapshot(std::uint64_t generation) {
  bool hedge = false;
  if (cfg_.category == BybitCategory::Linear) {
    // Listed by settle coin, the venue returns only the non-zero positions: absent means flat.
    for (InstrumentId id : subscribed_) {
      const std::string_view sym = symbols_->venue_symbol(id);
      Qty qty{};
      Price avg{};
      for (const PositionRecord& p : reconcile_positions_) {
        if (!iequals_symbol(p.symbol, sym)) continue;
        if (p.position_idx != 0) {
          hedge = hedge || !p.qty.is_zero();
          continue;
        }
        qty = p.qty;
        avg = p.avg_px;
      }
      reconcile_.add_position(id, qty, avg);
      PositionCheck& pc = positions_[id.value];
      pc.tracked = qty;
      pc.venue = qty;
      pc.venue_avg = avg;
      pc.pending = false;
      FASTMM_LOG_INFO("{}: {} position {} @ {}", cfg_.name, sym, qty, avg);
    }
    reconcile_positions_.clear();
  }
  reconcile_.fetched(generation, true);
  if (hedge) {
    FASTMM_LOG_ERROR("{}: position/list reports a hedge-mode position", cfg_.name);
    apply_action(VenueAction::Fatal, 0, "hedge-mode position", 0);
  }
}

// The balance leg (ReconcileDriver): one GET /v5/account/wallet-balance. Its coins are those with a
// balance; the driver keeps the ones of the instruments, and a kept one the reply does not name
// holds nothing. Stamped with the reply's `time`.
bool BybitVenue::fetch_balances(std::uint64_t generation) {
  if (!connected_ || rest_ == nullptr || rest_hard_stopped_) return false;
  RestRequest rr;
  BybitOrderEncoder::encode_rest_wallet_balance(rr);
  const std::string headers = encoder_->rest_headers(rr, venue_time_ms());
  std::weak_ptr<int> alive = alive_;
  const bool queued = rest_->request(
      "GET", rr.target(), headers, {}, [this, alive, generation](const net::HttpResponse& r) {
        if (alive.expired() || !reconcile_.balances_current(generation)) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        WalletBalance w;
        std::string err;
        if (!r.ok()) {
          err = fmt::format("status={} err={}", r.status, net::to_string(r.error));
        } else {
          err = decode_wallet_balance(r.body, w);
        }
        if (!err.empty()) {
          ++stats_.rest_errors;
          FASTMM_LOG_WARN("{}: GET account/wallet-balance failed ({})", cfg_.name, err);
          reconcile_.balances_fetched(generation, false, 0);
          return;
        }
        for (const WalletCoin& c : w.coins) reconcile_.add_balance(c.coin, c.fields);
        if (account_row_) reconcile_.add_balance("USD", w.account, BalanceMsg::kAccount);
        reconcile_.balances_fetched(generation, true, w.time_ms > 0 ? w.time_ms : venue_time_ms());
      });
  // Not queued now: the driver asks again after its retry delay.
  if (!queued) reconcile_.balances_fetched(generation, false, 0);
  return true;
}

void BybitVenue::shadow_ids(std::vector<SentShadow>& out) {
  shadows_.for_each(
      [&](ClientOrderId id, const OrderShadow& s) { out.push_back(SentShadow{id, s.sent_seq}); });
}

void BybitVenue::drop_shadow(ClientOrderId id) {
  forget_order(id);
}

// ---- execution replay -------------------------------------------------------------------------
//
// GET /v5/execution/list, account-wide for the category, before every open-order snapshot and once
// a minute (ReplayScheduler). Each "Trade" row on a subscribed symbol is emitted as an ordinary
// fill carrying Bybit's execId, so the OMS keeps the ones it never saw and drops the rest; that is
// what recovers a fill that finished an order, which the snapshot no longer mentions. A "Funding"
// row (linear) is emitted as a funding payment under its execId, which the engine books once
// whether or not the private stream delivered it too. Other execTypes (AdlTrade, BustTrade,
// Settle, Delivery) are skipped as the private stream skips them.
//
// Rows come newest first and a range may span at most 7 days: the replay walks 7-day windows from
// the watermark, pages each one to its last nextPageCursor, and emits the window oldest first.

void BybitVenue::resume_executions(std::int64_t since_venue_ms,
                                   const std::vector<std::string>& known) {
  exec_replay_.resume(since_venue_ms, known);
}

bool BybitVenue::request_executions(std::int64_t since_venue_ms) {
  if (since_venue_ms > 0 && !exec_replay_.active()) exec_replay_.restart_from(since_venue_ms);
  return exec_replay_.run();
}

bool BybitVenue::replay_ready() const noexcept {
  return !cfg_.dry_run && connected_ && signer_.usable() && rest_ != nullptr &&
         !rest_hard_stopped_ && !subscribed_.empty();
}

bool BybitVenue::query_executions(const ReplayQuery& q) {
  RestRequest rr;
  if (rest_ == nullptr || rest_hard_stopped_ ||
      !encoder_->encode_rest_executions(q.start_ms, q.end_ms, kExecPageLimit, q.page, rr))
    return false;
  const std::string headers = encoder_->rest_headers(rr, venue_time_ms());
  std::weak_ptr<int> alive = alive_;
  const bool queued =
      rest_->request("GET", rr.target(), headers, {}, [this, alive, q](const net::HttpResponse& r) {
        if (alive.expired() || !exec_replay_.expects(q)) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        if (!r.ok()) {
          ++stats_.rest_errors;
          ++stats_.execution_query_errors;
          FASTMM_LOG_ERROR(
              "{}: GET execution/list failed: status={} err={}; this reconciliation cannot book "
              "the fills the private stream missed",
              cfg_.name,
              r.status,
              net::to_string(r.error));
          exec_replay_.failed(q);
          return;
        }
        ReplayPage<ExecRow> page;
        const PaddedJson padded(r.body);
        const ParseStatus st =
            decoder_->decode_executions(padded.view(), page.next, [&](const ExecutionRecord& e) {
              const bool funding =
                  e.exec_type == "Funding" && cfg_.category == BybitCategory::Linear;
              ExecRow row{symbols_->find(id_, e.symbol),
                          std::string(e.exec_id),
                          std::string(e.order_id),
                          std::string(e.order_link_id),
                          std::string(e.exec_price),
                          std::string(e.exec_qty),
                          std::string(e.exec_fee),
                          std::string(e.fee_currency),
                          std::string(e.fee_rate),
                          e.exec_time_ms,
                          e.side == "Sell" ? Side::Sell : Side::Buy,
                          e.is_maker,
                          e.exec_type == "Trade",
                          funding};
              std::string key = funding ? std::string(kFundingIdPrefix) + row.exec_id : row.exec_id;
              page.rows.push_back({e.exec_time_ms, 0, std::move(key), std::move(row)});
            });
        if (st != ParseStatus::Ok) {
          ++stats_.rest_errors;
          ++stats_.execution_query_errors;
          FASTMM_LOG_ERROR("{}: execution/list reply rejected ({}); its executions are not booked",
                           cfg_.name,
                           st == ParseStatus::Error ? "retCode != 0" : "malformed");
          exec_replay_.failed(q);
          return;
        }
        page.more = !page.next.empty();
        exec_replay_.answer(q, std::move(page));
      });
  if (!queued) {
    ++stats_.execution_query_errors;
    FASTMM_LOG_ERROR("{}: no room to ask for the account's executions", cfg_.name);
  }
  return queued;
}

bool BybitVenue::emit_execution(const ExecRow& e) {
  if (!e.inst.valid() || (!e.trade && !e.funding)) return false;  // not ours, or not a fill
  const Instrument& in = instruments_->get(e.inst);
  if (e.funding) {
    const auto fee = parse_notional(e.fee);
    if (!fee) {
      FASTMM_LOG_WARN("{}: funding {} has an unreadable execFee", cfg_.name, e.exec_id);
      return false;
    }
    emit_funding(*order_sink_,
                 id_,
                 e.inst,
                 e.exec_id,
                 Notional{} - *fee,
                 e.fee_currency.empty() ? in.settlement_ccy() : std::string_view(e.fee_currency),
                 e.time_ms,
                 /*replayed=*/true);
    ++stats_.order_events;
    ++stats_.funding_fetched;
    return true;
  }
  const auto px = parse_price(e.price);
  const auto qty = parse_qty(e.qty);
  if (!px || !qty) {
    FASTMM_LOG_WARN("{}: execution {} has an unreadable price or quantity", cfg_.name, e.exec_id);
    return false;
  }
  Notional fee{};
  if (!e.fee.empty()) {
    if (const auto f = parse_notional(e.fee)) fee = *f;
  }
  ClientOrderId cl{};
  if (const auto id = decode_cl_ord_id(e.order_link_id)) cl = current_id(*id);
  emit_replayed_fill(*order_sink_,
                     id_,
                     e.inst,
                     cl,
                     e.order_id,
                     e.exec_id,
                     e.side,
                     *px,
                     *qty,
                     fee,
                     fee_asset_of(in,
                                  fee,
                                  e.fee_currency,
                                  e.fee_rate,
                                  e.side,
                                  e.maker,
                                  cfg_.category == BybitCategory::Linear),
                     e.maker ? Liquidity::Maker : Liquidity::Taker,
                     e.time_ms);
  ++stats_.order_events;
  ++stats_.executions_fetched;
  // Not added to positions_[].tracked: most replayed rows are fills the stream already delivered,
  // which the OMS drops. A reconciliation resets `tracked` to the venue's position, and a periodic
  // replay that booked a missed fill ends in one correction to the same value.
  return true;
}

void BybitVenue::request_server_time() {
  if (rest_ == nullptr || time_request_pending_ || rest_hard_stopped_) return;
  time_request_pending_ = true;
  std::weak_ptr<int> alive = alive_;
  const bool queued =
      rest_->request("GET", "/v5/market/time", {}, {}, [this, alive](const net::HttpResponse& r) {
        if (alive.expired()) return;
        time_request_pending_ = false;
        ++stats_.rest_requests;
        if (!r.ok()) {
          ++stats_.rest_errors;
          return;
        }
        std::int64_t server_ms = 0;
        if (!decode_server_time(r.body, server_ms).empty()) return;
        const std::int64_t local_recv_ms = wall_now().ns / kNsPerMs;
        const std::int64_t offset = server_ms - local_recv_ms;  // see load_reference_data()
        clock_offset_ms_.store(offset);
        clock_sync_ns_ = now_ns();
        clock_resync_wanted_ = false;
        stats_.clock_offset_ms = offset;
        if (offset > 1000 || offset < -1000)
          FASTMM_LOG_WARN("{}: clock offset to venue is {} ms (recv_window {} ms)",
                          cfg_.name,
                          offset,
                          cfg_.recv_window_ms);
      });
  if (!queued) time_request_pending_ = false;
}

void BybitVenue::cancel_all_async() {
  // No rest_hard_stopped_ check: cancelling is what a hard stop asks for.
  if (rest_ == nullptr || !signer_.usable()) return;
  for (InstrumentId id : subscribed_) {
    RestRequest rr;
    if (!encoder_->encode_rest_cancel_all(symbols_->venue_symbol(id), rr)) continue;
    const std::string headers = encoder_->rest_headers(rr, venue_time_ms());
    std::weak_ptr<int> alive = alive_;
    // Then the snapshot after the last reply ends what the cancel took out (ReconcileDriver).
    // Counted first: a reply can come before request() returns.
    const CancelAllTicket ticket = reconcile_.cancel_all_sent();
    const bool queued = rest_->request(
        "POST",
        rr.target(),
        headers,
        rr.body,
        [this, alive, id, ticket](const net::HttpResponse& r) {
          if (alive.expired()) return;
          reconcile_.cancel_all_answered(ticket);
          if (r.error == net::NetError::Canceled) return;
          ++stats_.rest_requests;
          note_rate_headers(r);
          int code = -1;
          std::string msg;
          if (!r.ok() || !decode_envelope(r.body, code, msg) || code != 0) {
            ++stats_.rest_errors;
            FASTMM_LOG_ERROR("{}: cancel-all for {} failed: status={} retCode={} {}",
                             cfg_.name,
                             symbols_->venue_symbol(id),
                             r.status,
                             code,
                             msg);
          }
        },
        RestLane::Orders);
    if (!queued) reconcile_.cancel_all_answered(ticket);
  }
}

bool BybitVenue::cancel_all() {
  if (cfg_.dry_run || !signer_.usable() || symbols_ == nullptr || encoder_ == nullptr) return true;
  BlockingRetry retry;
  // retCode 10006 "Too many visits" comes inside a 200: waited out like a 429.
  retry.rate_limited = [](const HttpReply& r) {
    int code = -1;
    std::string msg;
    return decode_envelope(r.body, code, msg) && code == 10006;
  };
  BlockingControl control(cfg_, retry);
  return control.per_target(
      "kill-switch cancel-all",
      std::span<const InstrumentId>(subscribed_),
      [&](InstrumentId id) { return symbols_->venue_symbol(id); },
      [&](InstrumentId id, BlockingRequest& q) {
        RestRequest rr;
        if (!encoder_->encode_rest_cancel_all(symbols_->venue_symbol(id), rr)) return false;
        q.method = "POST";
        q.target = rr.target();
        q.headers = encoder_->rest_headers(rr, venue_time_ms());
        q.body = rr.body;
        return true;
      },
      // retCode 0 with an empty list when nothing was open.
      [](const HttpReply& reply, std::string& why) {
        int code = -1;
        std::string msg;
        if (reply.ok() && decode_envelope(reply.body, code, msg) && code == 0) return true;
        if (code != -1) why = fmt::format("retCode={} {}", code, msg);
        return false;
      });
}

// ---- housekeeping -----------------------------------------------------------------------------

void BybitVenue::on_timer(std::int64_t now) {
  if (!connected_) return;
  md_feed_->on_timer(now);
  if (now - last_ping_ns_ >= static_cast<std::int64_t>(cfg_.ping_interval_ms) * kNsPerMs) {
    last_ping_ns_ = now;
    const std::size_t n = BybitOrderEncoder::encode_ping("ping", request_buf_);
    const std::string_view ping(request_buf_, n);
    if (md_conn_.is_live()) static_cast<void>(md_conn_.send_text(ping));
    if (private_conn_.is_live()) static_cast<void>(private_conn_.send_text(ping));
    if (trade_conn_.is_live()) static_cast<void>(trade_conn_.send_text(ping));
  }
  if (clock_resync_wanted_ || now - clock_sync_ns_ >= kClockResyncNs) request_server_time();
  reconcile_.on_timer(now);
  // The execution replay: a retry 5 s after an incomplete one (the next reconnect may be hours
  // away), and one a minute while all is well, which keeps the watermark within what the OMS can
  // deduplicate and books a fill the private stream dropped without disconnecting.
  exec_replay_.on_timer(now);
  if (cfg_.category == BybitCategory::Linear) check_positions(now);
  shadow_overflow_.check(cfg_.name, shadows_.size(), decltype(shadows_)::kMaxSize);
  publish_status();
  raw_md_.flush();
  raw_private_.flush();
  raw_trade_.flush();
  if (reactor_ != nullptr && housekeeping_timer_ == net::kInvalidTimer) {
    std::weak_ptr<int> alive = alive_;
    housekeeping_timer_ = reactor_->add_timer_after(kHousekeepingNs, [this, alive] {
      if (alive.expired()) return;
      housekeeping_timer_ = net::kInvalidTimer;
      on_timer(now_ns());
    });
  }
}

void BybitVenue::note_fill(const OrderFillMsg& f) noexcept {
  if (cfg_.category != BybitCategory::Linear || f.hdr.instrument.value >= positions_.size()) return;
  PositionCheck& p = positions_[f.hdr.instrument.value];
  p.tracked = f.side == Side::Buy ? p.tracked + f.qty : p.tracked - f.qty;
  p.last_event_ns = now_ns();
}

void BybitVenue::check_positions(std::int64_t now) {
  if (order_sink_ == nullptr || reconcile_.busy() || exec_replay_.active()) return;
  for (InstrumentId id : subscribed_) {
    PositionCheck& p = positions_[id.value];
    if (!p.pending || now - p.last_event_ns < kPositionSettleNs) continue;
    p.pending = false;
    if (p.venue == p.tracked) continue;
    FASTMM_LOG_WARN(
        "{}: {} position {} from the position topic differs from the fills ({}); correcting the "
        "engine",
        cfg_.name,
        symbols_->venue_symbol(id),
        p.venue,
        p.tracked);
    PositionUpdateMsg m{};
    init_header(m, EventType::PositionUpdate, id, id_);
    m.qty = p.venue;
    m.avg_px = p.venue_avg;
    m.hdr.recv_ts = wall_now();
    m.hdr.t0_cycles = rdtscp();
    static_cast<void>(order_sink_->push(m.hdr));
    ++stats_.order_events;
    p.tracked = p.venue;
  }
}

void BybitVenue::publish_status() noexcept {
  stats_.shadows = shadows_.size();
  stats_.shadows_refused = shadow_overflow_.count();
  stats_.shadows_swept = reconcile_.shadows_swept();
  stats_.execution_queries = exec_replay_.replays();
  stats_.books_synced = md_feed_ ? md_feed_->synced_count() : 0;
  stats_.resyncs = md_feed_ ? md_feed_->resync_count() : 0;
  stats_.md_dropped = md_feed_ ? md_feed_->stats().dropped : 0;
  stats_.rate_limit_cooldowns = rate_.cooldowns();
  stats_.clock_offset_ms = clock_offset_ms_.load(std::memory_order_relaxed);
  wire_.summarize(tsc_calibration(),
                  now_ns(),
                  stats_.wire_tick_to_trade,
                  stats_.order_encode,
                  stats_.order_send,
                  stats_.wire_1m,
                  stats_.wire_1h);
  published_.store(stats_);
  budget_pub_.store(budget_of(rate_, now_ns(), orders_taken_));
}

VenueStatus BybitVenue::status() const noexcept {
  return load_published_status(published_);
}

// ---- config ---------------------------------------------------------------------------------

BybitVenueConfig make_bybit_config(const VenueSection& v, bool dry_run) {
  BybitVenueConfig c;
  c.name = v.name;
  c.ws_public_url = v.ws_url;
  c.ws_trade_url = v.ws_api_url;
  c.rest_url = v.rest_url;
  c.recv_window_ms = v.recv_window_ms > 0 ? v.recv_window_ms : kDefaultRecvWindowMs;
  c.insecure_tls = v.insecure_tls;
  c.ca_file = v.ca_file;
  c.supports_replace = v.supports_replace;
  c.dry_run = dry_run;
  c.credentials.api_key = v.api_key;
  c.credentials.secret.value = v.api_secret;
  const VenueExtras x(v.extra);
  auto extra = [&](const char* key) { return x.get(key); };
  const auto category = parse_category(extra("category"));
  if (!category)
    throw std::invalid_argument(
        fmt::format("[venues.{}] category = \"{}\": expected \"spot\" or \"linear\"",
                    v.name,
                    extra("category")));
  c.category = *category;
  auto extra_bool = [&](const char* key, bool def) { return x.flag(key, def); };
  auto extra_int = [&](const char* key, std::int64_t def) { return x.integer(key, def); };
  c.ws_private_url = extra("ws_private_url");
  if (c.ws_private_url.empty()) c.ws_private_url = with_path(c.ws_public_url, "/v5/private");
  if (c.ws_trade_url.empty()) c.ws_trade_url = with_path(c.ws_public_url, "/v5/trade");
  if (extra("order_api") == "rest") c.ws_order_api = false;
  c.depth = static_cast<int>(std::clamp<std::int64_t>(extra_int("depth", 50), 1, 1000));
  c.stale_ms =
      static_cast<std::uint32_t>(std::max<std::int64_t>(0, extra_int("stale_ms", c.stale_ms)));
  c.dead_ms =
      static_cast<std::uint32_t>(std::max<std::int64_t>(0, extra_int("dead_ms", c.dead_ms)));
  check_liveness(v.name, c.stale_ms, c.dead_ms);
  c.ping_interval_ms = static_cast<std::uint32_t>(
      std::max<std::int64_t>(1000, extra_int("ping_interval_ms", c.ping_interval_ms)));
  c.orders_per_second = static_cast<std::uint32_t>(
      std::max<std::int64_t>(0, extra_int("orders_per_second", c.orders_per_second)));
  c.position_from_wallet = extra_bool("position_from_wallet", false);
  c.position_from_stream = extra_bool("position_from_stream", true);
  c.allow_offline_reference_data = extra_bool("allow_offline_reference_data", false);
  c.cancel_on_order_channel_loss = extra_bool("cancel_on_order_channel_loss", true);
  // 0 = off; anything else is clamped to the [3, 300] s the venue accepts.
  const std::int64_t dcp = extra_int("dead_mans_switch_s", c.dead_mans_switch_s);
  c.dead_mans_switch_s =
      dcp <= 0 ? 0
               : static_cast<int>(std::clamp<std::int64_t>(dcp, kMinDcpWindowS, kMaxDcpWindowS));
  c.emit_ack_from_response = extra_bool("emit_ack_from_response", true);
  return c;
}

}  // namespace fastmm::venues::bybit
