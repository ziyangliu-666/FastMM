#pragma once
// Live status for external monitors (fastmm-top). fastmm-live's control thread copies the engine's
// published stats and every venue's status into a fixed-layout snapshot a few times a second and
// writes it into a small memory-mapped file (by default under /dev/shm). Readers map the file
// read-only and retry while a write is in progress, so a monitor never blocks or slows the engine:
// the engine thread only ever touches its own Seqlocked publications. fastmm-gateway writes the
// same layout with `kind` Gateway: its venues, and in `gateway` its attachments and the account.
//
// The layout is plain old data with explicit sizes; a magic number and a version guard against
// reading a file written by an incompatible build. Bump kStatusVersion on every layout change: the
// magic and the version sit at the same offsets in every version, so a reader of another version
// refuses the file instead of misreading it.
#include "fastmm/core/latency.hpp"
#include "fastmm/core/quote_diag.hpp"
#include "fastmm/core/reject_counters.hpp"
#include "fastmm/core/transfer_lane.hpp"

#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace fastmm {

inline constexpr std::uint64_t kStatusMagic = 0x315441545353464DULL;  // "MFSSTAT1" little-endian
// 2: venue_rejects and the per-reason reject counts.
// 3: kill reasons (global and per venue), per-venue kill flags and venue_kills.
// 4: p99.9 in every latency, the multicast feed block of each venue.
// 5: the latched kill state and the PnL carried over from earlier sessions.
// 6: the operator flatten's state, the instruments it has left and the orders it has sent.
// 7: quoting presence (quoting_elapsed_ns, quoting_two_sided_ns).
// 8: `kind`, and the gateway block (attachments, the account, its positions, routing counters).
// 11: the net position per underlying ([risk.underlying], [gateway.underlying]); two more gateway
//     refusal reasons.
// 12: shared instruments (the position's traders, unattributed and unexplained parts, each
//     attachment's instruments), GatewaySelfTrade.
// 13: balances per venue and asset; GatewayBalanceShort.
// 14: the venues' mark, index and funding per derivative.
// 15: balance_withheld.
// 16: each venue's wire tick-to-trade over the last minute and the last hour.
// 17: each venue's fill audit counters.
// 18: the pool treasuries' counters.
// 19: parameter updates: applied, the last one (seq, origin, source, time), the control socket's
//     published and applied sequence numbers.
// 20: each venue's order budget (order windows and request weight: used, admitted, limit; paused)
//     and the orders its connector refused by limit; the [risk] bucket's tokens.
// 21: the quote table (per instrument: position, mid, and per side what the strategy asked for,
//     what works there, the obstacle and since when, the strategy's note) and the strategy's
//     metrics.
// 22: estimated fills: booked, pending (no execution has named them yet), forgotten.
// 23: the store: whether one runs, its rows, its errors and the records the engine dropped.
// 24: the feed's L3 book window moves (book_recentres, book_recentre_failures).
// 25: reduce-only mode (the session, the venues, the instruments it holds; per quote row).
// 26: per quote row, the [ab] arm and the parameters held as the instrument's own; the test's and
//     the arms' names.
// 27: per quote row, the instrument's home in its account pool and its pieces.
// 28: the capacity price's refusals: priced out, and observed (would have been).
// 30: the [[windows]] (open, next edge) and the tzdata release; quote obstacles 12 (window) and
//     13 (not trading).
// 31: a row for each of 31 venues (kMaxVenues) instead of 8; quote obstacle 14 (tier).
// 32: the quote, perp and gateway position tables follow the fixed part, as many rows as the
//     writer's instrument capacity (StatusTables), not 256, 32 and 256; a gateway position names
//     its attachments; a quote side's leaves for each of 31 pool accounts.
// 33: a row for each of 63 venues (kMaxVenues); kill_flags, venue_kills and reduce_only_venues
//     are 64-bit.
// 34: when --duration ends the session (ends_ns).
inline constexpr std::uint32_t kStatusVersion = 34;
inline constexpr std::size_t kStatusMaxArms = 16;  // kMaxAbArms
inline constexpr std::size_t kStatusMaxVenues = kMaxVenues;
inline constexpr std::size_t kStatusMaxRejectReasons = 6;  // per kind (risk, venue)
inline constexpr std::size_t kStatusMaxUnderlyings = 8;    // the first 8 of kMaxUnderlyings
inline constexpr std::size_t kStatusMaxBalances = 32;      // kMaxLiveBalances

enum class StatusRunState : std::uint8_t { Starting = 0, Running = 1, Stopping = 2, Stopped = 3 };
[[nodiscard]] std::string_view to_string(StatusRunState s) noexcept;
// Who writes the segment: fastmm-live (the engine's fields) or fastmm-gateway (`gateway`).
enum class StatusKind : std::uint8_t { Engine = 0, Gateway = 1 };
[[nodiscard]] std::string_view to_string(StatusKind k) noexcept;
// Venue channel states use venues::ChannelState values: 0 down, 1 connecting, 2 live, 3 stale.
[[nodiscard]] std::string_view channel_state_name(std::uint8_t s) noexcept;

struct StatusLatency {
  std::uint64_t count = 0;
  std::uint64_t p50_ns = 0;
  std::uint64_t p99_ns = 0;
  std::uint64_t p999_ns = 0;
  std::uint64_t max_ns = 0;
};

// Multicast feed of a venue (nasdaq_itch); `state` 0 for the other venues. Mirrors
// venues::VenueFeedStatus.
struct StatusFeed {
  std::uint8_t state = 0;     // venues::FeedState: 0 none, 1 down, 2 snapshot, 3 live, 4 lost
  std::uint8_t backend = 0;   // 0 kernel, 1 af_xdp, 2 dpdk, 3 af_packet
  std::uint8_t xdp_mode = 0;  // net::XdpMode: 1 zerocopy, 2 native_copy, 3 generic
  std::uint8_t pad_[5] = {};
  std::uint64_t packets = 0;
  std::uint64_t bytes = 0;
  std::uint64_t line_packets[2] = {0, 0};
  std::uint64_t line_duplicates[2] = {0, 0};
  std::int64_t line_skew_mean_ns[2] = {0, 0};
  std::int64_t line_skew_max_ns[2] = {0, 0};
  std::uint64_t gaps = 0;
  std::uint64_t recovered = 0;
  std::uint64_t unrecovered = 0;
  std::uint64_t snapshot_recoveries = 0;
  std::uint64_t recovery_overflows = 0;
  std::uint64_t reorder_high_water = 0;
  std::uint64_t requests = 0;
  std::uint64_t malformed = 0;
  std::uint64_t book_errors = 0;
  std::uint64_t book_recentres = 0;
  std::uint64_t book_recentre_failures = 0;
  StatusLatency kernel_to_t0;
  std::uint64_t xdp_rx_dropped = 0;
  std::uint64_t xdp_rx_invalid_descs = 0;
  std::uint64_t xdp_rx_ring_full = 0;
  std::uint64_t xdp_fill_ring_empty = 0;
  std::uint64_t xdp_fallback = 0;
};

// One reason's reject count (`reason` holds a RejectReason value); count 0 marks an unused entry.
struct StatusRejectCount {
  std::uint64_t count = 0;
  std::uint8_t reason = 0;
  std::uint8_t pad_[7] = {};
};

// One window of a venue's limits (RateWindow): its length, the count used in it, what the
// connector admits (its cap, below the venue's limit) and the venue's limit; limit 0: the venue
// declares no such window. These count requests in a time window, not open orders.
struct StatusWindow {
  std::int64_t window_ms = 0;
  std::int64_t used = 0;
  std::int64_t admits = 0;
  std::int64_t limit = 0;
};

struct StatusVenue {
  char name[24] = {};
  std::uint8_t md = 0;
  std::uint8_t user = 0;
  std::uint8_t order = 0;
  std::uint8_t killed = 0;       // this venue's kill switch is engaged
  std::uint8_t kill_reason = 0;  // KillReason it was tripped for
  std::uint8_t pad_[3] = {};
  std::uint32_t books_synced = 0;
  std::uint32_t books_total = 0;
  std::uint64_t md_messages = 0;
  std::uint64_t resyncs = 0;
  std::uint64_t orders_sent = 0;
  std::uint64_t cancels_sent = 0;
  std::uint64_t replaces_sent = 0;
  std::uint64_t order_events = 0;
  std::uint64_t reconnects = 0;
  std::uint64_t rest_errors = 0;
  std::uint64_t rate_limit_cooldowns = 0;
  std::int64_t clock_offset_ms = 0;
  // The fill audit ([venues.<name>] fill_audit_interval_s, live/fill_auditor.hpp): audits done and
  // not done, and the executions found missing, phantom, differing and booked twice.
  std::uint64_t fill_audits = 0;
  std::uint64_t fill_audit_failures = 0;
  std::uint64_t fill_audit_missing = 0;
  std::uint64_t fill_audit_phantom = 0;
  std::uint64_t fill_audit_mismatched = 0;
  std::uint64_t fill_audit_duplicates = 0;
  // The account's order budget as its connector last published it (OrderBudget, which counts
  // what it has sent; the engine's ctx.order_budget adds the orders on their way to it):
  // budget_known 0 when none was published (a backtest, a gateway attachment).
  StatusWindow orders_10s;
  StatusWindow orders_1m;
  StatusWindow orders_1d;
  StatusWindow weight;
  std::uint8_t budget_known = 0;
  std::uint8_t budget_paused = 0;  // the venue asked for a pause (429, -1003) or REST stopped (418)
  std::uint8_t pad1_[6] = {};
  // Orders and replaces the connector's own limiter refused (VenueRateLimit, never sent), by the
  // limit that refused them.
  std::uint64_t refused_weight = 0;
  std::uint64_t refused_orders_10s = 0;
  std::uint64_t refused_orders_1m = 0;
  std::uint64_t refused_orders_1d = 0;
  std::uint64_t refused_paused = 0;
  StatusLatency wire_tick_to_trade;     // the session's
  StatusLatency wire_tick_to_trade_1m;  // the last minute's (60-70 s)
  StatusLatency wire_tick_to_trade_1h;  // the last hour's (60-70 min)
  StatusFeed feed;
};

// The net position in one base asset ([risk.underlying.<name>], [gateway.underlying.<name>]) over
// every instrument that counts towards it; an unused entry has an empty name.
struct StatusUnderlying {
  char name[16] = {};
  std::uint8_t known = 0;  // 0: an inverse contract with a position has no current mark
  std::uint8_t pad_[7] = {};
  std::int64_t net_raw = 0;      // Qty raw (1e-8), base units, signed
  std::int64_t max_net_raw = 0;  // the limit applied now; 0: none
};

// One asset of a venue's account (core/balance_book.hpp): the engine's estimate of free, locked
// and total (the gateway's over every attached strategy), the venue's equity and maintenance
// margin, raw amounts in the asset. An unused entry has an empty asset and account 0.
// The pool treasuries ([venues.<primary>.treasury], core/treasury.hpp), summed over the pools:
// transfers planned, sent, done, failed and timed out, plans the limiter held back, requests and
// ledger writes that failed, and transfers in flight now. All zero without a treasury.
struct StatusTreasury {
  std::uint32_t pools = 0;  // treasuries running
  std::uint32_t in_flight = 0;
  std::uint64_t plans = 0;
  std::uint64_t dry_run_plans = 0;
  std::uint64_t sent = 0;
  std::uint64_t done = 0;
  std::uint64_t failed = 0;
  std::uint64_t timed_out = 0;
  std::uint64_t limited = 0;
  std::uint64_t errors = 0;
};
static_assert(sizeof(StatusTreasury) == 72);

struct StatusBalance {
  char asset[12] = {};
  std::uint8_t venue = 0;    // index into venues
  std::uint8_t account = 0;  // the venue's account-wide margin, valued in `asset`
  std::uint8_t known = 0;    // the venue has reported it
  std::uint8_t pad_ = 0;
  std::int64_t free_raw = 0;
  std::int64_t locked_raw = 0;
  std::int64_t total_raw = 0;
  std::int64_t equity_raw = 0;
  std::int64_t maintenance_raw = 0;
  std::int64_t as_of_ns = 0;  // venue time of the last report
};
static_assert(sizeof(StatusBalance) == 64);

// One derivative's venue mark, index and funding (core/perp_book.hpp) as the engine (or the
// gateway's account) last received them; ages at the time of the snapshot, -1: never reported.
struct StatusPerp {
  char symbol[24] = {};
  std::uint8_t venue = 0;           // index into venues
  std::uint8_t valued_at_mark = 0;  // the position is valued at the mark now
  std::uint8_t mark_stale = 0;      // older than [accounting] stale_mark_ms
  std::uint8_t funding_stale = 0;   // older than stale_funding_ms
  std::uint32_t pad_ = 0;
  std::int64_t mark_raw = 0;
  std::int64_t index_raw = 0;
  double funding_rate = 0.0;  // per funding interval, decimal
  std::int64_t funding_interval_ns = 0;
  std::int64_t next_funding_ns = 0;  // venue time; 0: continuous or not reported
  std::int64_t open_interest_raw = 0;
  std::int64_t mark_age_ns = -1;
  std::int64_t funding_age_ns = -1;
  std::uint64_t reports = 0;
};
static_assert(sizeof(StatusPerp) == 104);

// ---- fastmm-gateway ---------------------------------------------------------------------------

inline constexpr std::size_t kStatusMaxAttachments = 16;  // gw::kMaxAttachments
static_assert(kStatusMaxAttachments <= 16, "StatusPosition::attachments has a bit for each");
// The gateway's refusals, counted per attachment and per venue in this order.
inline constexpr std::size_t kStatusGatewayRefusals = 11;
inline constexpr RejectReason kStatusGatewayRefusalReasons[kStatusGatewayRefusals] = {
    RejectReason::GatewayNotOwner,
    RejectReason::GatewayAccountKilled,
    RejectReason::GatewayOpenNotional,
    RejectReason::GatewayGrossNotional,
    RejectReason::GatewayNetNotional,
    RejectReason::GatewayRateLimit,
    RejectReason::GatewayFxRateUnknown,
    RejectReason::GatewayUnderlyingNet,
    RejectReason::GatewayUnderlyingMarkUnknown,
    RejectReason::GatewaySelfTrade,
    RejectReason::GatewayBalanceShort};

// One attached strategy.
struct StatusAttachment {
  char engine[32] = {};  // its [engine] name
  std::uint32_t pid = 0;
  std::uint32_t id = 0;  // the gateway's attachment number
  std::uint16_t epoch = 0;
  std::uint8_t blocks = 0;  // its engine blocks when idle (spin_mode = "adaptive")
  std::uint8_t pad_[5] = {};
  std::int64_t attached_ns = 0;  // wall clock
  std::uint64_t md_dropped = 0;  // market-data events its rings dropped, every venue
  std::uint64_t refused[kStatusGatewayRefusals] = {};  // its orders the gateway refused, by reason
};

// The account's position in one instrument of the gateway's table.
struct StatusPosition {
  char symbol[24] = {};
  std::uint8_t venue = 0;         // index into venues
  std::uint8_t shared = 0;        // [gateway.shared]: several strategies may trade it
  std::uint16_t owner_epoch = 0;  // the one attachment that trades it, 0 for none or several
  std::uint16_t traders = 0;      // attachments trading it
  std::uint16_t attachments = 0;  // bit n: attachments[n] trades it
  [[nodiscard]] bool traded_by(std::size_t attachment) const noexcept {
    return attachment < kStatusMaxAttachments && ((attachments >> attachment) & 1U) != 0;
  }
  std::int64_t qty_raw = 0;  // Qty raw (1e-8), signed: the account's (the venue's when it reports)
  // A shared instrument: what the account booked that no strategy holds (executions naming no
  // order, orders of sessions no attachment claims), and what the account's position differs from
  // the strategies' positions plus that (0 when the books agree).
  std::int64_t unattributed_raw = 0;
  std::int64_t unexplained_raw = 0;
};

// One venue as the gateway routes it.
struct StatusGatewayVenue {
  std::uint64_t md_discarded = 0;     // market data with nothing attached
  std::uint64_t order_discarded = 0;  // order events with nothing attached
  std::uint64_t unrouted = 0;         // order events for no attachment
  std::uint64_t gateway_cancels = 0;  // cancels the gateway sent itself
  std::uint64_t untracked = 0;        // orders its order table had no room for
  std::uint64_t stale_replays = 0;    // replayed fills older than their owner's history
  std::uint64_t account_skipped = 0;  // replayed fills the account's seed holds
  std::uint64_t account_md_lost = 0;  // times the account's books started over
  std::uint64_t refused[kStatusGatewayRefusals] = {};
  // The account on this venue, Notional raw.
  std::int64_t realized_raw = 0;
  std::int64_t unrealized_raw = 0;
  std::int64_t fees_raw = 0;
  std::int64_t gross_raw = 0;
  std::int64_t net_raw = 0;
};

struct StatusGateway {
  std::uint32_t attachment_count = 0;
  std::uint32_t pad1_ = 0;
  // The account's kill switch is tripped ([gateway] max_loss or an operator's kill); its reason is
  // the snapshot's kill_reason, kill_latched says the kill file records it.
  std::uint8_t kill_active = 0;
  std::uint8_t pad_[7] = {};
  // The account over every venue, Notional raw: net_pnl = carry + realized + unrealized - fees
  // (the snapshot's pnl fields).
  std::int64_t net_pnl_raw = 0;
  std::int64_t gross_raw = 0;
  std::int64_t net_raw = 0;
  std::int64_t trip_net_raw = 0;  // the net PnL at the trip
  // [gateway] limits, raw; 0 off.
  std::int64_t max_loss_raw = 0;
  std::int64_t max_gross_raw = 0;
  std::int64_t max_net_raw = 0;
  std::int64_t max_open_notional_raw = 0;
  StatusGatewayVenue venues[kStatusMaxVenues];
  StatusAttachment attachments[kStatusMaxAttachments];
  // The account's net position per [gateway.underlying], over every venue.
  StatusUnderlying underlyings[kStatusMaxUnderlyings];
};

// One [[windows]] window (kind Engine): open now or not, and the next instant it opens or closes.
struct StatusTimeWindow {
  char name[33] = {};
  std::uint8_t action = 0;  // WindowAction
  std::uint8_t open = 0;
  std::uint8_t pad_[5] = {};
  std::int64_t next_edge_s = 0;  // UTC seconds; kNoEdge: never again
};
inline constexpr std::size_t kStatusMaxWindows = 32;  // kMaxWindows

// One instrument of the quote table (kind Engine): LiveQuoteInstrument with its symbol.
struct StatusQuote {
  char symbol[24] = {};
  LiveQuoteInstrument q;
};

// The fixed part of the snapshot. The file holds it, then the quote and perp tables.
struct StatusFixed {
  std::uint64_t magic = kStatusMagic;
  std::uint32_t version = kStatusVersion;
  std::uint32_t pid = 0;
  std::uint64_t session_id = 0;
  std::int64_t started_ns = 0;  // wall clock
  std::int64_t updated_ns = 0;  // wall clock of the last publish
  std::int64_t ends_ns = 0;     // wall clock --duration ends the process at; 0: no end
  StatusRunState state = StatusRunState::Starting;
  std::uint8_t dry_run = 0;
  std::uint8_t venue_count = 0;
  std::uint8_t kill_reason = 0;  // KillReason of the global kill switch (0 while not set)
  // A max-loss trip is latched in the durable kill state: the next start refuses to trade until an
  // operator clears it (core/session_state.hpp).
  std::uint8_t kill_latched = 0;
  // Operator flatten (fastmm-ctl flatten): FlattenState, how many instruments in its scope still
  // hold a position and how many reduce-only orders it has sent.
  std::uint8_t flatten_state = 0;
  StatusKind kind = StatusKind::Engine;
  // Reduce-only mode (fastmm-ctl reduce-only): 1 for the whole session; the venues it was turned
  // on for (bit per venue id) and how many instruments it holds through any scope.
  std::uint8_t reduce_only = 0;
  std::uint32_t flatten_instruments_left = 0;
  std::uint64_t flatten_orders = 0;
  std::uint64_t reduce_only_venues = 0;
  std::uint32_t reduce_only_instruments = 0;
  char engine_name[32] = {};
  char strategy[32] = {};
  // engine
  std::uint64_t events = 0;
  std::uint64_t book_updates = 0;
  std::uint64_t orders_sent = 0;
  std::uint64_t cancels_sent = 0;
  std::uint64_t replaces_sent = 0;
  std::uint64_t fills = 0;
  std::uint64_t risk_rejects = 0;
  std::uint64_t kills = 0;
  std::uint64_t kill_flags = 0;  // bit 0 global, bit 1 + venue id per venue
  std::uint64_t venue_kills = 0;
  std::int64_t realized_pnl_raw = 0;  // Notional raw (1e-8)
  std::int64_t unrealized_pnl_raw = 0;
  std::int64_t fees_raw = 0;
  // Net PnL of earlier sessions that [risk] max_loss is measured against on top of this one's.
  std::int64_t pnl_carry_raw = 0;
  // [risk] max_loss as the engine applies it now; zero when off (and for a gateway, whose limit is
  // gateway.max_loss_raw).
  std::int64_t max_loss_raw = 0;
  std::uint64_t venue_rejects = 0;
  // Quote News held back because the balance no longer covered them (RunnerStats).
  std::uint64_t balance_withheld = 0;
  // Fills booked as estimates from a cum_qty no fill message reported, the orders whose estimate
  // no execution has named yet, and estimates the OMS forgot before one did (RunnerStats).
  std::uint64_t estimated_fills = 0;
  std::uint64_t estimates_pending = 0;
  std::uint64_t estimates_forgotten = 0;
  // [capacity]: orders and moves refused below the price of their order slot, and those that
  // would have been (observe mode, or moves under mode = "new") (RunnerStats).
  std::uint64_t capacity_priced_out = 0;
  std::uint64_t capacity_observed = 0;
  // [storage]: store_enabled 1 when a backend records the session (0: backend = "none", a dry
  // run, a warm standby before it takes over); the rows it wrote, the writes that failed
  // (Backend::errors) and the records the engine dropped because the ring to it was full
  // (records_dropped). A restart restores positions from the store: an error or a drop means it
  // restores from an incomplete record.
  std::uint8_t store_enabled = 0;
  std::uint8_t pad4_[7] = {};
  std::uint64_t store_rows = 0;
  std::uint64_t store_errors = 0;
  std::uint64_t store_dropped = 0;
  // The most frequent reasons, most frequent first; the totals above include reasons that did not
  // fit (set_status_rejects).
  StatusRejectCount risk_reject_reasons[kStatusMaxRejectReasons];
  StatusRejectCount venue_reject_reasons[kStatusMaxRejectReasons];
  // Time-weighted quoting presence: elapsed since the first order rested, and how much of it had a
  // live order on both sides. A market-maker programme's rebate is measured this way.
  std::int64_t quoting_elapsed_ns = 0;
  std::int64_t quoting_two_sided_ns = 0;
  // Strategy parameter updates (ParamUpdateMsg) the engine has applied, and the last one: its
  // publisher's sequence number, when it was applied (wall clock in a live session), its origin
  // (ParamUpdateMsg::Origin) and source. The control socket's publisher: the publish_seq of the
  // last update it sent, and of the last the engine has applied; equal once nothing is pending.
  // The [risk] orders_per_sec bucket every account shares: whole tokens left (-1: no limit), how
  // long until the next while it is empty, and its rate and burst as the engine applies them now.
  std::int64_t risk_tokens = -1;
  std::int64_t risk_token_wait_ns = 0;
  std::uint32_t risk_orders_per_sec = 0;
  std::uint32_t risk_burst = 0;
  std::uint64_t param_updates = 0;
  std::uint64_t param_last_seq = 0;
  std::int64_t param_last_ns = 0;
  std::uint64_t param_control_published = 0;
  std::uint64_t param_control_applied = 0;
  std::uint8_t param_last_origin = 0;
  std::uint8_t pad3_[7] = {};
  char param_last_source[40] = {};
  // [ab]: the test's name and its arms' (empty: no test); a quote row's arm indexes them.
  char ab_test[40] = {};
  char ab_arms[kStatusMaxArms][24] = {};
  StatusLatency latency[static_cast<std::size_t>(LatencyInterval::Count)];
  StatusVenue venues[kStatusMaxVenues];
  // [risk.underlying]: the session's net position per underlying (kind Engine).
  StatusUnderlying underlyings[kStatusMaxUnderlyings];
  // The balance table: the engine's, or the gateway's accounts over every venue.
  std::uint32_t balance_count = 0;
  std::uint32_t pad1_ = 0;
  StatusBalance balances[kStatusMaxBalances];
  // kind Gateway only, zero in an engine's segment. A gateway fills the header (pid, times, state,
  // dry_run, engine_name, venue_count, venues), kill_reason, kill_latched, kill_flags (bit 0 while
  // the account is killed) and the PnL fields with the account's, and leaves the rest zero.
  StatusGateway gateway;
  // kind Engine: the pool treasuries of fastmm-live.
  StatusTreasury treasury;
  // kind Engine: the pools' transfer lanes and sweeps (core/transfer_lane.hpp).
  LaneStatus lanes;
  // kind Engine: the strategy's metrics (ctx.metric).
  std::uint32_t metric_count = 0;
  std::uint32_t pad2_ = 0;
  LiveMetric metrics[kMaxStrategyMetrics];
  // kind Engine: the [[windows]] in the configuration's order, and the tzdata release the build
  // evaluates their zones with.
  std::uint32_t window_count = 0;
  std::uint32_t pad5_ = 0;
  char tzdata[16] = {};
  StatusTimeWindow windows[kStatusMaxWindows];
};
static_assert(std::is_trivially_copyable_v<StatusFixed>);
// Every version keeps the magic and the version at these offsets (after the 8-byte sequence).
static_assert(offsetof(StatusFixed, magic) == 0 && offsetof(StatusFixed, version) == 8);

// The snapshot a writer publishes and a reader gets: the fixed part and the two tables, whose
// length is the session's (the writer keeps as many rows as it was opened with, StatusTables).
struct StatusSnapshot : StatusFixed {
  // kind Engine: every instrument of the table in id order.
  std::vector<StatusQuote> quotes;
  // The perp table: the engine's, or the gateway's accounts over every venue.
  std::vector<StatusPerp> perps;
  // kind Gateway: the account's position in every instrument of the gateway's table.
  std::vector<StatusPosition> positions;
};

// How many rows of each table a status file has room for; a writer makes them when it opens the
// file, from the process's instrument capacity (max_instruments()) unless told otherwise.
struct StatusTables {
  std::uint32_t quotes = 0;
  std::uint32_t perps = 0;
  std::uint32_t positions = 0;
};

// Copies `s` into a fixed char array, truncating and always NUL-terminating.
void set_status_name(char* dst, std::size_t capacity, std::string_view s) noexcept;
template <std::size_t N>
void set_status_name(char (&dst)[N], std::string_view s) noexcept {
  set_status_name(dst, N, s);
}
[[nodiscard]] StatusLatency to_status_latency(const LatencyStats& s) noexcept;
struct LivePerp;
// A row of a live perp table as the status file shows it, named `symbol`.
void to_status_perp(StatusPerp& out, const LivePerp& p, std::string_view symbol) noexcept;
// Fills `dst` with the kStatusMaxRejectReasons most frequent non-zero reasons of `c`.
void set_status_rejects(StatusRejectCount* dst, const RejectCounts& c);
// "MaxPosition 12, RateLimit 5" from the entries, plus "other <n>" for rejects of reasons that did
// not fit; empty if `total` is 0.
[[nodiscard]] std::string format_status_rejects(const StatusRejectCount* entries,
                                                std::uint64_t total);

// The error for a status segment of `version` when this build reads kStatusVersion.
[[nodiscard]] std::string status_version_mismatch(std::uint32_t version);

// "2026-11-30 01:30Z" of a wall clock (seconds shown when not zero), and "3h02m00s" of a length.
[[nodiscard]] std::string utc_text(std::int64_t wall_ns);
[[nodiscard]] std::string duration_text(std::int64_t ns);

// "/dev/shm/fastmm-<engine name>.status"
[[nodiscard]] std::string default_status_path(std::string_view engine_name);
// "/dev/shm/fastmm-<engine name>.gw.status": fastmm-gateway's, apart from a strategy that runs with
// the same configuration and so the same name.
[[nodiscard]] std::string default_gateway_status_path(std::string_view engine_name);

// One writer (fastmm-live's control thread). open() puts a new file at the path (a reader of the
// one before keeps it, whole, until it looks again) and close() leaves it there, so a monitor can
// still show the final "stopped" snapshot.
class StatusWriter {
 public:
  StatusWriter() noexcept = default;
  StatusWriter(const StatusWriter&) = delete;
  StatusWriter& operator=(const StatusWriter&) = delete;
  ~StatusWriter();
  // `tables` all zero: max_instruments() quote and perp rows, no positions (an engine's file).
  [[nodiscard]] bool open(const std::string& path, std::string* error, StatusTables tables = {});
  [[nodiscard]] bool is_open() const noexcept { return seg_ != nullptr; }
  [[nodiscard]] StatusTables tables() const noexcept { return tables_; }
  // A table longer than the file's room is cut to it.
  void publish(const StatusSnapshot& s) noexcept;
  void close() noexcept;

 private:
  struct Segment;
  Segment* seg_ = nullptr;
  std::size_t bytes_ = 0;
  StatusTables tables_{};
};

class StatusReader {
 public:
  StatusReader() noexcept = default;
  StatusReader(const StatusReader&) = delete;
  StatusReader& operator=(const StatusReader&) = delete;
  ~StatusReader();
  // Fails for a file too small for this version's layout; if that file holds a status segment of
  // another version, `error` names both versions.
  [[nodiscard]] bool open(const std::string& path, std::string* error);
  [[nodiscard]] bool is_open() const noexcept { return seg_ != nullptr; }
  // A consistent copy, or false if the writer kept it busy for all retries or the file does not
  // hold a compatible snapshot. The tables are resized to the rows the writer published. Follows
  // the path: once another session has put its file there, that one is opened and read.
  [[nodiscard]] bool read(StatusSnapshot& out);
  // The version of the status segment in the open file, 0 if it holds none (not yet published or
  // not a status file). Differs from kStatusVersion when a writer of another build owns the file.
  // After open() refused a file because it holds a segment of another version, that version.
  [[nodiscard]] std::uint32_t segment_version() const noexcept;
  void close() noexcept;

 private:
  struct Segment;
  const Segment* seg_ = nullptr;
  std::size_t bytes_ = 0;
  std::string path_;  // the file mapped, and which one it was
  dev_t dev_ = 0;
  ino_t ino_ = 0;
  std::uint32_t refused_version_ = 0;
};

// The snapshot as one JSON object (fastmm-top --once --json; scripts/bench-e2e.sh reads it). Every
// object has "kind"; a gateway's carries its header fields and a "gateway" object instead of the
// engine's counters.
[[nodiscard]] std::string format_status_json(const StatusSnapshot& s);

// Human-readable dashboard frame, an engine's or a gateway's by `kind`. `now_ns` is the wall clock;
// a running process that has not published for over 3 s is shown as stale. `color` adds ANSI
// colours.
[[nodiscard]] std::string format_status(const StatusSnapshot& s, std::int64_t now_ns, bool color);

}  // namespace fastmm
