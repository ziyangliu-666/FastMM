#include "fastmm/venues/binance/binance_venue.hpp"

#include "fastmm/venues/binance/binance_rest_decoder.hpp"
#include "fastmm/venues/binance/binance_trade_history.hpp"
#include "fastmm/venues/blocking_control.hpp"
#include "fastmm/venues/blocking_http.hpp"
#include "fastmm/venues/connector_common.hpp"
#include "fastmm/venues/decimal.hpp"
#include "fastmm/venues/md_copy.hpp"
#include "fastmm/venues/order_events.hpp"
#include "fastmm/venues/padded_json.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <thread>

namespace fastmm::venues::binance {

namespace {

constexpr std::int64_t kNsPerMs = 1'000'000;
constexpr std::int64_t kListenKeyKeepaliveNs = 30LL * 60 * 1'000'000'000;  // every 30 min
constexpr std::int64_t kClockResyncNs = 30LL * 60 * 1'000'000'000;
constexpr std::int64_t kHousekeepingNs = 1'000'000'000;
constexpr std::int64_t kDefaultCooldownNs = 10'000'000'000;
// An IP ban that names no end: Binance's shortest ("from 2 minutes to 3 days"); the next 418 after
// it extends it.
constexpr std::int64_t kDefaultBanNs = 120'000'000'000;
constexpr std::int64_t kLogonRetryNs = 2'000'000'000;
// rest-api.md "Account trade list": limit max 1000, and "the time between startTime and endTime
// can't be longer than 24 hours". The history itself is not limited.
constexpr int kMyTradesLimit = 1000;
constexpr std::int64_t kMyTradesWindowMs = 24LL * 3600 * 1000;
constexpr std::size_t kMyTradesMaxPages = 10;  // per symbol and replay (weight 20 each)
constexpr std::uint32_t kMyTradesWeight = 20;
// Every symbol's myTrades at least this often (ReplayLimits::full_ns), whatever its executions:
// 85 symbols on 5 accounts of one IP cost 280 of its 6000 weight a minute.
constexpr std::int64_t kMyTradesFullReadNs = 30LL * 60 * 1'000'000'000;
// How long a blocking start-up request waits for its weight (wait_for_weight): a window and some.
constexpr std::int64_t kStartupWaitNs = 65'000'000'000;
// rules_refresh_s below this is refused: each read weighs 20.
constexpr std::int64_t kMinRulesRefreshS = 10;
// rest-api.md "Order book" weight by limit: 1-100:5, 101-500:25, 501-1000:50, 1001-5000:250.
std::uint32_t depth_weight(int limit) noexcept {
  if (limit <= 100) return 5;
  if (limit <= 500) return 25;
  if (limit <= 1000) return 50;
  return 250;
}

}  // namespace

// ---- construction ---------------------------------------------------------------------------

BinanceVenue::BinanceVenue(VenueId id, BinanceVenueConfig cfg)
    : id_(id),
      cfg_(std::move(cfg)),
      md_venue_(cfg_.pool_of.valid() ? cfg_.pool_of : id),
      signer_(cfg_.credentials),
      rate_(cfg_.rate_threshold) {
  rate_.set_order_threshold(cfg_.order_rate_threshold);
  rules_.configure(cfg_.rules_refresh_ns);
  // Binance counts request weight per IP: the accounts of a pool that leave from one address
  // (source_ip / source_interface, or none) spend one window.
  if (cfg_.share_ip_weight)
    rate_.share_ip(
        shared_rate(ip_weight_key("binance_spot", cfg_.rest_url, net::source_label(cfg_.source))));
  if (cfg_.user_stream == UserStreamMode::Auto)
    cfg_.user_stream = signer_.usable() ? UserStreamMode::WsApi : UserStreamMode::None;
  if (cfg_.dry_run) cfg_.user_stream = UserStreamMode::None;
  std::memset(scratch_, 0, sizeof scratch_);
  ReplayLimits limits;
  limits.window_ms = kMyTradesWindowMs;
  limits.page_rows = kMyTradesLimit;
  limits.max_pages = kMyTradesMaxPages;
  limits.full_ns = kMyTradesFullReadNs;
  exec_replay_.setup(
      cfg_.name,
      "execution(s)",
      limits,
      {[this] { return exec_ready(); },
       [this] { return venue_time_ms(); },
       [this](const ReplayQuery& q) { return query_executions(q); },
       [this](bool complete) { reconcile_.replay_done(complete); },
       [this](const ReplayLookup& l) { return lookup_order(l); },
       [this] {
         return replay_room() &&
                rate_.can_send(kMyTradesWeight, now_ns(), false, RateLimiter::kBulkShare);
       },
       // A replay reads the instruments with signs of an execution since their watermark, and
       // the others once in kMyTradesFullReadNs.
       [this](std::size_t stream, std::int64_t since_ms) {
         return executed_since(stream, since_ms);
       }},
      [this](std::size_t stream, const MyTradeRow& t) { return emit_execution(stream, t); },
      [this](std::size_t, const MyTradeRow& t) {
        return t.order_id > 0 && order_ids_.find(static_cast<std::uint64_t>(t.order_id)) == nullptr
                   ? std::string(IdText(t.order_id).view())
                   : std::string{};
      });
  audit_.setup(cfg_.name,
               limits,
               {[this] { return exec_ready(); },
                [this] { return venue_time_ms(); },
                [this](const ReplayQuery& q) { return query_executions(q, /*audit=*/true); },
                {},
                {},
                [this] {
                  return replay_room() &&
                         rate_.can_send(kMyTradesWeight, now_ns(), false, RateLimiter::kBulkShare);
                },
                // The instruments with executions in the audit's window.
                [this](std::size_t stream, std::int64_t since_ms) {
                  return executed_since(stream, since_ms);
                }},
               [this](std::size_t stream, const MyTradeRow& t, AuditFill& out) {
                 return audit_row(stream, t, out);
               });
}

BinanceVenue::~BinanceVenue() {
  if (housekeeping_timer_ != net::kInvalidTimer && reactor_ != nullptr)
    reactor_->cancel_timer(housekeeping_timer_);
}

VenueCaps BinanceVenue::caps() const noexcept {
  VenueCaps c;
  c.supports_replace = cfg_.supports_replace;
  c.supports_post_only = true;
  c.ws_order_entry = cfg_.ws_order_api;
  c.user_stream = cfg_.user_stream != UserStreamMode::None;
  c.internal_transfer = !cfg_.dry_run && cfg_.transfer.usable();
  c.listing = true;
  c.discovery = true;
  return c;
}

TransferResult BinanceVenue::transfer(const TransferRequest& req) {
  if (!caps().internal_transfer) return Venue::transfer(req);
  TransferClient client(cfg_.transfer);  // per call: any thread
  return client.transfer(req);
}

TransferResult BinanceVenue::transfer_status(const TransferRequest& req) {
  if (!caps().internal_transfer) return Venue::transfer_status(req);
  TransferClient client(cfg_.transfer);
  return client.status(req);
}

std::int64_t BinanceVenue::venue_time_ms() const noexcept {
  return wall_now().ns / kNsPerMs + clock_offset_ms_;
}

std::string BinanceVenue::api_headers() const {
  return signer_.usable() ? api_key_header(signer_.api_key()) : std::string{};
}

InstrumentId BinanceVenue::instrument_of(std::string_view symbol) const noexcept {
  return symbols_ != nullptr ? symbols_->find(md_venue_, symbol) : InstrumentId::invalid();
}

net::ConnectionConfig BinanceVenue::ws_config(const std::string& url, bool manual_subscribe) const {
  net::ConnectionConfig c;
  c.url = url;
  c.tls.ca_file = cfg_.ca_file;
  c.source = cfg_.source;
  c.select_endpoint = cfg_.select_endpoint;
  c.tls.insecure = cfg_.insecure_tls;
  c.stale_ms = cfg_.stale_ms;
  // Binance sends a WebSocket ping every 20 s (web-socket-streams.md / web-socket-api.md
  // "General WSS information"); any dead threshold must exceed that or a quiet symbol would
  // reconnect in a loop. Pings count as receive activity in net::Connection.
  c.dead_ms = std::max<std::uint32_t>(cfg_.dead_ms, 45'000);
  c.backoff = cfg_.backoff;
  c.max_lifetime_ms = cfg_.max_lifetime_ms;
  c.manual_subscribe = manual_subscribe;
  return c;
}

// ---- reference data (blocking, main thread) -------------------------------------------------

Result<void, std::string> BinanceVenue::load_reference_data(InstrumentTable& instruments) {
  // A pool member loads the primary's symbols too: the same filters, and its own rate limits and
  // clock offset come with them.
  std::vector<Instrument*> mine;
  for (const Instrument& inst : instruments) {
    if (inst.venue == md_venue_) mine.push_back(&instruments.get(inst.id));
  }
  if (mine.empty()) return {};
  // GET /api/v3/exchangeInfo?symbols=["BTCUSDT","ETHUSDT"] (rest-api.md "Exchange
  // information"); the array is percent-encoded in the query.
  std::string list = "[";
  for (std::size_t i = 0; i < mine.size(); ++i) {
    if (i > 0) list += ',';
    list += '"';
    list += mine[i]->symbol.view();
    list += '"';
  }
  list += ']';
  char enc[2048];
  const std::size_t n = net::percent_encode(list, enc);
  if (n == 0) return fail(std::string("exchangeInfo: symbol list too long"));
  const std::string target = "/api/v3/exchangeInfo?symbols=" + std::string(enc, n);
  rules_target_ = target;

  BlockingHttpOptions opts;
  opts.ca_file = cfg_.ca_file;
  opts.source = cfg_.source;
  opts.select_endpoint = cfg_.select_endpoint;
  opts.insecure_tls = cfg_.insecure_tls;
  opts.timeout_ms = cfg_.http_timeout_ms;
  HttpReply reply;
  try {
    BlockingHttp http(cfg_.rest_url, opts);
    reply = http.get(target);
  } catch (const std::exception& e) {
    reply.error = e.what();
  }
  if (!reply.ok()) {
    const std::string why = reply.error.empty()
                                ? fmt::format("HTTP {} {}", reply.status, reply.body.substr(0, 200))
                                : reply.error;
    if (!cfg_.allow_offline_reference_data)
      return fail(fmt::format("{}: exchangeInfo failed: {}", cfg_.name, why));
    FASTMM_LOG_WARN("{}: exchangeInfo failed ({}); keeping configured tick/lot", cfg_.name, why);
    // The configuration's rules until a later read gives the venue's.
    for (Instrument* inst : mine) rules_.seed(inst->id, rules_of(*inst));
    return {};
  }
  ExchangeInfo info;
  if (const std::string err = decode_exchange_info(reply.body, info); !err.empty())
    return fail(fmt::format("{}: {}", cfg_.name, err));
  for (Instrument* inst : mine) {
    const SymbolFilters* f = nullptr;
    for (const SymbolFilters& s : info.symbols) {
      if (iequals_symbol(s.symbol, inst->symbol.view())) f = &s;
    }
    if (f == nullptr)
      return fail(fmt::format("{}: symbol {} not in exchangeInfo", cfg_.name, inst->symbol.view()));
    if (!f->tick.is_positive() || !f->step.is_positive())
      return fail(fmt::format("{}: {} has invalid tick/step", cfg_.name, inst->symbol.view()));
    // fastmm-live compares these with the configuration ([venues.<name>] rules_mismatch).
    inst->tick = f->tick;
    inst->lot = f->step;
    inst->min_qty = f->min_qty.is_positive() ? f->min_qty : f->step;
    inst->max_qty = f->max_qty;
    inst->min_notional = f->min_notional;
    inst->max_notional = f->max_notional;
    // Not trading now: the engine sends it nothing until a later read finds it trading.
    inst->status = trading_status(f->status);
    if (!inst->trading())
      FASTMM_LOG_ERROR("{}: {} status is {}: nothing is sent for it until it trades",
                       cfg_.name,
                       inst->symbol.view(),
                       f->status);
    rules_.seed(inst->id, rules_of(*inst));
    rules_.read_at(now_ns());
    if (!f->post_only_allowed)
      FASTMM_LOG_WARN(
          "{}: {} does not allow LIMIT_MAKER (post-only)", cfg_.name, inst->symbol.view());
  }
  for (const RateLimitRule& r : info.rate_limits) {
    if (r.type == "REQUEST_WEIGHT") {
      rate_.add_weight_bucket(static_cast<std::uint32_t>(r.limit), r.window_ns());
    } else if (r.type == "ORDERS") {
      rate_.add_order_bucket(static_cast<std::uint32_t>(r.limit), r.window_ns());
    }
  }
  if (info.server_time_ms != 0) {
    clock_offset_ms_ = info.server_time_ms - wall_now().ns / kNsPerMs;
    clock_sync_ns_ = now_ns();
    align_rate_windows();
    stats_.clock_offset_ms = clock_offset_ms_;
    publish_status();  // the offset is known before the venue connects (fastmm-gateway reads it)
    if (clock_offset_ms_ > 1000 || clock_offset_ms_ < -1000)
      FASTMM_LOG_WARN("{}: clock offset to venue is {} ms", cfg_.name, clock_offset_ms_.load());
  }
  const std::string_view w = reply.header("x-mbx-used-weight-1m");
  if (!w.empty()) {
    if (const auto used = parse_int64(w)) rate_.on_headers(*used, -1, now_ns());
  }
  FASTMM_LOG_INFO("{}: reference data loaded for {} symbols ({} rate limit rules)",
                  cfg_.name,
                  mine.size(),
                  info.rate_limits.size());
  return {};
}

// GET /api/v3/exchangeInfo for the session's symbols, as load_reference_data() read them (weight
// 20), on the REST connection; the reply goes through on_rules_reply(). A pool member reads them
// for its own cancel-all and reports nothing: the primary does. After the batch was refused with
// -1121 (a symbol the venue no longer lists, which makes it answer for none), the reads are
// GET /api/v3/exchangeInfo?symbol=<one> for each instrument in turn, as the rate limiter's bulk
// share allows, until the symbols it refuses are known; the batch then goes on without them.
bool BinanceVenue::refresh_rules() {
  constexpr std::uint32_t kExchangeInfoWeight = 20;
  const std::int64_t now = now_ns();
  if (rest_ == nullptr || rest_banned() || rules_.in_flight()) return false;
  const InstrumentId probed = rules_probe_.empty() ? InstrumentId{} : rules_probe_.back();
  std::string target;
  if (probed.valid()) {
    if (instruments_ == nullptr || !instruments_->contains(probed)) {
      rules_probe_.pop_back();
      return false;
    }
    target = "/api/v3/exchangeInfo?symbol=" + std::string(instruments_->get(probed).symbol.view());
  } else {
    if (rules_target_.empty()) return false;
    target = rules_target_;
  }
  if (!rate_.can_send(kExchangeInfoWeight, now, false, RateLimiter::kBulkShare)) return false;
  rules_.started(now);
  std::weak_ptr<int> alive = alive_;
  const bool queued =
      rest_->request("GET", target, {}, {}, [this, alive, probed](const net::HttpResponse& r) {
        if (alive.expired()) return;
        rules_.finished();
        if (r.error == net::NetError::Canceled) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        on_rules_reply(r, probed);
      });
  if (!queued) {
    rules_.finished();
    return false;
  }
  rate_.on_bulk_sent(kExchangeInfoWeight, now);
  return true;
}

void BinanceVenue::build_rules_target() {
  rules_target_.clear();
  if (instruments_ == nullptr) return;
  std::string list = "[";
  std::size_t n = 0;
  for (const Instrument& inst : *instruments_) {
    if (inst.venue != md_venue_ || !rules_.seeded(inst.id) || delisted_[inst.id.value]) continue;
    if (n++ > 0) list += ',';
    list += '"';
    list += inst.symbol.view();
    list += '"';
  }
  list += ']';
  if (n == 0) return;
  char enc[2048];
  const std::size_t len = net::percent_encode(list, enc);
  if (len != 0) rules_target_ = "/api/v3/exchangeInfo?symbols=" + std::string(enc, len);
}

void BinanceVenue::on_rules_reply(const net::HttpResponse& r, InstrumentId probed) {
  // -1121 Invalid symbol: on the batch, one of its symbols is listed no more and the venue answers
  // for none of them; on a one-symbol read, that symbol is the one.
  constexpr int kInvalidSymbol = -1121;
  if (!r.ok()) {
    ++stats_.rest_errors;
    int code = 0;
    std::string msg;
    static_cast<void>(decode_rest_error(r.body, code, msg));
    if (code == kInvalidSymbol && probed.valid()) {
      rules_probe_.pop_back();
      delisted_[probed.value] = true;
      VenueRules v = rules_.last(probed);
      v.status = TradingStatus::Closed;
      const bool changed =
          rules_.update(pool_member() ? nullptr : order_sink_, md_venue_, probed, v);
      FASTMM_LOG_ERROR("{}: {} is not listed on the venue ({}): closed{}",
                       cfg_.name,
                       instruments_->get(probed).symbol.view(),
                       msg,
                       changed ? "" : " already");
      if (rules_probe_.empty()) build_rules_target();
      return;
    }
    if (code == kInvalidSymbol && !probed.valid() && rules_probe_.empty() &&
        instruments_ != nullptr) {
      for (const Instrument& inst : *instruments_) {
        if (inst.venue == md_venue_ && rules_.seeded(inst.id) && !delisted_[inst.id.value])
          rules_probe_.push_back(inst.id);
      }
      FASTMM_LOG_WARN(
          "{}: exchangeInfo refused the session's symbols ({} {}); reading the {} of them one by "
          "one to find the one the venue no longer lists",
          cfg_.name,
          code,
          msg,
          rules_probe_.size());
      return;
    }
    // Anything else: the rules stay as they were. A search for a delisted symbol stops; the next
    // periodic batch read starts it again if the venue still refuses the batch.
    if (probed.valid()) rules_probe_.clear();
    FASTMM_LOG_WARN("{}: exchangeInfo failed: status={} code={} {}; the rules stay as they were",
                    cfg_.name,
                    r.status,
                    code,
                    msg);
    return;
  }
  ExchangeInfo info;
  if (const std::string err = decode_exchange_info(r.body, info); !err.empty()) {
    ++stats_.rest_errors;
    FASTMM_LOG_WARN("{}: exchangeInfo: {}; the rules stay as they were", cfg_.name, err);
    return;
  }
  apply_rules(info, probed);
  if (probed.valid()) {
    rules_probe_.pop_back();
    if (rules_probe_.empty()) build_rules_target();
  }
}

void BinanceVenue::apply_rules(const ExchangeInfo& info, InstrumentId only) {
  if (instruments_ == nullptr) return;
  EventSink* sink = pool_member() ? nullptr : order_sink_;
  for (const Instrument& inst : *instruments_) {
    if (inst.venue != md_venue_ || !rules_.seeded(inst.id) || delisted_[inst.id.value]) continue;
    if (only.valid() && inst.id != only) continue;
    const SymbolFilters* f = nullptr;
    for (const SymbolFilters& sf : info.symbols) {
      if (iequals_symbol(sf.symbol, inst.symbol.view())) f = &sf;
    }
    const VenueRules before = rules_.last(inst.id);
    VenueRules v = before;
    if (f == nullptr) {
      v.status = TradingStatus::Closed;  // asked for and not listed
    } else {
      v.tick = f->tick;
      v.lot = f->step;
      v.min_qty = f->min_qty.is_positive() ? f->min_qty : f->step;
      v.max_qty = f->max_qty;
      v.min_notional = f->min_notional;
      v.max_notional = f->max_notional;
      v.status = trading_status(f->status);
    }
    if (rules_.update(sink, md_venue_, inst.id, v) == 0) continue;
    const VenueRules& now = rules_.last(inst.id);
    FASTMM_LOG_WARN(
        "{}: {} rules changed on the venue: tick {} -> {}, lot {} -> {}, min_qty {} -> {}, "
        "min_notional {} -> {}, {} -> {}",
        cfg_.name,
        inst.symbol.view(),
        before.tick,
        now.tick,
        before.lot,
        now.lot,
        before.min_qty,
        now.min_qty,
        before.min_notional,
        now.min_notional,
        to_string(before.status),
        to_string(now.status));
  }
}

// GET /api/v3/account/commission for every instrument of this venue (weight 20 each), signed like
// every account request (HMAC or Ed25519). Fails when the connector has no credentials to sign
// with: the operator asked for the account's rates and would otherwise quote on the config's.
Result<std::vector<VenueFee>, std::string> BinanceVenue::account_fees(
    const InstrumentTable& instruments) {
  std::vector<VenueFee> out;
  if (!cfg_.fetch_fees) return out;
  if (!signer_.usable())
    return fail(fmt::format(
        "{}: fetch_fees needs api_key and a secret or Ed25519 key to sign the request", cfg_.name));
  SymbolTable symbols;
  BlockingHttpOptions opts;
  opts.ca_file = cfg_.ca_file;
  opts.source = cfg_.source;
  opts.select_endpoint = cfg_.select_endpoint;
  opts.insecure_tls = cfg_.insecure_tls;
  opts.timeout_ms = cfg_.http_timeout_ms;
  try {
    BlockingHttp http(cfg_.rest_url, opts);
    BinanceOrderEncoder enc(signer_, symbols, cfg_.recv_window_ms);
    for (const Instrument& inst : instruments) {
      if (inst.venue != id_) continue;
      RestRequest rr;
      if (!enc.encode_rest_commission(inst.symbol.view(), venue_time_ms(), rr))
        return fail(fmt::format(
            "{}: cannot sign account/commission for {}", cfg_.name, inst.symbol.view()));
      // One per symbol, before the connections open: within the bulk share of the weight.
      wait_for_weight(rate_, rr.weight, now_ns(), kStartupWaitNs, [](std::int64_t ns) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
      });
      const HttpReply reply = http.request(
          "GET", std::string(rr.path) + "?" + std::string(rr.query.view()), api_headers());
      rate_.on_bulk_sent(rr.weight, now_ns());
      if (!reply.ok())
        return fail(fmt::format(
            "{}: account/commission for {} failed: {}",
            cfg_.name,
            inst.symbol.view(),
            reply.error.empty() ? fmt::format("HTTP {} {}", reply.status, reply.body.substr(0, 200))
                                : reply.error));
      CommissionRates c;
      if (const std::string err = decode_commission(reply.body, c); !err.empty())
        return fail(fmt::format("{}: {}: {}", cfg_.name, inst.symbol.view(), err));
      if (c.side_dependent)
        FASTMM_LOG_WARN("{}: {} charges buyers and sellers differently; the larger rate is used",
                        cfg_.name,
                        inst.symbol.view());
      out.push_back({inst.id, c.rates});
    }
  } catch (const std::exception& e) {
    return fail(fmt::format("{}: account/commission: {}", cfg_.name, std::string_view(e.what())));
  }
  return out;
}

// ---- wiring ---------------------------------------------------------------------------------

void BinanceVenue::attach(const SymbolTable& symbols,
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
      std::make_unique<BinanceMdFeed>(symbols,
                                      id_,
                                      md_sink,
                                      SnapshotRequester{&BinanceVenue::snapshot_requester, this},
                                      cfg_.min_snapshot_interval_ns,
                                      cfg_.md_format);
  md_feed_->set_log_name(cfg_.name);
  user_parser_ = std::make_unique<BinanceUserParser>(symbols, instruments, id_);
  user_parser_->set_symbol_venue(md_venue_);
  encoder_ = std::make_unique<BinanceOrderEncoder>(signer_, symbols, cfg_.recv_window_ms);
  ws_api_decoder_ = std::make_unique<BinanceWsApiDecoder>();
  reconcile_.attach(cfg_.name, id_, order_sink_, &instruments, md_venue_);
  user_parser_->set_balance_assets(&reconcile_.assets());
}

// A pool member subscribes the primary's instruments for its order path (execution replay,
// cancel-all, open orders) and nothing for market data: it has no books.
void BinanceVenue::subscribe(std::span<const InstrumentId> instruments) {
  for (InstrumentId id : instruments) {
    if (symbols_ == nullptr || symbols_->venue_of(id) != md_venue_) continue;
    if (std::find(subscribed_.begin(), subscribed_.end(), id) != subscribed_.end()) continue;
    subscribed_.push_back(id);
    if (md_feed_ && !pool_member()) md_feed_->add_instrument(id);
  }
  exec_replay_.set_streams(subscribed_.size());
  audit_.set_streams(subscribed_.size());
  std::size_t tracked = 0;
  for (InstrumentId id : subscribed_) tracked = std::max<std::size_t>(tracked, id.value + 1U);
  executions_.track(tracked, now_ns());
  stats_.books_total = pool_member() ? 0 : static_cast<std::uint32_t>(subscribed_.size());
  depth_limit_ = cfg_.depth_limit > 0 ? cfg_.depth_limit : auto_depth_limit(subscribed_.size());
  if (rest_ != nullptr) rest_->set_max_queue(rest_queue_for(subscribed_.size()));
  if (connected_ && md_conn_.opened()) {
    // Stream list lives in the URL: reopen the market-data connection.
    md_conn_.close();
    open_md();
  }
}

void BinanceVenue::connect(net::Reactor& reactor) {
  if (connected_) return;
  if (md_feed_ == nullptr) throw std::logic_error("BinanceVenue::connect before attach");
  reactor_ = &reactor;
  connected_ = true;
  // A deferred pool member has nothing public to read: it opens nothing until enable_private().
  if (private_deferred_ && pool_member()) {
    FASTMM_LOG_INFO("{}: pool member waiting for the private channels", cfg_.name);
    return;
  }
  open_channels(!private_deferred_);
}

bool BinanceVenue::defer_private() {
  if (connected_ || cfg_.dry_run) return false;
  private_deferred_ = true;
  return true;
}

void BinanceVenue::enable_private() {
  if (!private_deferred_) return;
  private_deferred_ = false;
  if (!connected_) return;  // connect() opens everything
  if (rest_ == nullptr) {   // a pool member that opened nothing
    open_channels(true);
    return;
  }
  FASTMM_LOG_INFO("{}: opening the private channels", cfg_.name);
  connect_private();
}

void BinanceVenue::open_channels(bool with_private) {
  if (!cfg_.record_raw_dir.empty()) {
    raw_md_.open(cfg_.record_raw_dir, cfg_.name, "md");
    raw_user_.open(cfg_.record_raw_dir, cfg_.name, "user");
    raw_order_.open(cfg_.record_raw_dir, cfg_.name, "order");
  }
  open_rest();
  request_server_time();
  if (!pool_member()) open_md();  // a member reads no market data: the primary has the books
  if (with_private) {
    connect_private();
  } else {
    reconcile_.open(false);
    exec_replay_.open(false);
  }
  std::weak_ptr<int> alive = alive_;
  housekeeping_timer_ = reactor_->add_timer_after(kHousekeepingNs, [this, alive] {
    if (alive.expired()) return;
    housekeeping_timer_ = net::kInvalidTimer;
    on_timer(now_ns());
  });
  FASTMM_LOG_INFO(
      "{}: connecting (dry_run={}, user_stream={}, ws_orders={}, pool_member={}, private={})",
      cfg_.name,
      cfg_.dry_run,
      static_cast<int>(cfg_.user_stream),
      cfg_.ws_order_api,
      pool_member(),
      with_private ? "now" : "deferred");
}

void BinanceVenue::connect_private() {
  reconcile_.open(!cfg_.dry_run && signer_.usable());
  // Nobody said where the execution replay should start, so it starts here: this session can only
  // have missed what happened after it connected, and replaying further back would book another
  // session's fills into a position that starts at zero.
  exec_replay_.set_streams(subscribed_.size());
  exec_replay_.start_at(venue_time_ms());
  // A restart's exact start: the trade after the last one the earlier session booked.
  for (const auto& [id, next] : resume_from_ids_) {
    const auto it = std::find(subscribed_.begin(), subscribed_.end(), id);
    if (it != subscribed_.end())
      exec_replay_.set_cursor(static_cast<std::size_t>(it - subscribed_.begin()), next);
  }
  resume_from_ids_.clear();
  for (auto& [id, ids] : resume_known_ids_) {
    const auto it = std::find(subscribed_.begin(), subscribed_.end(), id);
    if (it != subscribed_.end())
      exec_replay_.set_known_ids(static_cast<std::size_t>(it - subscribed_.begin()),
                                 std::move(ids));
  }
  resume_known_ids_.clear();
  exec_replay_.open(!cfg_.dry_run && signer_.usable());
  if (!cfg_.dry_run) {
    request_order_limits();
    if (cfg_.ws_order_api) open_order();
    if (cfg_.user_stream == UserStreamMode::WsApi) {
      open_user();
    } else if (cfg_.user_stream == UserStreamMode::ListenKey) {
      request_listen_key();
    }
  }
}

void BinanceVenue::disconnect() {
  if (!connected_) return;
  connected_ = false;
  // Before the reset below: a replay or snapshot request it aborts must not start another one
  // (it used to, on a fresh REST connection, during shutdown), nor count as a failed query.
  reconcile_.close();
  exec_replay_.close();
  audit_.close();
  oo_ws_generation_ = 0;
  bal_ws_generation_ = 0;
  if (housekeeping_timer_ != net::kInvalidTimer && reactor_ != nullptr) {
    reactor_->cancel_timer(housekeeping_timer_);
    housekeeping_timer_ = net::kInvalidTimer;
  }
  md_conn_.close();
  user_conn_.close();
  order_conn_.close();
  if (rest_) rest_->reset();
  md_feed_->on_disconnected();
  raw_md_.flush();
  raw_user_.flush();
  raw_order_.flush();
  publish_status();
}

void BinanceVenue::open_rest() {
  rest_ = std::make_unique<RestChannel>(*reactor_, rest_channel_config(cfg_, subscribed_.size()));
}

void BinanceVenue::open_md() {
  const bool sbe = cfg_.md_format == MdFormat::Sbe;
  const std::string& ws_url = sbe ? cfg_.sbe_ws_url : cfg_.ws_url;
  const auto base = net::Url::parse(ws_url);
  if (!base) throw std::invalid_argument("binance: bad market-data url " + ws_url);
  std::string path(base->path);
  if (path == "/" || path.empty()) path = "/stream";
  const std::string url = origin_of(*base) + md_feed_->stream_target(path);
  md_subs_ = md_feed_->stream_subscriptions();
  net::ConnectionConfig c = ws_config(url, /*manual_subscribe=*/false);
  // SBE streams authenticate the connection with the API key header only (no signature).
  if (sbe) c.extra_headers = api_key_header(signer_.api_key());
  md_conn_.open(*reactor_, c, md_handler_);
  md_conn_.connect();
}

// A bookTicker-only JSON connection over the subscribed symbols. Not with md_format = "sbe": its
// bestBidAsk stamps the event time, the JSON bookTicker none, and a book fed by both would mix
// them.
std::unique_ptr<MdCopy> BinanceVenue::make_md_copy(EventSink& sink, UpdateFilter& filter) {
  if (md_feed_ == nullptr || pool_member() || subscribed_.empty()) return nullptr;
  if (cfg_.md_format == MdFormat::Sbe) {
    FASTMM_LOG_WARN("{}: md_copies needs md_format = \"json\"; no copies opened", cfg_.name);
    return nullptr;
  }
  const auto base = net::Url::parse(cfg_.ws_url);
  if (!base) return nullptr;
  std::string path(base->path);
  if (path == "/" || path.empty()) path = "/stream";
  md_feed_->set_update_filter(&filter);
  auto copy = std::make_unique<WsMdCopy<BinanceMdParser>>(
      fmt::format("{}: md copy {}", cfg_.name, ++md_copies_),
      ws_config(origin_of(*base) + md_feed_->ticker_target(path), /*manual_subscribe=*/false),
      sink,
      filter,
      std::vector<std::string>{},
      *symbols_,
      id_,
      kMdCopyParserBytes);
  copy->follow_demand(md_feed_->demand(), md_feed_->ticker_subscriptions());
  return copy;
}

void BinanceVenue::open_user() {
  std::string url;
  if (cfg_.user_stream == UserStreamMode::ListenKey) {
    const auto base = net::Url::parse(cfg_.ws_url);
    if (!base || listen_key_.empty()) return;
    url = origin_of(*base) + "/ws/" + listen_key_;
    user_conn_.open(*reactor_, ws_config(url, /*manual_subscribe=*/false), user_handler_);
  } else {
    url = cfg_.ws_api_url;
    user_conn_.open(*reactor_, ws_config(url, /*manual_subscribe=*/true), user_handler_);
  }
  user_subscribed_ = false;
  user_conn_.connect();
}

void BinanceVenue::open_order() {
  net::ConnectionConfig c = ws_config(cfg_.ws_api_url, /*manual_subscribe=*/false);
  // Ed25519 keys log on once (session.logon from on_connected_send_subscriptions) and send
  // unsigned requests after that; the channel goes Live on the logon reply.
  c.manual_subscribe = signer_.type() == KeyType::Ed25519;
  order_conn_.open(*reactor_, c, order_handler_);
  order_conn_.connect();
}

// ---- market data channel ------------------------------------------------------------------

void BinanceVenue::on_md_state(net::ConnState s) {
  const ConnState mapped = map_conn_state(s);
  stats_.md = channel_state(s);
  if (s == net::ConnState::Backoff) ++stats_.reconnects;
  if (mapped == md_state_) return;
  const ConnState prev = md_state_;
  md_state_ = mapped;
  switch (mapped) {
    case ConnState::Live:
      // Books are restarted from on_md_open(); after a Stale episode the engine cleared its
      // books, so every syncer is already resyncing (see the Stale case).
      emit_connection_state(Channel::Md, ConnState::Live);
      break;
    case ConnState::Stale:
      // The engine clears the books on any non-Live state (channel 0): make the syncers
      // agree by forcing a fresh snapshot once data flows again.
      emit_connection_state(Channel::Md, ConnState::Stale);
      for (InstrumentId id : subscribed_) {
        if (BinanceDepthSync* sync = md_feed_->sync(id))
          sync->resync(SyncReason::Explicit, now_ns());
      }
      break;
    case ConnState::Disconnected:
      md_subs_.on_close();
      if (prev != ConnState::Connecting) {
        md_feed_->on_disconnected();
        emit_connection_state(Channel::Md, ConnState::Disconnected);
      }
      break;
    case ConnState::Connecting:
      md_subs_.on_close();
      if (prev == ConnState::Live || prev == ConnState::Stale) {
        md_feed_->on_disconnected();
        emit_connection_state(Channel::Md, ConnState::Disconnected);
      }
      break;
    default:
      break;
  }
}

void BinanceVenue::on_md_open() {
  md_feed_->on_connected();  // start every syncer but the released ones' -> REST snapshots
  // The session carries the URL's streams, every instrument's: unsubscribe the released ones.
  md_subs_.on_open();
  follow_md_demand();
}

void BinanceVenue::on_md_demand(InstrumentId id, MdLevel level) {
  if (md_feed_ == nullptr || pool_member()) return;
  const MdLevel was = md_feed_->level(id);
  if (!md_feed_->set_level(id, level, md_conn_.is_live(), now_ns())) return;
  // Below Full the book is gone; the engine hears it as for a release.
  if (was == MdLevel::Full && !emit_md_released(*md_sink_, id_, id))
    FASTMM_LOG_WARN("{}: {} released, but the market-data ring was full: the engine keeps its book",
                    cfg_.name,
                    symbols_->venue_symbol(id));
  stats_.books_total = md_feed_->book_count();
  stats_.books_released = md_feed_->released_count();
  FASTMM_LOG_INFO("{}: {} market data: {} ({} of {} without a book)",
                  cfg_.name,
                  symbols_->venue_symbol(id),
                  level == MdLevel::None  ? "released"
                  : level == MdLevel::Top ? "top of book and trades"
                                          : "the whole book",
                  stats_.books_released,
                  subscribed_.size());
  follow_md_demand();
}

// GET /api/v3/exchangeInfo?symbol=<one> (weight 20), on the REST connection, within the rate
// limiter's bulk share. A pool member leaves it to its primary.
void BinanceVenue::on_list_request(const ControlInstrumentMsg& m) {
  constexpr std::uint32_t kExchangeInfoWeight = 20;
  if (pool_member()) return;
  const std::string_view sym = m.symbol.view();
  if (rest_ == nullptr || rest_banned()) {
    FASTMM_LOG_WARN("{}: cannot list {}: no REST connection", cfg_.name, sym);
    return;
  }
  const std::int64_t now = now_ns();
  if (!rate_.can_send(kExchangeInfoWeight, now, false, RateLimiter::kBulkShare)) {
    FASTMM_LOG_WARN(
        "{}: cannot list {} now: the request weight is used up; ask again", cfg_.name, sym);
    return;
  }
  const Symbol symbol = m.symbol;
  const std::uint64_t tier = m.arg;
  std::weak_ptr<int> alive = alive_;
  const bool queued = rest_->request("GET",
                                     "/api/v3/exchangeInfo?symbol=" + std::string(sym),
                                     {},
                                     {},
                                     [this, alive, symbol, tier](const net::HttpResponse& r) {
                                       if (alive.expired() || r.error == net::NetError::Canceled)
                                         return;
                                       ++stats_.rest_requests;
                                       note_rate_headers(r);
                                       on_list_reply(r, symbol, tier);
                                     });
  if (!queued) {
    FASTMM_LOG_WARN("{}: cannot list {}: the REST queue is full", cfg_.name, sym);
    return;
  }
  rate_.on_bulk_sent(kExchangeInfoWeight, now);
}

void BinanceVenue::on_list_reply(const net::HttpResponse& r,
                                 const Symbol& symbol,
                                 std::uint64_t tier) {
  if (!r.ok()) {
    ++stats_.rest_errors;
    int code = 0;
    std::string msg;
    static_cast<void>(decode_rest_error(r.body, code, msg));
    FASTMM_LOG_WARN("{}: cannot list {}: exchangeInfo status={} code={} {}",
                    cfg_.name,
                    symbol.view(),
                    r.status,
                    code,
                    msg);
    return;
  }
  ExchangeInfo info;
  if (const std::string err = decode_exchange_info(r.body, info); !err.empty()) {
    ++stats_.rest_errors;
    FASTMM_LOG_WARN("{}: cannot list {}: {}", cfg_.name, symbol.view(), err);
    return;
  }
  const SymbolFilters* f = nullptr;
  for (const SymbolFilters& s : info.symbols) {
    if (iequals_symbol(s.symbol, symbol.view())) f = &s;
  }
  if (f == nullptr || !f->tick.is_positive() || !f->step.is_positive()) {
    FASTMM_LOG_WARN("{}: cannot list {}: {}",
                    cfg_.name,
                    symbol.view(),
                    f == nullptr ? "the venue does not list it" : "no tick or step size");
    return;
  }
  const Instrument inst = listed_instrument(md_venue_, *f);
  if (!emit_instrument_list(*order_sink_, md_venue_, inst, tier))
    FASTMM_LOG_WARN("{}: cannot list {}: the event ring is full", cfg_.name, symbol.view());
}

void BinanceVenue::set_universe(std::vector<UniverseRule> rules) {
  discovery_.configure(std::move(rules));
}

// GET /api/v3/exchangeInfo?showPermissionSets=false&symbolStatus=TRADING (weight 20): every symbol
// the venue trades, without the permission sets that make up most of the whole list. Within the
// rate limiter's bulk share, on the REST connection; the primary of a pool reads for it.
void BinanceVenue::discover() {
  constexpr std::uint32_t kExchangeInfoWeight = 20;
  if (pool_member() || rest_ == nullptr || rest_banned() || order_sink_ == nullptr) return;
  const std::int64_t now = now_ns();
  if (!rate_.can_send(kExchangeInfoWeight, now, false, RateLimiter::kBulkShare)) return;
  discovery_.started(now);
  std::weak_ptr<int> alive = alive_;
  const std::string target =
      discovery_status_filter_
          ? "/api/v3/exchangeInfo?showPermissionSets=false&symbolStatus=TRADING"
          : "/api/v3/exchangeInfo?showPermissionSets=false";
  const bool queued =
      rest_->request("GET", target, {}, {}, [this, alive](const net::HttpResponse& r) {
        if (alive.expired()) return;
        discovery_.finished();
        if (r.error == net::NetError::Canceled) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        on_discovery_reply(r);
      });
  if (!queued) {
    discovery_.finished();
    return;
  }
  rate_.on_bulk_sent(kExchangeInfoWeight, now);
}

void BinanceVenue::on_discovery_reply(const net::HttpResponse& r) {
  if (!r.ok()) {
    ++stats_.rest_errors;
    int code = 0;
    std::string msg;
    static_cast<void>(decode_rest_error(r.body, code, msg));
    // A venue that does not know symbolStatus (an older test network, a simulator) is read without.
    if (discovery_status_filter_ && r.status == 400) {
      discovery_status_filter_ = false;
      FASTMM_LOG_WARN("{}: exchangeInfo refused symbolStatus ({} {}); reading the whole list",
                      cfg_.name,
                      code,
                      msg);
      return;
    }
    FASTMM_LOG_WARN("{}: [[universe]]: exchangeInfo failed: status={} code={} {}",
                    cfg_.name,
                    r.status,
                    code,
                    msg);
    return;
  }
  ExchangeInfo info;
  if (const std::string err = decode_exchange_info(r.body, info); !err.empty()) {
    ++stats_.rest_errors;
    FASTMM_LOG_WARN("{}: [[universe]]: {}", cfg_.name, err);
    return;
  }
  const std::int64_t wall = wall_now().ns;
  std::size_t offered = 0;
  for (const SymbolFilters& f : info.symbols) {
    // A symbol that does not trade yet is offered once it does.
    if (trading_status(f.status) != TradingStatus::Trading || !f.tick.is_positive() ||
        !f.step.is_positive() || f.symbol.size() > Symbol::kCapacity)
      continue;
    if (discovery_.offer(*order_sink_, *symbols_, listed_instrument(md_venue_, f), wall)) ++offered;
  }
  if (offered > 0)
    FASTMM_LOG_INFO("{}: [[universe]]: {} new symbol(s) of {} handed to the engine",
                    cfg_.name,
                    offered,
                    info.symbols.size());
}

// The engine listed `id` (it is in the session's tables now): its streams join the market-data
// connection with no data wanted until the engine asks (MdDemand), and the order path tracks it.
// Allocates, once per listing, on this thread.
void BinanceVenue::on_instrument_listed(InstrumentId id) {
  if (symbols_ == nullptr || instruments_ == nullptr || !instruments_->contains(id) ||
      symbols_->venue_of(id) != md_venue_)
    return;
  if (std::find(subscribed_.begin(), subscribed_.end(), id) != subscribed_.end()) return;
  subscribed_.push_back(id);
  if (md_feed_ && !pool_member()) {
    md_feed_->add_instrument(id, MdLevel::None);
    md_feed_->add_listed_subscription(md_subs_, id);
  }
  exec_replay_.set_streams(subscribed_.size());
  audit_.set_streams(subscribed_.size());
  std::size_t tracked = 0;
  for (InstrumentId s : subscribed_) tracked = std::max<std::size_t>(tracked, s.value + 1U);
  executions_.track(tracked, now_ns());
  if (md_feed_ && !pool_member()) {
    stats_.books_total = md_feed_->book_count();
    stats_.books_released = md_feed_->released_count();
  }
  rules_.seed(id, rules_of(instruments_->get(id)));
  if (rules_probe_.empty()) build_rules_target();
  FASTMM_LOG_INFO("{}: {} listed as id {}", cfg_.name, symbols_->venue_symbol(id), id.value);
}

void BinanceVenue::follow_md_demand() {
  if (md_feed_ == nullptr || pool_member()) return;
  if (md_subs_.next_frame(*md_feed_->demand(), now_ns(), md_frame_) &&
      !md_conn_.send_text(md_frame_))
    FASTMM_LOG_WARN("{}: could not send a subscription change; the next session starts afresh",
                    cfg_.name);
}

// A new consumer (a strategy attached to fastmm-gateway) needs whole books: every syncer asks for
// a snapshot again, which the engine receives after a Resyncing state. Nothing to do before the
// channel is live: its first snapshots are on the way.
void BinanceVenue::resync_books() {
  if (md_feed_ == nullptr || md_state_ != ConnState::Live) return;
  for (InstrumentId id : subscribed_) {
    if (BinanceDepthSync* sync = md_feed_->sync(id)) sync->resync(SyncReason::Explicit, now_ns());
  }
}

void BinanceVenue::on_md_text(std::string_view t, std::int64_t ts) {
  if (raw_md_.enabled()) raw_md_.record(ts, t);
  if (cfg_.md_format == MdFormat::Sbe) {
    // Only control replies / errors arrive as text on an SBE stream connection.
    if (!is_subscription_reply(t) || is_subscription_error(t))
      FASTMM_LOG_WARN("{}: text frame on the SBE stream: {}", cfg_.name, t.substr(0, 200));
    return;
  }
  const ParseStatus st = md_feed_->on_message(t, ts);
  if (FASTMM_UNLIKELY(st == ParseStatus::Ignored) && is_subscription_error(t))
    FASTMM_LOG_WARN("{}: the venue refused a subscription change: {}", cfg_.name, t);
  note_md_status(st, ts);
}

void BinanceVenue::on_md_binary(std::span<const std::byte> b, std::int64_t ts) {
  if (raw_md_.enabled()) raw_md_.record_hex(ts, b);
  note_md_status(md_feed_->on_binary(b, ts), ts);
}

void BinanceVenue::note_md_status(ParseStatus st, std::int64_t ts) {
  ++stats_.md_messages;
  stats_.last_md_rx_ns = ts;
  if (st == ParseStatus::Malformed) {
    ++stats_.md_malformed;
    if (stats_.md_malformed <= 5 || stats_.md_malformed % 1000 == 0)
      FASTMM_LOG_WARN(
          "{}: malformed market-data frame ({} so far)", cfg_.name, stats_.md_malformed);
  } else if (st == ParseStatus::Overflow) {
    ++stats_.md_dropped;
  }
}

void BinanceVenue::request_snapshot(InstrumentId id) {
  if (rest_ == nullptr || !connected_ || rest_banned()) {
    md_feed_->on_snapshot_failed(id, now_ns());
    return;
  }
  // Within the bulk share of the weight: a start with many symbols sends what fits and the depth
  // sync asks again from the housekeeping timer for the rest.
  const std::uint32_t weight = depth_weight(depth_limit_);
  if (!rate_.can_send(weight, now_ns(), false, RateLimiter::kBulkShare)) {
    md_feed_->on_snapshot_failed(id, now_ns());
    return;
  }
  const std::string target =
      fmt::format("/api/v3/depth?symbol={}&limit={}", symbols_->venue_symbol(id), depth_limit_);
  std::weak_ptr<int> alive = alive_;
  const bool queued =
      rest_->request("GET", target, {}, {}, [this, alive, id](const net::HttpResponse& r) {
        if (alive.expired()) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        if (r.ok()) {
          md_feed_->on_snapshot_body(id, r.body, now_ns());
          return;
        }
        ++stats_.rest_errors;
        if (r.error == net::NetError::None) {
          const ErrorMapping m = map_http_status(r.status);
          apply_action(
              m.action, r.status, r.body.substr(0, 120), header_int(r, "Retry-After") * 1000);
        }
        FASTMM_LOG_WARN("{}: depth snapshot for {} failed: status={} err={}",
                        cfg_.name,
                        symbols_->venue_symbol(id),
                        r.status,
                        net::to_string(r.error));
        md_feed_->on_snapshot_failed(id, now_ns());
      });
  if (!queued) {
    md_feed_->on_snapshot_failed(id, now_ns());
    return;
  }
  rate_.on_bulk_sent(weight, now_ns());
}

// ---- user data channel --------------------------------------------------------------------

void BinanceVenue::on_user_state(net::ConnState s) {
  const ConnState mapped = map_conn_state(s);
  stats_.user = private_channel_state(s);
  if (mapped == user_state_) return;
  const ConnState prev = user_state_;
  user_state_ = mapped;
  if (mapped == ConnState::Live) {
    // A quiet stream goes Stale without an event, so coming back from Stale is not news either.
    // 6.7: after a user-stream reconnect the OMS view may be stale. The old condition relied on
    // stats_.reconnects, which only market-data backoffs increment, and fired on every
    // Stale -> Live flip of a quiet stream.
    // What the stream missed meanwhile names no instrument: the replay reads them all.
    const bool reconciles = user_was_live_ && prev != ConnState::Stale;
    if (prev != ConnState::Stale)
      emit_connection_state(Channel::User,
                            ConnState::Live,
                            0,
                            reconciles ? ConnectionStateMsg::kReconcileFollows : 0);
    if (reconciles) {
      exec_replay_.read_all();
      request_open_orders();
    }
    user_was_live_ = true;
  } else if (mapped == ConnState::Disconnected && prev != ConnState::Connecting) {
    user_subscribed_ = false;
    emit_connection_state(Channel::User, ConnState::Disconnected);
  }
}

void BinanceVenue::on_user_open() {
  if (cfg_.user_stream != UserStreamMode::WsApi) return;  // listenKey stream needs no request
  std::size_t n = 0;
  if (signer_.type() == KeyType::Ed25519) {
    n = encoder_->encode_ws_logon("logon-u", venue_time_ms(), request_buf_);
  } else {
    n = encoder_->encode_ws_user_stream_subscribe(
        "uds", venue_time_ms(), /*with_signature=*/true, request_buf_);
  }
  if (n == 0 || !user_conn_.send_text(std::string_view(request_buf_, n)))
    FASTMM_LOG_ERROR("{}: could not send the user-stream subscription request", cfg_.name);
}

void BinanceVenue::on_user_text(std::string_view t, std::int64_t ts) {
  if (raw_user_.enabled()) raw_user_.record(ts, t);
  const Cycles t0 = rdtscp();
  const UserDecodeResult r = user_parser_->decode(t, wall_now(), t0, scratch_);
  if (r.status == ParseStatus::Ok) {
    const std::int64_t now = r.count > 0 ? now_ns() : 0;
    std::uint32_t off = 0;
    for (std::uint32_t i = 0; i < r.count; ++i) {
      auto* h = reinterpret_cast<EventHeader*>(scratch_ + off);
      h->t1_delta = static_cast<std::uint32_t>(rdtscp() - t0);
      off += h->len;
      if (h->type == EventType::PositionUpdate && !cfg_.position_from_balance) continue;
      if (h->type == EventType::OrderFill || h->type == EventType::OrderExpired ||
          (h->type == EventType::OrderCancelAck &&
           reinterpret_cast<const OrderCancelAckMsg*>(h)->cum_qty.raw > 0))
        executions_.note(h->instrument, now);
      switch (h->type) {
        case EventType::OrderReject:
        case EventType::OrderCancelAck:
        case EventType::OrderExpired:
          shadows_.erase(reinterpret_cast<const OrderAckMsg*>(h)->cl_ord_id);
          break;
        case EventType::OrderFill: {
          const auto* f = reinterpret_cast<const OrderFillMsg*>(h);
          if (f->leaves_qty.raw <= 0) shadows_.erase(f->cl_ord_id);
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
  if (r.status == ParseStatus::Ignored) {
    WsApiResponse resp;
    if (ws_api_decoder_->decode(t, resp) == ParseStatus::Ok) handle_ws_api_response(resp, t);
    return;
  }
  if (r.status == ParseStatus::Malformed)
    FASTMM_LOG_WARN("{}: malformed user-stream frame", cfg_.name);
}

// ---- order channel --------------------------------------------------------------------------

void BinanceVenue::on_order_state(net::ConnState s) {
  const ConnState mapped = map_conn_state(s);
  stats_.order = private_channel_state(s);
  if (mapped == order_state_) return;
  const ConnState prev = order_state_;
  order_state_ = mapped;
  // Requests in flight on a connection that is gone are never answered on it: they no longer
  // hold the snapshot watermark back (the reconnect's snapshot settles them).
  if (mapped != ConnState::Live && mapped != ConnState::Stale) sent_.connection_lost();
  if (mapped == ConnState::Live) {
    // 6.7: after the order channel comes back the OMS view may be stale (orders were cancelled
    // over REST while it was down). Not when a quiet channel merely returns from Stale, which
    // would query open orders on every idle period.
    const bool reconnected = order_was_live_ && prev != ConnState::Stale;
    // On the first connect, sweep for orders nobody owns: a session that died without cancelling
    // left its orders resting and nothing else would ever go looking for them. Their client order
    // ids belong to an earlier session epoch, so the engine does not recognise them and cancels
    // them (ReconcileDriver::sweep).
    const bool first_connect = !order_was_live_;
    order_was_live_ = true;
    // Stale is not reported for a quiet order channel, so neither is the return from it.
    if (prev != ConnState::Stale)
      emit_connection_state(Channel::Order,
                            ConnState::Live,
                            0,
                            reconnected ? ConnectionStateMsg::kReconcileFollows : 0);
    drain_outbound();  // anything queued while the channel was down
    if (reconnected) {
      exec_replay_.read_all();  // the replies lost with the connection name no instrument
      reconcile_.request();
      request_order_limits();  // the account's limits may have changed while it was down
    } else if (first_connect) {
      reconcile_.sweep();
    }
    return;
  }
  if (mapped == ConnState::Stale) return;  // quiet order channels are normal
  if (prev == ConnState::Live || prev == ConnState::Stale) {
    session_logged_on_ = false;
    encoder_->set_session_authenticated(false);
    emit_connection_state(Channel::Order, ConnState::Disconnected);
    // An openOrders.status on the closed connection gets no reply.
    if (oo_ws_generation_ != 0 && reconcile_.current(oo_ws_generation_))
      reconcile_.transport_lost();
    oo_ws_generation_ = 0;
    // Nor does an account.status: asked again after the driver's retry delay.
    if (bal_ws_generation_ != 0) reconcile_.balances_fetched(bal_ws_generation_, false, 0);
    bal_ws_generation_ = 0;
    // 6.7 "order channel down": cancel everything through REST immediately.
    // disconnect() clears connected_ before closing the channels: a requested shutdown already
    // runs the synchronous cancel_all(), and an async request would only be aborted.
    if (cfg_.cancel_on_order_channel_loss && !cfg_.dry_run && connected_) cancel_all_async();
  }
}

void BinanceVenue::on_order_open() {
  if (signer_.type() == KeyType::Ed25519) {
    const std::size_t n = encoder_->encode_ws_logon("logon-o", venue_time_ms(), request_buf_);
    if (n == 0 || !order_conn_.send_text(std::string_view(request_buf_, n)))
      FASTMM_LOG_ERROR("{}: could not send session.logon", cfg_.name);
  }
}

void BinanceVenue::on_order_text(std::string_view t, std::int64_t ts) {
  if (raw_order_.enabled()) raw_order_.record(ts, t);
  WsApiResponse r;
  const ParseStatus st = ws_api_decoder_->decode(t, r);
  if (st == ParseStatus::Ok) {
    handle_ws_api_response(r, t);
  } else if (st == ParseStatus::Malformed) {
    FASTMM_LOG_WARN("{}: malformed WS API frame", cfg_.name);
  }
}

void BinanceVenue::handle_ws_api_response(const WsApiResponse& r, std::string_view raw) {
  const std::int64_t now = now_ns();
  rate_.on_headers(r.rate.used_weight, -1, now);
  // Each ORDERS entry names its window, the account's limit on it and the count.
  for (std::size_t i = 0; i < r.rate.order_windows; ++i) {
    const OrderWindowInfo& w = r.rate.orders[i];
    const std::int64_t window_ns = w.window_s * 1'000'000'000;
    adopt_order_limit(window_ns, w.limit);
    rate_.on_order_count(w.count, window_ns, now);
  }
  budget_pub_.store(budget_of(rate_, now, orders_taken_));
  if (const auto req = parse_request_id(r.id)) {
    handle_order_response(req->first, req->second, r);
    return;
  }
  if (r.id == "logon-o" || r.id == "logon-u") {
    if (r.is_error) {
      const ErrorMapping m = map_error(r.code, r.msg);
      FASTMM_LOG_ERROR("{}: session.logon failed: {} {}", cfg_.name, r.code, r.msg);
      const VenueAction action = m.action == VenueAction::None ? VenueAction::Fatal : m.action;
      apply_action(action, r.code, r.msg, r.retry_after_ms);
      // Transient (timestamp, rate limit, server busy): log on again once the action had
      // time to work (clock resync, cooldown). Bad key / signature / permission is Fatal.
      if (action != VenueAction::Fatal && action != VenueAction::HardStop)
        schedule_logon_retry(r.id == "logon-o" ? Channel::Order : Channel::User);
      return;
    }
    if (r.id == "logon-o") {
      session_logged_on_ = true;
      encoder_->set_session_authenticated(true);
      order_conn_.subscribe_done();
    } else {
      const std::size_t n =
          encoder_->encode_ws_user_stream_subscribe("uds", venue_time_ms(), false, request_buf_);
      if (n == 0 || !user_conn_.send_text(std::string_view(request_buf_, n)))
        FASTMM_LOG_ERROR("{}: could not send userDataStream.subscribe", cfg_.name);
    }
    return;
  }
  if (r.id == "uds") {
    if (r.is_error) {
      FASTMM_LOG_ERROR("{}: userDataStream.subscribe failed: {} {}", cfg_.name, r.code, r.msg);
      const ErrorMapping m = map_error(r.code, r.msg);
      apply_action(m.action, r.code, r.msg, r.retry_after_ms);
      return;
    }
    user_subscribed_ = true;
    user_conn_.subscribe_done();
    FASTMM_LOG_INFO(
        "{}: user data stream subscribed (subscriptionId={})", cfg_.name, r.subscription_id);
    return;
  }
  if (r.id == "oo") {
    const std::uint64_t gen = oo_ws_generation_;
    oo_ws_generation_ = 0;
    if (r.is_error) {
      FASTMM_LOG_WARN("{}: openOrders.status failed: {} {}", cfg_.name, r.code, r.msg);
      reconcile_.fetched(gen, false);
      return;
    }
    on_open_orders(gen, raw, /*rest_array=*/false);
    return;
  }
  if (r.id == "bal") {
    const std::uint64_t gen = bal_ws_generation_;
    bal_ws_generation_ = 0;
    if (r.is_error) {
      FASTMM_LOG_WARN("{}: account.status failed: {} {}", cfg_.name, r.code, r.msg);
      reconcile_.balances_fetched(gen, false, 0);
      return;
    }
    on_account(gen, raw);
    return;
  }
  if (r.id == "ca") {
    if (r.is_error && r.code != -2011)
      FASTMM_LOG_WARN("{}: openOrders.cancelAll failed: {} {}", cfg_.name, r.code, r.msg);
    return;
  }
  if (r.id.empty() && r.is_error && r.status == 401) {
    // "Session revocation" (web-socket-api request-security): the logged-on key became invalid
    // (deleted, IP whitelist, permissions) and the server revoked the session with id null.
    // Requests would now need apiKey/signature, which an Ed25519 session no longer sends.
    FASTMM_LOG_ERROR("{}: WS API session revoked: {} {}", cfg_.name, r.code, r.msg);
    session_logged_on_ = false;
    encoder_->set_session_authenticated(false);
    const ErrorMapping m = map_error(r.code, r.msg);
    apply_action(m.action == VenueAction::None ? VenueAction::Fatal : m.action,
                 r.code,
                 r.msg,
                 r.retry_after_ms);
    return;
  }
  if (r.is_error)
    FASTMM_LOG_WARN("{}: WS API error for id '{}': {} {}", cfg_.name, r.id, r.code, r.msg);
}

void BinanceVenue::schedule_logon_retry(Channel ch) {
  if (reactor_ == nullptr) return;
  std::weak_ptr<int> alive = alive_;
  reactor_->add_timer_after(kLogonRetryNs, [this, alive, ch] {
    if (alive.expired() || !connected_ || fatal_) return;
    const bool order = ch == Channel::Order;
    if (order && session_logged_on_) return;
    const std::size_t n =
        encoder_->encode_ws_logon(order ? "logon-o" : "logon-u", venue_time_ms(), request_buf_);
    if (n == 0) return;
    const std::string_view frame(request_buf_, n);
    const bool sent = order ? order_conn_.send_text(frame) : user_conn_.send_text(frame);
    if (!sent) FASTMM_LOG_WARN("{}: session.logon retry not sent", cfg_.name);
  });
}

void BinanceVenue::handle_order_response(RequestKind kind,
                                         ClientOrderId id,
                                         const WsApiResponse& r) {
  // The venue answered a placement: the order no longer holds the snapshot watermark back.
  if (kind != RequestKind::Cancel) sent_.answered(id);
  const OrderShadow* shadow = shadows_.find(id);
  InstrumentId inst = shadow != nullptr ? shadow->instrument : instrument_of(r.symbol);
  if (r.status == 429 || r.status == 418) {
    const ErrorMapping hm = map_http_status(r.status);
    apply_action(hm.action, r.code, r.msg, r.retry_after_ms);
  }
  switch (kind) {
    case RequestKind::New:
      if (!r.is_error) {
        if (cfg_.emit_ack_from_response) emit_ack(inst, id, r.order_id, r.transact_time_ms);
        return;
      }
      {
        const ErrorMapping m = map_error(r.code, r.msg);
        emit_reject(inst, id, m.reason, r.code, r.msg);
        shadows_.erase(id);
        // Before the reconciliation it asks for: its replay reads this symbol.
        if (m.action == VenueAction::Reconcile) note_execution(inst);
        apply_action(m.action, r.code, r.msg, r.retry_after_ms);
      }
      return;
    case RequestKind::Cancel:
      if (!r.is_error) {
        ClientOrderId target = id;
        if (const auto orig = decode_cl_ord_id(r.orig_client_order_id)) target = *orig;
        emit_cancel_ack(inst, target, r.order_id, r.executed_qty, r.transact_time_ms);
        shadows_.erase(target);
        return;
      }
      {
        const ErrorMapping m = map_error(r.code, r.msg);
        emit_cancel_reject(inst, id, m.reason, r.code, r.msg);
        // Before the reconciliation it asks for: its replay reads this symbol.
        if (m.action == VenueAction::Reconcile) note_execution(inst);
        apply_action(m.action, r.code, r.msg, r.retry_after_ms);
      }
      return;
    case RequestKind::Amend: {
      // order.amend.keepPriority: the venue kept the order, its id and its place in the queue,
      // and only shrank the remaining quantity. There is no cancel leg and no new venue order,
      // so the ack says so and the engine keeps the fills booked against it.
      if (!r.is_error) {
        ClientOrderId orig{};
        if (const auto o = decode_cl_ord_id(r.orig_client_order_id)) orig = *o;
        if (orig.valid() && orig != id) shadows_.erase(orig);
        if (cfg_.emit_ack_from_response) emit_ack(inst, id, r.order_id, r.transact_time_ms, true);
        return;
      }
      // The amend was refused (-2038 quantity not below the current one, -2013 gone, a filter
      // failure). Nothing changed on the venue: the original is still resting under its old id,
      // so the replacement id is rejected and the OMS leaves the order working. The quote
      // manager requotes on the next reconcile; it does not retry as a cancelReplace here,
      // because by then the order may have traded.
      const ErrorMapping m = map_error(r.code, r.msg);
      emit_reject(inst, id, m.reason, r.code, r.msg);
      shadows_.erase(id);
      // Before the reconciliation it asks for: its replay reads this symbol.
      if (m.action == VenueAction::Reconcile) note_execution(inst);
      apply_action(m.action, r.code, r.msg, r.retry_after_ms);
      return;
    }
    case RequestKind::Replace: {
      ClientOrderId orig{};
      if (const auto o = decode_cl_ord_id(r.cancel_client_order_id)) orig = *o;
      if (!r.is_error) {
        if (orig.valid()) {
          emit_cancel_ack(
              inst, orig, r.cancel_order_id, r.cancel_executed_qty, r.cancel_transact_time_ms);
          shadows_.erase(orig);
        }
        if (cfg_.emit_ack_from_response) emit_ack(inst, id, r.order_id, r.transact_time_ms);
        return;
      }
      // STOP_ON_FAILURE: cancel failed -> nothing changed; cancel ok, new failed -> the
      // original is gone and the replacement was rejected (-2021).
      if (r.cancel_result == "SUCCESS" && orig.valid()) {
        emit_cancel_ack(
            inst, orig, r.cancel_order_id, r.cancel_executed_qty, r.cancel_transact_time_ms);
        shadows_.erase(orig);
      }
      const int code = r.new_order_code != 0 ? r.new_order_code : r.code;
      const std::string_view msg = !r.new_order_msg.empty() ? r.new_order_msg : r.msg;
      const ErrorMapping m = map_error(code, msg);
      emit_reject(inst, id, m.reason, code, msg);
      shadows_.erase(id);
      // Before the reconciliation it asks for: its replay reads this symbol.
      if (m.action == VenueAction::Reconcile) note_execution(inst);
      apply_action(m.action, code, msg, r.retry_after_ms);
      return;
    }
    case RequestKind::Other:
      return;
  }
}

// ---- outbound -------------------------------------------------------------------------------

void BinanceVenue::on_wake() {
  drain_outbound();
}

// The orders the ring holds go out as one write of all their WebSocket frames.
template <class Ring>
void BinanceVenue::write_orders(Ring& ring) {
  drain_outbound_coalesced(
      ring,
      wire_,
      [this] {
        order_conn_.cork();
        batch_.clear();
      },
      [this](const EventHeader& h) {
        if (const auto cmd = OrderCommand::from(h)) {
          sent_.note(*cmd, now_ns());
          send_command(*cmd);
        } else if (is_reconcile_request(h)) {
          request_open_orders();
        } else if (is_md_demand(h)) {
          on_md_demand(h.instrument, md_demand_level(msg_cast<ControlMsg>(&h).arg));
        } else if (is_list_request(h)) {
          on_list_request(msg_cast<ControlInstrumentMsg>(&h));
        } else if (is_instrument_listed(h)) {
          on_instrument_listed(h.instrument);
        }
      },
      [this] {
        if (order_conn_.uncork()) return true;
        fail_batch();
        return false;
      });
}

void BinanceVenue::fail_batch() {
  for (const BatchedOrders::Entry& e : batch_.entries()) {
    ++stats_.order_send_failures;
    unsend(stats_, e.kind);
    if (e.kind == OrderCommandKind::Cancel) {
      emit_cancel_reject(
          e.instrument, e.cl_ord_id, RejectReason::TransportFull, 0, "order batch not written");
    } else {
      emit_reject(
          e.instrument, e.cl_ord_id, RejectReason::TransportFull, 0, "order batch not written");
      shadows_.erase(e.cl_ord_id);
    }
  }
  batch_.clear();
}

void BinanceVenue::drain_outbound() {
  if (outbound_ != nullptr) write_orders(*outbound_);
}

void BinanceVenue::send_now(std::span<const EventHeader* const> batch) {
  OutboundBatch b(batch);
  write_orders(b);
}

void BinanceVenue::send_command(const OrderCommand& cmd) {
  note_taken(cmd);
  const std::int64_t now = now_ns();
  if (cfg_.dry_run) {
    emit_reject(
        cmd.instrument, cmd.cl_ord_id, RejectReason::VenueKilled, 0, "dry-run: orders disabled");
    return;
  }
  // A venue-fatal error and a REST hard stop stop new orders, never cancels: the kill path's
  // whole remedy is to cancel, so a cancel goes out on whatever transport is still usable.
  if (fatal_ && cmd.kind != OrderCommandKind::Cancel) {
    emit_reject(cmd.instrument, cmd.cl_ord_id, RejectReason::VenueKilled, 0, "venue fatal");
    return;
  }
  const OrderShadow* shadow = nullptr;
  bool amend_in_place = false;
  // Weight and unfilled-order-count cost of this request, from the endpoint tables. An amend
  // costs IP weight 4 and nothing at all on the ORDERS bucket ("Unfilled Order Count: 0"),
  // where a place and a cancelReplace cost weight 1 and one order.
  std::uint32_t weight = 1;
  bool is_order = cmd.kind != OrderCommandKind::Cancel;
  if (cmd.kind == OrderCommandKind::New) {
    if (const RateCheck rc = rate_.check(weight, now, true); !rc.ok()) {
      count_refusal(stats_, rc);
      emit_reject(cmd.instrument, cmd.cl_ord_id, RejectReason::VenueRateLimit, 0, refusal_text(rc));
      return;
    }
    OrderShadow s{cmd.side, cmd.type, cmd.tif, cmd.instrument, cmd.price, cmd.qty};
    s.sent_seq = sent_.last_seq();
    if (FASTMM_UNLIKELY(shadows_.assign(cmd.cl_ord_id, s) == nullptr)) {
      refuse_untracked(cmd);
      return;
    }
  } else if (cmd.kind == OrderCommandKind::Replace) {
    shadow = shadows_.find(cmd.orig_cl_ord_id);
    if (shadow == nullptr) {
      emit_reject(cmd.instrument,
                  cmd.cl_ord_id,
                  RejectReason::UnknownOrder,
                  0,
                  "replace: original unknown");
      return;
    }
    // Same price, smaller quantity: order.amend.keepPriority keeps the venue order and its
    // place in the queue. Anything else has to be a cancelReplace. So does an order that has
    // used up its MAX_NUM_ORDER_AMENDS budget: past it the venue answers -2038 and the order
    // would sit at the wrong size until the next requote.
    amend_in_place = cfg_.amend_keep_priority && is_quantity_reduction(cmd, *shadow) &&
                     shadow->amends < cfg_.max_order_amends;
    if (amend_in_place) {
      weight = kAmendWeight;
      is_order = false;
    }
    if (const RateCheck rc = rate_.check(weight, now, is_order); !rc.ok()) {
      count_refusal(stats_, rc);
      emit_reject(cmd.instrument, cmd.cl_ord_id, RejectReason::VenueRateLimit, 0, refusal_text(rc));
      return;
    }
    OrderShadow copy = *shadow;
    copy.price = cmd.price;
    copy.qty = cmd.qty;
    // The venue counts amendments per order, and the amended order is the same order.
    copy.amends = amend_in_place ? static_cast<std::uint16_t>(copy.amends + 1) : 0;
    copy.sent_seq = sent_.last_seq();
    if (FASTMM_UNLIKELY(shadows_.assign(cmd.cl_ord_id, copy) == nullptr)) {
      refuse_untracked(cmd);
      return;
    }
    shadow = shadows_.find(cmd.orig_cl_ord_id);
  }
  if (cfg_.ws_order_api && order_conn_.is_live()) {
    const Cycles before_encode = rdtscp();
    const std::size_t n =
        encoder_->encode_ws(cmd, shadow, venue_time_ms(), request_buf_, amend_in_place);
    const Cycles after_encode = rdtscp();
    if (n > 0 && order_conn_.send_text(std::string_view(request_buf_, n))) {
      wire_.record(cmd.t0_cycles(), before_encode, after_encode, rdtscp());
      batch_.note(cmd);
      rate_.on_sent(weight, now, is_order);
      switch (cmd.kind) {
        case OrderCommandKind::New:
          ++stats_.orders_sent;
          break;
        case OrderCommandKind::Cancel:
          ++stats_.cancels_sent;
          break;
        case OrderCommandKind::Replace:
          ++stats_.replaces_sent;
          if (amend_in_place) ++amends_sent_;
          break;
      }
      return;
    }
    ++stats_.order_send_failures;
  }
  send_command_rest(cmd, shadow, amend_in_place);
}

void BinanceVenue::refuse_untracked(const OrderCommand& cmd) {
  shadow_overflow_.refused(cfg_.name, shadows_.size());
  emit_reject(cmd.instrument, cmd.cl_ord_id, RejectReason::OrderTableFull, 0, "order table full");
}

void BinanceVenue::send_command_rest(const OrderCommand& cmd,
                                     const OrderShadow* shadow,
                                     bool amend_in_place) {
  // Banned, a cancel is not sent either: it would be answered 418 and lengthen the ban. Nor is it
  // refused, which would only have it sent again at once: the order stays pending cancel, and
  // the reconciliation at the ban's end finds it open, and the engine cancels it again.
  if (cmd.kind == OrderCommandKind::Cancel && rest_ != nullptr && rest_banned()) {
    ++stats_.order_send_failures;
    return;
  }
  if (rest_ == nullptr || rest_banned()) {
    const std::string_view why = rest_ == nullptr ? "no order channel" : "REST banned";
    if (cmd.kind == OrderCommandKind::Cancel) {
      emit_cancel_reject(cmd.instrument, cmd.cl_ord_id, RejectReason::VenueReject, 0, why);
    } else {
      emit_reject(cmd.instrument, cmd.cl_ord_id, RejectReason::VenueReject, 0, why);
      shadows_.erase(cmd.cl_ord_id);
    }
    ++stats_.order_send_failures;
    return;
  }
  RestRequest rr;
  const Cycles before_encode = rdtscp();
  if (!encoder_->encode_rest(cmd, shadow, venue_time_ms(), rr, amend_in_place)) {
    emit_reject(cmd.instrument, cmd.cl_ord_id, RejectReason::VenueReject, 0, "encode failed");
    return;
  }
  const auto target = signed_target(rr);  // made when sent
  const std::string headers = api_headers();
  const Cycles after_encode = rdtscp();
  OrderCommand copy = cmd;
  copy.venue_order_id = nullptr;
  copy.header = nullptr;
  std::weak_ptr<int> alive = alive_;
  const bool queued = rest_->request(
      rr.method,
      target,
      headers,
      {},
      [this, alive, copy, amend_in_place](const net::HttpResponse& r) {
        if (alive.expired()) return;
        handle_rest_order_response(copy, r, amend_in_place);
      },
      RestLane::Orders);
  if (!queued) {
    emit_reject(cmd.instrument, cmd.cl_ord_id, RejectReason::TransportFull, 0, "rest queue full");
    ++stats_.order_send_failures;
    return;
  }
  wire_.record(cmd.t0_cycles(), before_encode, after_encode, rdtscp());
  // Its reply comes over REST: losing the WebSocket order connection does not settle it.
  if (cmd.kind != OrderCommandKind::Cancel) sent_.sent_over_rest(cmd.cl_ord_id);
  rate_.on_sent(rr.weight, now_ns(), rr.is_order);
  switch (cmd.kind) {
    case OrderCommandKind::New:
      ++stats_.orders_sent;
      break;
    case OrderCommandKind::Cancel:
      ++stats_.cancels_sent;
      break;
    case OrderCommandKind::Replace:
      ++stats_.replaces_sent;
      if (amend_in_place) ++amends_sent_;
      break;
  }
}

void BinanceVenue::handle_rest_order_response(const OrderCommand& cmd,
                                              const net::HttpResponse& r,
                                              bool amend_in_place) {
  ++stats_.rest_requests;
  note_rate_headers(r);
  const RequestKind kind = cmd.kind == OrderCommandKind::New      ? RequestKind::New
                           : cmd.kind == OrderCommandKind::Cancel ? RequestKind::Cancel
                           : amend_in_place                       ? RequestKind::Amend
                                                                  : RequestKind::Replace;
  if (r.error != net::NetError::None) {
    ++stats_.rest_errors;
    // Send status unknown (timeout / closed): reconcile rather than guess.
    note_execution(cmd.instrument);
    if (kind == RequestKind::Cancel) {
      emit_cancel_reject(
          cmd.instrument, cmd.cl_ord_id, RejectReason::VenueReject, 0, net::to_string(r.error));
    } else {
      emit_reject(
          cmd.instrument, cmd.cl_ord_id, RejectReason::VenueReject, 0, net::to_string(r.error));
    }
    request_open_orders();
    return;
  }
  // Re-shape the REST body into a WS API response so both paths share one handler.
  const RequestId rid = make_request_id(kind, cmd.cl_ord_id);
  std::string wrapped = fmt::format(R"({{"id":"{}","status":{},"{}":{}}})",
                                    rid.view(),
                                    r.status,
                                    r.status >= 200 && r.status < 300 ? "result" : "error",
                                    r.body);
  const PaddedJson padded(wrapped);
  WsApiResponse resp;
  if (ws_api_decoder_->decode(padded.view(), resp) != ParseStatus::Ok) {
    emit_reject(cmd.instrument,
                cmd.cl_ord_id,
                RejectReason::VenueReject,
                r.status,
                "unparseable REST reply");
    return;
  }
  if (r.status >= 400 && !resp.is_error) resp.is_error = true;
  handle_order_response(kind, cmd.cl_ord_id, resp);
}

void BinanceVenue::note_rate_headers(const net::HttpResponse& r) {
  // rest-api.md "IP Limits" / "Unfilled Order Count" headers.
  rate_.on_headers(
      header_int(r, "X-MBX-USED-WEIGHT-1M"), header_int(r, "X-MBX-ORDER-COUNT-10S"), now_ns());
  budget_pub_.store(budget_of(rate_, now_ns(), orders_taken_));
}

// First HardStop / Fatal error: the engine trips this venue's kill switch (quotes pulled,
// new orders refused by risk); the other venues keep trading.
void BinanceVenue::trip_venue_kill(KillReason reason) {
  if (trip_venue_kill_once(venue_kill_sent_, order_sink_, id_, reason))
    FASTMM_LOG_ERROR("{}: asking the engine to kill this venue ({})", cfg_.name, reason);
}

void BinanceVenue::apply_action(VenueAction action,
                                int code,
                                std::string_view msg,
                                std::int64_t retry_after_ms) {
  switch (action) {
    case VenueAction::None:
      break;
    case VenueAction::Backoff:
      rate_.cooldown(1'000'000'000, now_ns());
      break;
    case VenueAction::RateLimit: {
      // -1003 can be the ban itself ("... banned until <ms>"), whatever the status said.
      if (banned_until_ms(msg) > 0) {
        ban_rest(msg, retry_after_ms);
        break;
      }
      std::int64_t wait = kDefaultCooldownNs;
      if (retry_after_ms >
          1'000'000'000'000LL) {  // absolute epoch ms (WS API error.data.retryAfter)
        wait = std::max<std::int64_t>(0, retry_after_ms - venue_time_ms()) * kNsPerMs;
      } else if (retry_after_ms > 0) {
        wait = retry_after_ms * kNsPerMs;  // Retry-After seconds converted by the caller
      }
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
      FASTMM_LOG_ERROR("{}: venue rejected a filter/precision rule ({} {}); check tick/lot config",
                       cfg_.name,
                       code,
                       msg);
      break;
    case VenueAction::HardStop:
      ban_rest(msg, retry_after_ms);
      break;
    case VenueAction::Fatal:
      fatal_ = true;
      FASTMM_LOG_ERROR("{}: fatal venue error ({} {}); order entry disabled", cfg_.name, code, msg);
      trip_venue_kill(KillReason::VenueFatal);
      break;
  }
}

// ---- events to the engine -----------------------------------------------------------------

// HTTP 418, or -1003 naming a ban: the IP is banned until the time the message names (or
// Retry-After says; kDefaultBanNs without either). Nothing goes out over REST until then, cancels
// included: each request would be answered 418 and lengthen the ban. Then everything that waited
// picks up from the housekeeping timer: the reconciliation, a cancel-all that was asked for. The
// first ban asks the engine to kill the venue, as before; the connector itself keeps working, so
// the venue's orders and fills are known again once the ban is over.
void BinanceVenue::ban_rest(std::string_view msg, std::int64_t retry_after_ms) {
  const std::int64_t now = now_ns();
  std::int64_t wait = kDefaultBanNs;
  if (const std::int64_t until = banned_until_ms(msg); until > 0) {
    wait = std::max<std::int64_t>(0, until - venue_time_ms()) * kNsPerMs + 1'000'000'000;
  } else if (retry_after_ms > 1'000'000'000'000LL) {  // absolute epoch ms
    wait = std::max<std::int64_t>(0, retry_after_ms - venue_time_ms()) * kNsPerMs + 1'000'000'000;
  } else if (retry_after_ms > 0) {
    wait = retry_after_ms * kNsPerMs;
  }
  rate_.cooldown(wait, now);
  ban_to_end_ = true;
  if (now + wait > rest_ban_until_ns_) {
    const bool began = !rest_banned();
    rest_ban_until_ns_ = now + wait;
    if (began)
      FASTMM_LOG_ERROR("{}: HTTP 418 IP ban: no REST request for {} s, until it ends ({})",
                       cfg_.name,
                       wait / 1'000'000'000,
                       msg.substr(0, 160));
  }
  trip_venue_kill(KillReason::VenueHardStop);
}

// The ban is over: what waited for it. The reconciliation finds the orders whose cancels were
// held (the engine cancels them again) and the fills the user stream may have missed.
void BinanceVenue::end_ban() {
  ban_to_end_ = false;
  FASTMM_LOG_WARN("{}: the IP ban is over; reconciling", cfg_.name);
  if (cancel_all_after_ban_) cancel_all_async();
  exec_replay_.read_all();
  request_open_orders();
}

void BinanceVenue::emit_connection_state(Channel ch,
                                         ConnState state,
                                         std::int32_t reason,
                                         std::uint8_t flags) {
  if (order_sink_ == nullptr) return;
  // Market-data state travels with the market data (ordering vs deltas matters); order and
  // user channel states travel with the order events, as two links of channel 1
  // (ConnectionStateMsg::link).
  const bool md = ch == Channel::Md;
  const std::uint8_t link = ch == Channel::Order ? 1 : 0;
  venues::emit_connection_state(
      md ? *md_sink_ : *order_sink_, id_, md ? 0 : 1, state, reason, link, flags);
  FASTMM_LOG_INFO("{}: {} channel -> {}",
                  cfg_.name,
                  ch == Channel::Md     ? "md"
                  : ch == Channel::User ? "user"
                                        : "order",
                  state);
}

void BinanceVenue::note_refusal(RejectReason reason, int code) noexcept {
  if (code != 0 && refusal_reads_rules(reason)) rules_.want();
}

void BinanceVenue::emit_reject(
    InstrumentId inst, ClientOrderId id, RejectReason reason, int code, std::string_view text) {
  note_refusal(reason, code);
  sent_.answered(id);
  emit_order_reject(*order_sink_, id_, inst, id, reason, code, text);
  ++stats_.order_events;
}

void BinanceVenue::emit_cancel_reject(
    InstrumentId inst, ClientOrderId id, RejectReason reason, int code, std::string_view text) {
  note_refusal(reason, code);
  venues::emit_cancel_reject(*order_sink_, id_, inst, id, reason, code, text);
  ++stats_.order_events;
}

void BinanceVenue::emit_ack(InstrumentId inst,
                            ClientOrderId id,
                            std::int64_t order_id,
                            std::int64_t venue_ms,
                            bool amended_in_place) {
  // GET /api/v3/myTrades names the order by orderId only, so the pairing has to be kept here.
  // An amend in place keeps the orderId under a new client id: the latest pairing wins.
  if (order_id > 0) static_cast<void>(order_ids_.assign(static_cast<std::uint64_t>(order_id), id));
  emit_order_ack(*order_sink_,
                 id_,
                 inst,
                 id,
                 IdText(order_id).view(),
                 amended_in_place ? OrderAckMsg::kAmendedInPlace : 0,
                 ts_from_ms(venue_ms));
  ++stats_.order_events;
}

void BinanceVenue::emit_cancel_ack(InstrumentId inst,
                                   ClientOrderId id,
                                   std::int64_t order_id,
                                   std::string_view executed_qty,
                                   std::int64_t venue_ms) {
  const auto q = parse_qty(executed_qty);
  if (q && q->raw > 0) note_execution(inst);  // it traded before the cancel
  venues::emit_cancel_ack(
      *order_sink_, id_, inst, id, IdText(order_id).view(), q ? *q : Qty{}, ts_from_ms(venue_ms));
  ++stats_.order_events;
}

// Decodes the whole open-order snapshot before anything reaches the engine: Oms::reconcile_end()
// cancels every order the snapshot does not name, so a reply that did not parse must not be
// emitted as an empty snapshot.
void BinanceVenue::on_open_orders(std::uint64_t generation,
                                  std::string_view json,
                                  bool rest_array) {
  if (!reconcile_.current(generation)) return;
  const PaddedJson padded(json);
  const ParseStatus st =
      ws_api_decoder_->decode_open_orders(padded.view(), rest_array, [&](const OpenOrderRecord& o) {
        const InstrumentId inst = instrument_of(o.symbol);
        if (!inst.valid()) return;  // another symbol on this account: not ours
        ReconcileMsg& m = reconcile_.add_order(inst);
        m.side = o.side == "SELL" ? Side::Sell : Side::Buy;
        m.state = o.status == "PARTIALLY_FILLED" ? OrderState::PartiallyFilled : OrderState::Live;
        if (const auto id = decode_cl_ord_id(o.client_order_id)) m.cl_ord_id = *id;
        if (o.order_id > 0 && m.cl_ord_id.valid())
          static_cast<void>(order_ids_.assign(static_cast<std::uint64_t>(o.order_id), m.cl_ord_id));
        m.venue_order_id.assign(IdText(o.order_id).view());
        if (const auto p = parse_price(o.price)) m.price = *p;
        if (const auto q = parse_qty(o.orig_qty)) m.orig_qty = *q;
        if (const auto q = parse_qty(o.executed_qty)) m.cum_qty = *q;
        m.type = o.type == "LIMIT_MAKER" ? OrderType::PostOnly
                 : o.type == "MARKET"    ? OrderType::Market
                                         : OrderType::Limit;
        m.tif = o.tif == "IOC"   ? TimeInForce::Ioc
                : o.tif == "FOK" ? TimeInForce::Fok
                                 : TimeInForce::Gtc;
        // An order this process did not send (an earlier session's, which the engine may adopt):
        // a replace needs what its New would have left here. sent_seq 0: the next snapshot that
        // does not name it drops it.
        if (m.cl_ord_id.valid() && shadows_.find(m.cl_ord_id) == nullptr) {
          OrderShadow s{m.side, m.type, m.tif, inst, m.price, m.orig_qty};
          if (shadows_.assign(m.cl_ord_id, s) == nullptr)
            shadow_overflow_.refused(cfg_.name, shadows_.size());
        }
      });
  if (st != ParseStatus::Ok)
    FASTMM_LOG_WARN("{}: open orders reply could not be parsed", cfg_.name);
  reconcile_.fetched(generation, st == ParseStatus::Ok);
}

void BinanceVenue::shadow_ids(std::vector<SentShadow>& out) {
  shadows_.for_each(
      [&](ClientOrderId id, const OrderShadow& s) { out.push_back(SentShadow{id, s.sent_seq}); });
}

void BinanceVenue::drop_shadow(ClientOrderId id) {
  shadows_.erase(id);
}

// ---- control requests -----------------------------------------------------------------------

void BinanceVenue::request_open_orders() {
  reconcile_.request();
}

// The executions first (request_executions), then the snapshot (ReconcileDriver).
bool BinanceVenue::replay_executions() {
  return exec_replay_.run();
}

bool BinanceVenue::fetch_snapshot(std::uint64_t generation) {
  if (!connected_) return false;
  if (cfg_.ws_order_api && order_conn_.is_live()) {
    const std::size_t n = encoder_->encode_ws_open_orders({}, "oo", venue_time_ms(), request_buf_);
    if (n > 0 && order_conn_.send_text(std::string_view(request_buf_, n))) {
      rate_.on_sent(80, now_ns());
      oo_ws_generation_ = generation;
      return true;
    }
  }
  if (rest_ == nullptr || rest_banned()) return false;
  RestRequest rr;
  if (!encoder_->encode_rest_open_orders({}, venue_time_ms(), rr)) return false;
  const auto target = signed_target(rr);  // made when sent
  std::weak_ptr<int> alive = alive_;
  const bool queued = rest_->request(
      "GET", target, api_headers(), {}, [this, alive, generation](const net::HttpResponse& r) {
        if (alive.expired()) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        if (!r.ok()) {
          ++stats_.rest_errors;
          FASTMM_LOG_WARN("{}: GET openOrders failed: status={} err={}",
                          cfg_.name,
                          r.status,
                          net::to_string(r.error));
          reconcile_.fetched(generation, false);
          return;
        }
        on_open_orders(generation, r.body, /*rest_array=*/true);
      });
  if (queued) rate_.on_sent(rr.weight, now_ns());
  return queued;
}

// The balance leg. The reply carries no server time (updateTime is when the account last changed,
// not when it was read), so the snapshot is stamped with the venue clock when it arrived.
bool BinanceVenue::fetch_balances(std::uint64_t generation) {
  if (!connected_) return false;
  if (cfg_.ws_order_api && order_conn_.is_live() && bal_ws_generation_ == 0) {
    const std::size_t n = encoder_->encode_ws_account_status("bal", venue_time_ms(), request_buf_);
    if (n > 0 && order_conn_.send_text(std::string_view(request_buf_, n))) {
      rate_.on_sent(20, now_ns());
      bal_ws_generation_ = generation;
      return true;
    }
  }
  if (rest_ == nullptr || rest_banned()) return false;
  RestRequest rr;
  if (!encoder_->encode_rest_account(venue_time_ms(), rr)) return false;
  const auto target = signed_target(rr);  // made when sent
  std::weak_ptr<int> alive = alive_;
  const bool queued = rest_->request(
      "GET", target, api_headers(), {}, [this, alive, generation](const net::HttpResponse& r) {
        if (alive.expired()) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        if (!r.ok()) {
          ++stats_.rest_errors;
          FASTMM_LOG_WARN("{}: GET account failed: status={} err={}",
                          cfg_.name,
                          r.status,
                          net::to_string(r.error));
          reconcile_.balances_fetched(generation, false, 0);
          return;
        }
        on_account(generation, r.body);
      });
  if (queued) rate_.on_sent(rr.weight, now_ns());
  return queued;
}

void BinanceVenue::on_account(std::uint64_t generation, std::string_view json) {
  if (!reconcile_.balances_current(generation)) return;
  std::vector<AccountBalance> rows;
  std::int64_t update_ms = 0;
  if (const std::string err = decode_account_balances(json, rows, update_ms); !err.empty()) {
    FASTMM_LOG_WARN("{}: {}", cfg_.name, err);
    reconcile_.balances_fetched(generation, false, 0);
    return;
  }
  for (const AccountBalance& b : rows)
    reconcile_.add_balance(b.asset, BalanceFields::spot(b.free, b.locked));
  reconcile_.balances_fetched(generation, true, venue_time_ms());
}

// ---- execution replay -------------------------------------------------------------------------
//
// GET /api/v3/myTrades per subscribed symbol, before every open-order snapshot and once a minute
// (ReplayScheduler). Every execution it returns is emitted as an ordinary fill carrying Binance's
// trade id, so the OMS keeps the ones it never saw and drops the rest. This is what makes a fill
// that *finished* an order recoverable: the snapshot no longer mentions such an order at all, so
// nothing else would ever report it.
//
// Where the replay starts: the trade id after the last one this connector read for that symbol
// (`fromId`, which the venue will not take together with a time range), otherwise the time
// watermark (`startTime`), from the store at start-up or connect(), in windows of 24 hours. A full
// page is followed by the next within the same replay.

void BinanceVenue::resume_executions(std::int64_t since_venue_ms,
                                     const std::vector<std::string>& known) {
  exec_replay_.resume(since_venue_ms, known);
}

void BinanceVenue::resume_trade_ids(
    const std::vector<std::pair<InstrumentId, std::int64_t>>& next_ids) {
  resume_from_ids_ = next_ids;
}

void BinanceVenue::resume_known_trade_ids(
    const std::vector<std::pair<InstrumentId, std::vector<std::int64_t>>>& known) {
  resume_known_ids_ = known;
}

bool BinanceVenue::request_executions(std::int64_t since_venue_ms) {
  // An explicit start overrides both the time watermark and the per-symbol trade ids: the caller
  // is saying it knows of executions this connector never heard about.
  if (since_venue_ms > 0 && !exec_replay_.active()) exec_replay_.restart_from(since_venue_ms);
  return exec_replay_.run();
}

bool BinanceVenue::exec_ready() const noexcept {
  return !cfg_.dry_run && connected_ && signer_.usable() && rest_ != nullptr && !rest_banned() &&
         !subscribed_.empty();
}

void BinanceVenue::replay_query_failed(std::string_view what,
                                       const net::HttpResponse& r,
                                       std::string_view then) {
  ++stats_.rest_errors;
  int code = 0;
  std::string msg;
  if (r.error == net::NetError::None && (r.status == 429 || r.status == 418)) {
    // The status says more than the body's -1003, which both carry: 429 waits Retry-After, 418
    // is the ban a query sent during that wait earns, and stops REST.
    apply_action(map_http_status(r.status).action,
                 r.status,
                 r.body.substr(0, 120),
                 header_int(r, "Retry-After") * 1000);
  } else if (r.error == net::NetError::None && decode_rest_error(r.body, code, msg)) {
    const ErrorMapping m = map_error(code, msg);
    if (m.action != VenueAction::Reconcile) apply_action(m.action, code, msg, -1);
  }
  FASTMM_LOG_ERROR("{}: GET {} failed: status={} err={} {}; {}",
                   cfg_.name,
                   what,
                   r.status,
                   net::to_string(r.error),
                   r.body.substr(0, 120),
                   then);
}

bool BinanceVenue::query_executions(const ReplayQuery& q, bool audit) {
  if (rest_ == nullptr || rest_banned() || q.stream >= subscribed_.size()) return false;
  const std::string_view symbol =
      symbols_ == nullptr ? std::string_view{} : symbols_->venue_symbol(subscribed_[q.stream]);
  RestRequest rr;
  if (symbol.empty() ||
      !encoder_->encode_rest_my_trades(
          symbol, q.from_id, q.start_ms, q.end_ms, kMyTradesLimit, venue_time_ms(), rr))
    return false;
  // Not while the venue asked for a pause or the bulk share of the weight is spent: the replay
  // asks again (Hooks::can_query keeps most queries from getting this far).
  if (!rate_.can_send(rr.weight, now_ns(), false, RateLimiter::kBulkShare)) return false;
  const auto target = signed_target(rr);  // made when sent
  std::weak_ptr<int> alive = alive_;
  const bool queued = rest_->request(
      "GET", target, api_headers(), {}, [this, alive, q, audit](const net::HttpResponse& r) {
        ReplayScheduler<MyTradeRow>& sched = audit ? audit_.scheduler() : exec_replay_;
        // A reply the shutdown (or a later replay) aborted is nobody's: not even a failure.
        if (alive.expired() || !sched.expects(q)) return;
        ++stats_.rest_requests;
        note_rate_headers(r);
        if (!r.ok()) {
          if (!audit) ++stats_.execution_query_errors;
          replay_query_failed(
              "myTrades", r, audit ? "the fill audit is incomplete" : "asked again");
          sched.failed(q);
          sched.send_waiting();
          return;
        }
        // The rows own their text: a window waits for its lookups past this reply.
        const PaddedJson padded(r.body);
        ReplayPage<MyTradeRow> page;
        const ParseStatus st =
            ws_api_decoder_->decode_my_trades(padded.view(), [&](const MyTradeRecord& t) {
              page.rows.push_back(
                  {t.time_ms, t.id, std::string(IdText(t.id).view()), MyTradeRow::of(t)});
            });
        if (st != ParseStatus::Ok) {
          if (!audit) ++stats_.execution_query_errors;
          FASTMM_LOG_ERROR("{}: myTrades reply could not be parsed; asked again", cfg_.name);
          sched.failed(q);
          sched.send_waiting();
          return;
        }
        sched.answer(q, std::move(page));
        sched.send_waiting();
      });
  if (!queued) {
    if (!audit) ++stats_.execution_query_errors;
    FASTMM_LOG_ERROR("{}: no room to ask for the account's executions", cfg_.name);
    return false;
  }
  rate_.on_bulk_sent(rr.weight, now_ns());
  return true;
}

bool BinanceVenue::emit_execution(std::size_t stream, const MyTradeRow& t) {
  if (stream >= subscribed_.size() || instruments_ == nullptr) return false;
  const InstrumentId id = subscribed_[stream];
  if (!instruments_->contains(id)) return false;
  const ClientOrderId* mapped = order_ids_.find(static_cast<std::uint64_t>(t.order_id));
  if (!emit_trade_history_fill(*order_sink_,
                               id_,
                               instruments_->get(id),
                               id,
                               mapped != nullptr ? *mapped : ClientOrderId{},
                               t.view(),
                               exec_replay_.emitting_unresolved() ? OrderFillMsg::kUnresolved : 0))
    return false;
  note_execution(id);  // for the fill audit's window
  ++stats_.order_events;
  ++stats_.executions_fetched;
  return true;
}

// An order the connector names no instrument for has no shadow any more: its end (the fill that
// finished it, its cancel, its sweep) was heard of already, and that fill was noted then. The
// commonest case is the cancel that raced the fill: "Unknown order sent", and Binance's error
// reply names no symbol. It used to read every symbol (read_all), at every such reconciliation:
// on the accounts that trade most, 85 myTrades every few minutes, which held the IP's bulk weight.
void BinanceVenue::note_execution(InstrumentId id) noexcept {
  if (id.valid()) executions_.note(id, now_ns());
}

bool BinanceVenue::executed_since(std::size_t stream, std::int64_t since_ms) const noexcept {
  return stream >= subscribed_.size() ||
         executions_.since(subscribed_[stream], since_ms, venue_time_ms(), now_ns());
}

bool BinanceVenue::audit_executions(std::int64_t start_ms,
                                    std::int64_t end_ms,
                                    std::function<void(bool, std::vector<AuditFill>)> done) {
  return audit_.start(start_ms, end_ms, std::move(done));
}

bool BinanceVenue::audit_row(std::size_t stream, const MyTradeRow& t, AuditFill& out) const {
  if (stream >= subscribed_.size() || instruments_ == nullptr) return false;
  const InstrumentId id = subscribed_[stream];
  return instruments_->contains(id) &&
         audit_fill_of(cfg_.name, instruments_->get(id), t.view(), out);
}

// myTrades names an order by orderId only, and order_ids_ holds only the orders this process saw
// acknowledged: an order a session placed that ended before the answer came (or before this
// process started, behind fastmm-gateway) is asked for, so that its fill names its client order id
// and with it the session (epoch) and strategy it belongs to. The execution replay bounds and
// retries these (ReplayScheduler); the rate limiter's headroom comes first.
bool BinanceVenue::lookup_order(const ReplayLookup& l) {
  if (rest_ == nullptr || rest_banned() || l.stream >= subscribed_.size()) return false;
  const std::string_view symbol =
      symbols_ == nullptr ? std::string_view{} : symbols_->venue_symbol(subscribed_[l.stream]);
  const auto parsed = parse_int64(l.order_id);
  if (!parsed) return false;
  const std::int64_t order_id = *parsed;
  RestRequest rr;
  if (symbol.empty() || !encoder_->encode_rest_query_order(symbol, order_id, venue_time_ms(), rr))
    return false;
  if (!rate_.can_send(rr.weight, now_ns(), false, RateLimiter::kBulkShare)) return false;
  const auto target = signed_target(rr);  // made when sent
  std::weak_ptr<int> alive = alive_;
  const bool queued = rest_->request(
      "GET", target, api_headers(), {}, [this, alive, l, order_id](const net::HttpResponse& r) {
        if (alive.expired() || !connected_) return;  // a shutdown's reset: nobody waits
        ++stats_.rest_requests;
        note_rate_headers(r);
        if (!r.ok()) {
          replay_query_failed("order", r, "its fill names no order yet");
          exec_replay_.looked_up(l, LookupResult::Failed);
          return;
        }
        const PaddedJson padded(r.body);
        std::int64_t oid = 0;
        std::string_view client;
        if (ws_api_decoder_->decode_order_ids(padded.view(), oid, client) != ParseStatus::Ok ||
            oid != order_id) {
          FASTMM_LOG_WARN("{}: GET order {} reply could not be read", cfg_.name, order_id);
          exec_replay_.looked_up(l, LookupResult::Failed);
          return;
        }
        const auto cl = decode_cl_ord_id(client);
        if (!cl) {
          exec_replay_.looked_up(l, LookupResult::NotOurs);
          return;
        }
        static_cast<void>(order_ids_.assign(static_cast<std::uint64_t>(oid), *cl));
        exec_replay_.looked_up(l, LookupResult::Named);
      });
  if (!queued) return false;
  rate_.on_bulk_sent(rr.weight, now_ns());
  return true;
}

void BinanceVenue::request_server_time() {
  if (rest_ == nullptr || time_request_pending_ || rest_banned()) return;
  time_request_pending_ = true;
  time_request_sent_ns_ = now_ns();
  std::weak_ptr<int> alive = alive_;
  const bool queued =
      rest_->request("GET", "/api/v3/time", {}, {}, [this, alive](const net::HttpResponse& r) {
        if (alive.expired()) return;
        time_request_pending_ = false;
        ++stats_.rest_requests;
        note_rate_headers(r);
        if (!r.ok()) {
          ++stats_.rest_errors;
          return;
        }
        std::int64_t server_ms = 0;
        if (!decode_server_time(r.body, server_ms).empty()) return;
        const std::int64_t local_recv_ms = wall_now().ns / kNsPerMs;
        // Receive-time estimate: the first request on a fresh connection includes the TCP/TLS
        // handshake, which a send/receive midpoint would count as clock skew.
        clock_offset_ms_ = server_ms - local_recv_ms;
        clock_sync_ns_ = now_ns();
        align_rate_windows();
        clock_resync_wanted_ = false;
        stats_.clock_offset_ms = clock_offset_ms_;
        if (clock_offset_ms_ > 1000 || clock_offset_ms_ < -1000)
          FASTMM_LOG_WARN("{}: clock offset to venue is {} ms (recvWindow {} ms)",
                          cfg_.name,
                          clock_offset_ms_.load(),
                          cfg_.recv_window_ms);
      });
  if (!queued) time_request_pending_ = false;
  rate_.on_sent(1, now_ns());  // GET /api/v3/time: "IP Weight 1" (general endpoints, 2026-09-14)
}

void BinanceVenue::request_order_limits() {
  if (rest_ == nullptr || rest_banned() || order_limits_pending_ || !signer_.usable()) return;
  RestRequest rr;
  if (!encoder_->encode_rest_order_rate_limits(venue_time_ms(), rr)) return;
  const auto target = signed_target(rr);  // made when sent
  std::weak_ptr<int> alive = alive_;
  order_limits_pending_ = true;
  const bool queued =
      rest_->request("GET", target, api_headers(), {}, [this, alive](const net::HttpResponse& r) {
        if (alive.expired()) return;
        order_limits_pending_ = false;
        ++stats_.rest_requests;
        note_rate_headers(r);
        std::vector<RateLimitRule> rules;
        std::string why;
        if (!r.ok()) {
          ++stats_.rest_errors;
          why = r.status != 0 ? fmt::format("HTTP {} {}", r.status, r.body.substr(0, 200))
                              : std::string(net::to_string(r.error));
        } else {
          why = decode_order_rate_limits(r.body, rules);
        }
        if (!why.empty()) {
          FASTMM_LOG_WARN(
              "{}: GET /api/v3/rateLimit/order failed ({}); the order windows keep "
              "the limits they have",
              cfg_.name,
              why);
          return;
        }
        const std::int64_t now = now_ns();
        for (const RateLimitRule& rule : rules) {
          adopt_order_limit(rule.window_ns(), rule.limit);
          rate_.on_order_count(rule.count, rule.window_ns(), now);
        }
        budget_pub_.store(budget_of(rate_, now, orders_taken_));
      });
  if (queued) {
    rate_.on_sent(rr.weight, now_ns());
  } else {
    order_limits_pending_ = false;
  }
}

void BinanceVenue::adopt_order_limit(std::int64_t window_ns, std::int64_t limit) {
  if (limit <= 0 || limit > std::numeric_limits<std::uint32_t>::max() || window_ns <= 0) return;
  std::int64_t was = 0;
  for (std::size_t i = 0; i < RateLimiter::kMaxBuckets; ++i) {
    const std::optional<RateBucket> b = rate_.order_bucket(i);
    if (b && b->window_ns == window_ns) {
      was = b->limit;
      break;
    }
  }
  if (was == limit) return;
  if (!rate_.set_order_limit(static_cast<std::uint32_t>(limit), window_ns)) return;
  const std::int64_t s = window_ns / 1'000'000'000;
  FASTMM_LOG_INFO("{}: the account's order limit is {} per {} (was {})",
                  cfg_.name,
                  limit,
                  s % 86'400 == 0  ? fmt::format("{} d", s / 86'400)
                  : s % 3'600 == 0 ? fmt::format("{} h", s / 3'600)
                  : s % 60 == 0    ? fmt::format("{} min", s / 60)
                                   : fmt::format("{} s", s),
                  was == 0 ? std::string("none") : std::to_string(was));
}

void BinanceVenue::request_listen_key() {
  // Legacy listenKey flow, kept for the local simulator and older deployments: POST
  // /api/v3/userDataStream returns {"listenKey": "..."}; keepalive with PUT every 30 minutes
  // (key valid 60 minutes, per the documentation removed on 2025-10-24). Binance deprecated
  // listenKey streams on 2025-04-07 and removed POST/PUT/DELETE /api/v3/userDataStream (and
  // userDataStream.start/ping/stop) from 2026-02-20 (spot API changelog); the testnet answers
  // 410 Gone (observed 2026-09-13), in which case we switch to userDataStream.subscribe.
  if (rest_ == nullptr || !signer_.usable() || rest_banned()) return;
  std::weak_ptr<int> alive = alive_;
  rest_->request("POST",
                 "/api/v3/userDataStream",
                 api_headers(),
                 {},
                 [this, alive](const net::HttpResponse& r) {
                   if (alive.expired()) return;
                   ++stats_.rest_requests;
                   if (r.status == 410) {
                     FASTMM_LOG_WARN(
                         "{}: listenKey user streams are gone (HTTP 410); switching to the "
                         "WebSocket API user stream",
                         cfg_.name);
                     cfg_.user_stream = UserStreamMode::WsApi;
                     open_user();
                     return;
                   }
                   if (!r.ok() || !decode_listen_key(r.body, listen_key_).empty()) {
                     ++stats_.rest_errors;
                     FASTMM_LOG_WARN(
                         "{}: listenKey request failed (status {}); retrying on the next timer",
                         cfg_.name,
                         r.status);
                     listen_key_.clear();
                     return;
                   }
                   listen_key_refresh_ns_ = now_ns();
                   open_user();
                 });
}

void BinanceVenue::keepalive_listen_key() {
  if (rest_ == nullptr || listen_key_.empty() || rest_banned()) return;
  const std::string target = "/api/v3/userDataStream?listenKey=" + listen_key_;
  std::weak_ptr<int> alive = alive_;
  rest_->request("PUT", target, api_headers(), {}, [this, alive](const net::HttpResponse& r) {
    if (alive.expired()) return;
    ++stats_.rest_requests;
    if (r.ok()) {
      listen_key_refresh_ns_ = now_ns();
      return;
    }
    ++stats_.rest_errors;
    // Expired: get a fresh key and reconnect the user stream, then reconcile (6.4).
    FASTMM_LOG_WARN(
        "{}: listenKey keepalive failed (status {}); requesting a new key", cfg_.name, r.status);
    listen_key_.clear();
    user_conn_.close();
    request_listen_key();
  });
}

void BinanceVenue::cancel_all_async() {
  if (rest_ == nullptr || !signer_.usable()) return;
  // Banned, it would be answered 418 and lengthen the ban: it goes once the ban is over.
  if (rest_banned()) {
    cancel_all_after_ban_ = true;
    return;
  }
  cancel_all_after_ban_ = false;
  for (InstrumentId id : subscribed_) {
    if (!rules_.trading(id)) continue;  // refused while the symbol does not trade
    RestRequest rr;
    if (!encoder_->encode_rest_cancel_all(symbols_->venue_symbol(id), venue_time_ms(), rr))
      continue;
    const auto target = signed_target(rr);  // made when sent
    std::weak_ptr<int> alive = alive_;
    // Counted first: a reply can come before request() returns.
    const CancelAllTicket ticket = reconcile_.cancel_all_sent();
    const bool queued = rest_->request(
        "DELETE",
        target,
        api_headers(),
        {},
        [this, alive, id, ticket](const net::HttpResponse& r) {
          if (alive.expired()) return;
          if (r.error != net::NetError::Canceled) on_cancel_all_reply(id, r);
          reconcile_.cancel_all_answered(ticket);
        },
        RestLane::Orders);
    if (!queued) reconcile_.cancel_all_answered(ticket);
  }
}

// The reply names every order it took out: each is acked now, as its executionReport would have
// been (the private stream went with the order channel).
void BinanceVenue::on_cancel_all_reply(InstrumentId id, const net::HttpResponse& r) {
  ++stats_.rest_requests;
  note_rate_headers(r);
  int code = 0;
  std::string msg;
  const bool nothing_open =
      r.status == 400 && decode_rest_error(r.body, code, msg) && code == -2011;
  if (nothing_open) return;
  if (!r.ok()) {
    ++stats_.rest_errors;
    FASTMM_LOG_ERROR("{}: cancel-all for {} failed: status={} err={}",
                     cfg_.name,
                     symbols_->venue_symbol(id),
                     r.status,
                     net::to_string(r.error));
    return;
  }
  const PaddedJson padded(r.body);
  const ParseStatus st =
      ws_api_decoder_->decode_cancel_all(padded.view(), [&](const CancelledOrderRecord& o) {
        const auto cl = decode_cl_ord_id(o.orig_client_order_id);
        if (!cl) return;  // not an order of this engine's: the snapshot after it deals with it
        const OrderShadow* shadow = shadows_.find(*cl);
        const InstrumentId inst = shadow != nullptr ? shadow->instrument : instrument_of(o.symbol);
        if (!inst.valid()) return;
        emit_cancel_ack(inst, *cl, o.order_id, o.executed_qty, o.transact_time_ms);
        shadows_.erase(*cl);
      });
  if (st != ParseStatus::Ok)
    FASTMM_LOG_WARN(
        "{}: cancel-all reply for {} could not be parsed", cfg_.name, symbols_->venue_symbol(id));
}

bool BinanceVenue::cancel_all() {
  if (cfg_.dry_run || !signer_.usable() || symbols_ == nullptr) return true;
  BlockingControl control(cfg_);
  BinanceOrderEncoder enc(signer_, *symbols_, cfg_.recv_window_ms);  // thread-local copy
  // A symbol the venue does not trade now refuses the cancel ("Market is closed").
  std::vector<InstrumentId> targets;
  for (const InstrumentId id : subscribed_) {
    if (rules_.trading(id)) targets.push_back(id);
  }
  return control.per_target(
      "kill-switch cancel-all",
      std::span<const InstrumentId>(targets),
      [&](InstrumentId id) { return symbols_->venue_symbol(id); },
      [&](InstrumentId id, BlockingRequest& q) {
        RestRequest rr;
        if (!enc.encode_rest_cancel_all(symbols_->venue_symbol(id), venue_time_ms(), rr))
          return false;
        q.method = "DELETE";
        q.target = std::string(rr.path) + "?" + std::string(rr.query.view());
        q.headers = api_headers();
        return true;
      },
      [](const HttpReply& reply, std::string& why) {
        int code = 0;
        std::string msg;
        const bool decoded = decode_rest_error(reply.body, code, msg);
        // -2011 "Unknown order sent": there was nothing open to cancel.
        if (reply.ok() || (reply.status == 400 && decoded && code == -2011)) return true;
        if (decoded) why = fmt::format("code {} {}", code, msg);
        return false;
      });
}

// ---- housekeeping ---------------------------------------------------------------------------

// The rate limiter's windows roll on the venue's clock: Binance resets REQUEST_WEIGHT on the UTC
// minute and ORDERS on the 10 s, and a local window that rolled at another point of the minute
// carried the last one's count into the venue's next one.
void BinanceVenue::align_rate_windows() noexcept {
  const std::int64_t now = now_ns();
  rate_.set_clock_offset(venue_clock_offset_ns(venue_time_ms(), now), now);
}

void BinanceVenue::on_timer(std::int64_t now) {
  if (!connected_) return;
  md_feed_->on_timer(now);
  follow_md_demand();
  if (cfg_.user_stream == UserStreamMode::ListenKey && !cfg_.dry_run && !private_deferred_) {
    if (listen_key_.empty()) {
      request_listen_key();
    } else if (now - listen_key_refresh_ns_ >= kListenKeyKeepaliveNs) {
      keepalive_listen_key();
    }
  }
  if (clock_resync_wanted_ || now - clock_sync_ns_ >= kClockResyncNs) request_server_time();
  // After a -1121, the one-symbol reads go on as the rate limiter allows.
  if (!rules_probe_.empty() || rules_.due(now)) static_cast<void>(refresh_rules());
  if (!pool_member() && discovery_.read_due(now)) discover();
  if (ban_to_end_ && !rest_banned()) end_ban();
  reconcile_.on_timer(now);
  // The execution replay: a retry 5 s after an incomplete one (the next reconnect may be hours
  // away), and one a minute while all is well, which keeps the watermark within what the OMS can
  // deduplicate and books a fill the private stream dropped without disconnecting.
  exec_replay_.on_timer(now);
  audit_.on_timer(now);
  shadow_overflow_.check(cfg_.name, shadows_.size(), decltype(shadows_)::kMaxSize);
  publish_status();
  raw_md_.flush();
  raw_user_.flush();
  raw_order_.flush();
  if (reactor_ != nullptr && housekeeping_timer_ == net::kInvalidTimer) {
    std::weak_ptr<int> alive = alive_;
    housekeeping_timer_ = reactor_->add_timer_after(kHousekeepingNs, [this, alive] {
      if (alive.expired()) return;
      housekeeping_timer_ = net::kInvalidTimer;
      on_timer(now_ns());
    });
  }
}

void BinanceVenue::publish_status() noexcept {
  stats_.shadows = shadows_.size();
  stats_.shadows_swept = reconcile_.shadows_swept();
  stats_.shadows_refused = shadow_overflow_.count();
  stats_.execution_queries = exec_replay_.replays();
  stats_.books_synced = md_feed_ ? md_feed_->synced_count() : 0;
  stats_.resyncs = md_feed_ ? md_feed_->resync_count() : 0;
  stats_.md_bytes = md_conn_.stats().bytes_rx;
  stats_.md_dropped = md_feed_ ? md_feed_->stats().dropped : 0;
  stats_.rate_limit_cooldowns = rate_.cooldowns();
  stats_.clock_offset_ms = clock_offset_ms_;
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

VenueStatus BinanceVenue::status() const noexcept {
  return load_published_status(published_);
}

// ---- config ---------------------------------------------------------------------------------

std::string derive_sbe_ws_url(std::string_view ws_url) {
  const auto u = net::Url::parse(ws_url);
  if (!u) return {};
  std::string host(u->host);
  if (host.starts_with("stream.")) {
    host.insert(6, "-sbe");
  } else if (host.starts_with("demo-stream.")) {
    host.insert(11, "-sbe");
  } else {
    return {};
  }
  net::Url copy = *u;
  copy.host = host;
  return origin_of(copy) + std::string(u->path);
}

// Ed25519 private key (PKCS#8 PEM) from a file or an environment variable holding the PEM.
// Live sessions refuse a key that does not parse; a dry run carries on without it (market data
// needs only the API key).
std::string load_ed25519_pem(const std::string& venue,
                             const std::string& path,
                             const std::string& env,
                             bool dry_run,
                             std::string_view keys) {
  std::string pem;
  std::string source;
  if (!env.empty()) {
    source = "$" + env;
    if (const char* e = std::getenv(env.c_str()); e != nullptr) pem = e;
  } else if (!path.empty()) {
    source = path;
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    pem = ss.str();
  }
  if (!net::Ed25519Key::from_private_pem(pem).has_private()) {
    const std::string why = "venue '" + venue + "': " + std::string(keys) +
                            " with a PKCS#8 Ed25519 private key" +
                            (source.empty() ? "" : " (" + source + " is not one)");
    if (!dry_run) throw std::invalid_argument(why);
    FASTMM_LOG_WARN("{}; dry run continues without order entry", why);
  }
  return pem;
}

BinanceVenueConfig make_binance_config(const VenueSectionView& v, bool dry_run) {
  BinanceVenueConfig c;
  c.name = v.name;
  c.ws_url = v.ws_url;
  c.ws_api_url = v.ws_api_url;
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
  const std::string key_type = extra("key_type");
  if (!key_type.empty() && key_type != "hmac" && key_type != "ed25519")
    throw std::invalid_argument("venue '" + v.name + "': key_type must be hmac or ed25519");
  if (key_type == "ed25519") {
    c.credentials.type = KeyType::Ed25519;
    c.credentials.private_key_pem.value =
        load_ed25519_pem(v.name, extra("private_key_file"), extra("private_key_env"), dry_run);
  }
  const std::string md_format = extra("md_format");
  if (md_format == "sbe") {
    c.md_format = MdFormat::Sbe;
  } else if (!md_format.empty() && md_format != "json") {
    throw std::invalid_argument("venue '" + v.name + "': md_format must be json or sbe");
  }
  if (c.md_format == MdFormat::Sbe) {
    // sbe-market-data-streams.md: "An API Key is necessary for access"; only Ed25519 keys.
    if (c.credentials.api_key.empty() || c.credentials.type != KeyType::Ed25519)
      throw std::invalid_argument("venue '" + v.name +
                                  "': md_format = \"sbe\" needs api_key with key_type = "
                                  "\"ed25519\" (SBE streams accept Ed25519 keys only)");
    c.sbe_ws_url = extra("sbe_ws_url");
    if (c.sbe_ws_url.empty()) c.sbe_ws_url = derive_sbe_ws_url(c.ws_url);
    if (c.sbe_ws_url.empty())
      throw std::invalid_argument("venue '" + v.name +
                                  "': md_format = \"sbe\" needs sbe_ws_url (cannot derive it "
                                  "from ws_url " +
                                  c.ws_url + ")");
  }
  const std::string us = extra("user_stream");
  if (us == "ws_api") c.user_stream = UserStreamMode::WsApi;
  if (us == "listen_key") c.user_stream = UserStreamMode::ListenKey;
  if (us == "none") c.user_stream = UserStreamMode::None;
  if (extra("order_api") == "rest") c.ws_order_api = false;
  if (const std::int64_t d = x.integer("depth_limit", 0); d > 0)
    c.depth_limit = static_cast<int>(std::clamp<std::int64_t>(d, 5, 5000));
  c.stale_ms = static_cast<std::uint32_t>(x.integer("stale_ms", c.stale_ms));
  c.dead_ms = static_cast<std::uint32_t>(x.integer("dead_ms", c.dead_ms));
  check_liveness(v.name, x.integer("stale_ms", c.stale_ms), x.integer("dead_ms", c.dead_ms));
  c.position_from_balance = x.flag("position_from_balance", false);
  c.fetch_fees = x.flag("fetch_fees", false);
  c.allow_offline_reference_data = x.flag("allow_offline_reference_data", false);
  c.order_rate_threshold = x.number("order_rate_threshold", c.order_rate_threshold);
  if (!(c.order_rate_threshold > 0.0 && c.order_rate_threshold <= 1.0))
    throw std::invalid_argument("venue '" + v.name + "': order_rate_threshold must be in (0, 1]");
  c.cancel_on_order_channel_loss = x.flag("cancel_on_order_channel_loss", true);
  c.amend_keep_priority = x.flag("amend_keep_priority", true);
  c.max_order_amends = static_cast<std::uint16_t>(
      std::clamp<std::int64_t>(x.integer("max_order_amends", c.max_order_amends), 0, 65535));
  c.emit_ack_from_response = x.flag("emit_ack_from_response", true);
  const std::int64_t refresh_s = x.integer("rules_refresh_s", c.rules_refresh_ns / 1'000'000'000);
  if (refresh_s < 0 || (refresh_s > 0 && refresh_s < kMinRulesRefreshS))
    throw std::invalid_argument("venue '" + v.name +
                                "': rules_refresh_s must be 0 (off) or at least " +
                                std::to_string(kMinRulesRefreshS));
  c.rules_refresh_ns = refresh_s * 1'000'000'000;
  if (v.extra != nullptr) {
    c.transfer = read_transfer_settings(v.name, *v.extra, "SPOT", dry_run);
    c.transfer.ca_file = v.ca_file;
    c.transfer.insecure_tls = v.insecure_tls;
  }
  return c;
}

}  // namespace fastmm::venues::binance
