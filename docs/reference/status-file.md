# Status file

`fastmm-live` publishes its live state in a memory-mapped file that `fastmm-top` and other monitors read. `fastmm-gateway` publishes its own in the same layout, with `kind` 1 and the [gateway block](#gateway-block). Code: `include/fastmm/core/status_segment.hpp`. Usage: [Monitor a session](../how-to/operations/monitor-with-fastmm-top.md), [Run behind a gateway](../how-to/operations/run-behind-a-gateway.md#monitor).

## Location and lifetime

| | `fastmm-live` | `fastmm-gateway` |
|---|---|---|
| Path | `/dev/shm/fastmm-<[engine] name>.status` | `/dev/shm/fastmm-<[engine] name>.gw.status` |
| Other path, none | `--status <path>`, `--no-status` | the same flags |
| Writer | the control thread | the main thread |

- The writer puts a new file in place of the old one at start-up (created as `<file>.new`, then renamed) and rewrites the snapshot every 250 ms.
- The engine refreshes the counters and latencies every `[engine] latency_publish_ms` (default 1 s).
- The file stays after exit; the last snapshot shows `stopped` and the final numbers.

## Reading it safely

The file holds an 8-byte sequence counter, the fixed part of the snapshot (`StatusFixed`), six u32 (`quote_room`, `perp_room`, `position_room`, `quote_count`, `perp_count`, `position_count`), then `quote_room` [quote entries](#quote-entry), `perp_room` [perp entries](#perp-entry) and `position_room` [position entries](#gateway-block). The writer sizes the tables when it creates the file: a row for every instrument the process can hold (`[engine] max_instruments`, at least 256); `fastmm-live` has no position table, `fastmm-gateway` no quote table. The first `quote_count`, `perp_count` and `position_count` rows hold the snapshot.

1. The writer makes the counter odd, writes the fixed part and the rows, then makes it even again.
2. A reader copies them and keeps the copy when the counter was even and unchanged across it; otherwise it retries.

`magic` (`0x315441545353464D`, "MFSSTAT1" little-endian) and `version` (currently 34) sit at the same offsets in every version. The layout is internal ([Public API](public-api.md)): read it with `fastmm-top` from the same build. Another version is refused:

```text
<file> was written by a different FastMM build (status segment version <n>, this fastmm-top reads version <m>)
```

## Snapshot fields

| Field | Type | Meaning |
|---|---|---|
| `magic`, `version` | u64, u32 | see above |
| `pid` | u32 | process id of the writer |
| `session_id` | u64 | the journal's session id |
| `started_ns`, `updated_ns` | i64 | wall-clock start and last publish, ns since the epoch |
| `ends_ns` | i64 | when `--duration` ends the process, ns since the epoch; 0 without one |
| `state` | u8 | 0 starting, 1 running, 2 stopping, 3 stopped |
| `dry_run` | u8 | 1 in `--dry-run` |
| `venue_count` | u8 | entries used in `venues` |
| `kill_reason` | u8 | `KillReason` of the global kill switch, 0 while it is not set (below) |
| `engine_name`, `strategy` | char[32] | NUL-terminated |
| `events`, `book_updates` | u64 | events consumed, book updates applied |
| `orders_sent`, `cancels_sent`, `replaces_sent` | u64 | order messages sent |
| `fills` | u64 | executions |
| `risk_rejects`, `venue_rejects` | u64 | orders refused by the pre-trade checks, by a venue |
| `capacity_priced_out`, `capacity_observed` | u64 | new orders and moves refused below the price of their order slot, and those the price would have refused in observe mode ([Price order capacity](../how-to/strategies/price-order-capacity.md)) |
| `estimated_fills`, `estimates_pending`, `estimates_forgotten` | u64 | fills booked from a cumulative quantity no fill message reported, at the order's price with no fee; the orders whose estimate no execution has named yet; estimates whose order the OMS forgot before one did, so that an execution replayed for it later is booked again ([Execution replay](venues/connector-behaviour.md#execution-replay)) |
| `store_enabled` | u8 | 1 while a `[storage]` backend records the session (0: `backend = "none"`, a dry run, a warm standby before it takes over) |
| `store_rows`, `store_errors`, `store_dropped` | u64 | rows the backend wrote, writes that failed, and records the engine dropped because the ring to the store was full. Either of the last two means a restart restores from an incomplete record ([Storage](storage.md#what-a-backend-guarantees)) |
| `risk_reject_reasons`, `venue_reject_reasons` | 6 x {u64 count, u8 reason} | the most frequent `RejectReason`s, most frequent first; count 0 marks an unused entry |
| `kills`, `kill_flags`, `venue_kills` | u64, u64, u64 | global kill switch trips, the current flag word, per-venue kill switch trips |
| `kill_latched` | u8 | 1 while a `max_loss` trip is latched in `[engine] kill_file` |
| `flatten_state` | u8 | operator flatten: 0 off, 1 working, 2 flat, 3 timed out, 4 stopped ([Operating a running session](../how-to/operations/operate-a-running-session.md#flatten)) |
| `flatten_instruments_left` | u32 | instruments in the flatten's scope that still hold a position |
| `flatten_orders` | u64 | reduce-only orders the flatten has sent |
| `reduce_only` | u8 | 1 while reduce-only mode holds the whole session ([Reduce-only mode](../how-to/operations/operate-a-running-session.md#reduce-only-mode)) |
| `reduce_only_venues`, `reduce_only_instruments` | u64, u32 | the venues it was turned on for (bit per venue id), and the instruments it holds through any scope |
| `kind` | u8 | 0 `fastmm-live`, 1 `fastmm-gateway` |
| `realized_pnl_raw`, `unrealized_pnl_raw`, `fees_raw` | i64 | settlement currency, or `[accounting] reporting_currency` when it is set; raw fixed point (divide by 1e8) |
| `pnl_carry_raw` | i64 | net PnL of earlier sessions that `[risk] max_loss` is measured against, from `[engine] kill_file` |
| `max_loss_raw` | i64 | `[risk] max_loss` as the engine applies it now (`fastmm-ctl limits` changes it), 0 when off; a gateway's is `gateway.max_loss_raw` |
| `quoting_elapsed_ns`, `quoting_two_sided_ns` | i64 | time since the first order rested, and how much of it had a live order on both sides; both summed over the instruments |
| `param_updates`, `param_last_seq`, `param_last_ns`, `param_last_origin`, `param_last_source` | u64, u64, i64, u8, char[40] | strategy parameter updates the engine has applied, and the last one: its publisher's sequence number, when it was applied (wall clock), its origin (0 the strategy's publisher, 1 the control socket) and its `--source` ([Confirm a parameter change](../how-to/operations/operate-a-running-session.md#confirm-a-parameter-change)) |
| `param_control_published`, `param_control_applied` | u64, u64 | the sequence number of the last update the control socket sent, and of the last of those the engine has applied; equal once nothing is pending |
| `risk_tokens`, `risk_token_wait_ns`, `risk_orders_per_sec`, `risk_burst` | i64, i64, u32, u32 | the `[risk] orders_per_sec` bucket every account shares: whole tokens left (-1 with the limit off), how long until the next while it is empty, and its rate and burst as the engine applies them now |
| `latency` | 7 x {count, p50_ns, p99_ns, p999_ns, max_ns} | engine latency intervals, below |
| `venues` | 63 x venue entry | below |
| `underlyings` | 8 x underlying entry | `[risk.underlying]`, in the order of the configuration's base assets: `name` (char[16], empty for an unused entry), `known` (u8: 0 while an inverse contract with a position has no mark), `net_raw` (i64, base units, signed), `max_net_raw` (i64, the limit applied now, 0 none) |
| `balance_count`, `balances` | u32, 32 x balance entry | the balance table ([below](#balance-entry)); a gateway's is the account's over every strategy |
| `ab_test`, `ab_arms` | char[40], 16 x char[24] | the `[ab]` test's name and its arms', empty without a test |
| `metric_count`, `metrics` | u32, 32 x {name char[24], value f64} | the numbers the strategy publishes with `ctx.metric`, in the order it first named them |
| `window_count`, `tzdata`, `windows` | u32, char[16], 32 x {name char[33], action u8, open u8, next_edge_s i64} | the [scheduled windows](../how-to/operations/schedule-windows.md) in the configuration's order: action (0 pull, 1 reduce_only), 1 while open, and when it next opens or closes in UTC seconds (INT64_MAX never, 0 before the engine starts); `tzdata` is the zone data's IANA release |
| `gateway` | gateway block | `kind` 1 only, zero otherwise ([below](#gateway-block)) |
| `lanes` | lane block | the pools' sweeps summed ([Sweep pieces home](../how-to/operations/sweep-pieces.md)): `pools`, `in_flight`, `used_hour`, `used_day` (u32); `planned`, `requested`, `sent`, `done`, `done_by_flows`, `failed`, `unknown`, `late`, `trips` (u64); `held_value_raw`, `moved_value_raw` (i64, quote at the mid); `breaker` (u8: 0 closed, 1 paused, 2 off, the worst pool's), `sweeping`, `dry_run`, `blocked` (u8 counts) |

After the fixed part, in the tables:

| Table | Rows | Meaning |
|---|---|---|
| quotes | `quote_count` quote entries | the quote table, one entry per instrument in the table's order ([below](#quote-entry)) |
| perps | `perp_count` perp entries | mark, index and funding per derivative that has reported ([below](#perp-entry)); a gateway's is the account's |
| positions | `position_count` position entries | `fastmm-gateway` only: the account's position in every instrument of its table ([below](#gateway-block)) |

A `fastmm-top` session is `STALE` when `state` is running and `updated_ns` is more than 3 s old.

### Balance entry

The balance table of the [balance check](../explanation/risk-model.md#balance-check).

| Field | Type | Meaning |
|---|---|---|
| `asset` | char[12] | the asset |
| `venue` | u8 | index into `venues` |
| `account` | u8 | 1: the venue's account-wide margin row |
| `known` | u8 | the venue has reported it |
| `free_raw`, `locked_raw`, `total_raw`, `equity_raw`, `maintenance_raw` | i64 | asset units |
| `as_of_ns` | i64 | venue time of the last report |

### Perp entry

The venue's view of a derivative ([Perpetuals](strategy-api.md#perpetuals)).

| Field | Type | Meaning |
|---|---|---|
| `symbol`, `venue` | char[24], u8 | the instrument and its venue's index |
| `valued_at_mark` | u8 | the position is valued at the mark now |
| `mark_stale`, `funding_stale` | u8 | the value is stale |
| `mark_raw`, `index_raw` | i64 | prices |
| `funding_rate` | f64 | per interval |
| `funding_interval_ns`, `next_funding_ns` | i64 | venue time; 0 for continuous funding |
| `open_interest_raw` | i64 | contracts |
| `mark_age_ns`, `funding_age_ns` | i64 | -1 never |
| `reports` | u64 | messages received |

### Kill flags

| Bit | Value | Meaning |
|---|---|---|
| 0 | `0x1` | global kill switch: no new orders on any venue |
| 1 + venue id | `0x2` (venue 0), `0x4` (venue 1), ... | one venue only |

### Kill reasons

`kill_reason` and each venue's `kill_reason` hold a `KillReason`, the first reason the flag was set for; the values are listed in [Errors and exit codes](errors.md#kill-reasons). `fastmm-top` shows it as `KILLED (<reason>)` next to the state and in each venue's `kill` column.

### Latency intervals

Index order of `latency`, each from the named stamps ([Architecture](../explanation/architecture.md#latency-instrumentation)):

| Index | Interval | Stamps |
|---:|---|---|
| 0 | decode | T0 (socket read) to T1 (decoded) |
| 1 | book apply | T1 to T2 (book updated on the engine thread) |
| 2 | strategy | T2 to T3 (hook returned) |
| 3 | serialize | T3 to T4 (batch handed to the transport) |
| 4 | send | T4 to T5 (push into the outbound ring; with `spin_mode = "adaptive"` also the eventfd write that wakes the network thread) |
| 5 | tick to trade | T0 to T5 |
| 6 | wire to book | T0 to T2 |

### Quote entry

What each side of an instrument asks for, what works there and what is in the way, as the engine published it (`core/quote_diag.hpp`). Prices and quantities are raw fixed point (divide by 1e8).

| Field | Type | Meaning |
|---|---|---|
| `symbol` | char[24] | the instrument |
| `instrument`, `venue` | u32, u8 | its id and its venue's index |
| `reduce_only` | u8 | 1 while reduce-only mode holds the instrument |
| `arm` | u8 | the `[ab]` arm it is in: 0 none, k + 1 arm k (`ab_arms`) |
| `own_params` | u8 | the parameters it holds values of its own for ([Strategy API](strategy-api.md#parameters-per-instrument)) |
| `home`, `pieces` | u8, u8 | its home's venue id in its account pool (255: none), and the number of other accounts that hold it ([Keep each position on one account](../how-to/operations/home-placement.md)) |
| `position_raw`, `avg_px_raw`, `realized_raw`, `unrealized_raw` | i64 | the position, its average price and PnL, settlement currency |
| `mid_raw` | i64 | the book's mid, 0 without a two-sided book |
| `sides` | 2 x side entry | buy, then sell |

Side entry:

| Field | Type | Meaning |
|---|---|---|
| `desired_px_raw`, `desired_qty_raw`, `desired_levels` | i64, i64, u8 | what the last `set_quotes` asked for: level 0's price, the quantity over every level, the levels; asked even when the engine ignored it |
| `working_px_raw`, `working_qty_raw`, `working_orders` | i64, i64, u16 | the best working quote price, the leaves of the side's quotes, how many |
| `account_qty_raw` | 31 x i64 | those leaves by pool account (0 the primary); the JSON form lists them up to the last account with leaves |
| `block` | u8 | the first obstacle: 0 quoting, 1 not wanted, 2 quoting off, 3 pulled, 4 venue killed, 5 feed lag, 6 backoff, 7 starved, 8 refused, 9 pending, 10 fill cluster, 11 hazard, 12 window, 13 not trading ([Monitoring](../how-to/operations/monitor-with-fastmm-top.md)) |
| `reason` | u8 | with `block` 8, the `RejectReason` of the refusal |
| `block_since_ns` | i64 | when `block` began (wall clock) |
| `note` | {reason char[24], budget_raw i64, set_ns i64} | the strategy's last `ctx.note_quote` on the side: its reason, the budget it gave (settlement currency, 0 none) and when |

### Venue entry

| Field | Type | Meaning |
|---|---|---|
| `name` | char[24] | `[venues.<name>]` |
| `md`, `user`, `order` | u8 | channel states: 0 down, 1 connecting, 2 live, 3 stale (market data only: a quiet user or order channel is normal and shows as live) |
| `killed`, `kill_reason` | u8, u8 | this venue's kill switch is engaged, and its `KillReason` |
| `books_synced`, `books_total` | u32 | books in sync out of subscribed |
| `md_messages`, `resyncs` | u64 | market-data messages, book resynchronisations |
| `orders_sent`, `cancels_sent`, `replaces_sent`, `order_events` | u64 | order traffic on this venue |
| `reconnects`, `rest_errors`, `rate_limit_cooldowns` | u64 | connection health |
| `clock_offset_ms` | i64 | venue clock minus local clock, ms |
| `orders_10s`, `orders_1m`, `orders_1d`, `weight` | {window_ms, used, admits, limit} (i64 each) | the account's order budget as its connector last published it (`ctx.order_budget` without the orders still on their way to it): each window's count, what the connector admits (its cap, below the venue's limit; 0 when the window is not known) and the venue's limit. These count requests in a time window, not open orders |
| `budget_known`, `budget_paused` | u8, u8 | the connector has published a budget; the venue asked for a pause (429, -1003) or REST is stopped (an IP ban) |
| `refused_weight`, `refused_orders_10s`, `refused_orders_1m`, `refused_orders_1d`, `refused_paused` | u64 | orders and replaces the connector's own limiter refused (`VenueRateLimit`, never sent), by the limit that refused them |
| `fill_audits`, `fill_audit_failures` | u64 | fill audits done, and not done (a side could not be read) ([Fill audit](configuration.md#fill-audit)) |
| `fill_audit_missing`, `fill_audit_phantom`, `fill_audit_mismatched`, `fill_audit_duplicates` | u64 | executions the venue has and the engine never booked, the engine booked and the venue does not have, that differ, that the store holds twice; each counted once |
| `wire_tick_to_trade` | {count, p50_ns, p99_ns, p999_ns, max_ns} | socket read to order write on the network thread (the return of the write that carried the order; one write per drain of the outbound ring) |
| `wire_tick_to_trade_1m`, `wire_tick_to_trade_1h` | {count, p50_ns, p99_ns, p999_ns, max_ns} | the same over the last minute (60 to 70 s) and the last hour (60 to 70 min) |
| `feed` | feed entry | multicast venues only (below); `state` 0 for the others |

### Multicast feed

The `feed` entry of a `nasdaq_itch` venue ([Nasdaq TotalView-ITCH](venues/nasdaq-itch.md)); counters are cumulative for the session.

| Field | Type | Meaning |
|---|---|---|
| `state` | u8 | 0 none (not a multicast venue), 1 down, 2 snapshot (buffering while a GLIMPSE snapshot is taken), 3 live, 4 lost |
| `backend`, `xdp_mode` | u8, u8 | 0 `kernel`, 1 `af_xdp`, 2 `dpdk`, 3 `af_packet`; the attach mode: 1 zerocopy, 2 native_copy, 3 generic |
| `packets`, `bytes` | u64 | MoldUDP64 packets accepted on every line, datagram payload bytes |
| `line_packets`, `line_duplicates` | 2 x u64 | per line A, B: packets, copies that arrived after the first copy |
| `line_skew_mean_ns`, `line_skew_max_ns` | 2 x i64 | per line: delay of a duplicate behind the first copy, ns |
| `gaps`, `recovered`, `unrecovered` | u64 | gaps declared, messages delivered from re-requests, sequences given up |
| `snapshot_recoveries`, `recovery_overflows` | u64 | GLIMPSE snapshots after the first, recovery buffer overflows |
| `reorder_high_water`, `requests` | u64 | most packets held ahead of a gap, re-request packets sent |
| `malformed`, `book_errors` | u64 | datagrams that are not MoldUDP64 packets (and bad frames on `af_packet`, `af_xdp` and `dpdk`), L3 book inconsistencies |
| `book_recentres`, `book_recentre_failures` | u64 | moves of the L3 books' price windows, summed over the books, and moves skipped because an overflow store was full ([L3 book](codecs/nasdaq.md#l3-book)) |
| `kernel_to_t0` | {count, p50_ns, p99_ns, p999_ns, max_ns} | kernel receive timestamp to T0 while live (`kernel` backend; on `af_packet`, the ring's tap time) |
| `xdp_rx_dropped`, `xdp_rx_invalid_descs`, `xdp_rx_ring_full`, `xdp_fill_ring_empty` | u64 | `XDP_STATISTICS` summed over the sockets; on `dpdk`, `xdp_rx_dropped` is the port's `imissed` plus `rx_nombuf`; on `af_packet`, the frames the ring had no room for |
| `xdp_fallback` | u64 | subscribed datagrams passed to the kernel because their RX queue has no socket |

## Shadow status

`fastmm-shadow` publishes its own file, `/dev/shm/fastmm-<[engine] name>.shadow` (`[shadow] status`), with the same sequence counter and `magic` `0x3144414853464D`, `version` 1. Layout: `include/fastmm/core/shadow_status.hpp`. `fastmm-top --name <name>` shows it under the session's status when it exists ([Shadow sweeps](../how-to/operations/shadow-sweeps.md#read-it)).

## Gateway block

A gateway (`kind` 1) fills these snapshot fields; the engine counters and latencies stay zero:

| Fields | Gateway meaning |
|---|---|
| `pid`, times, `state`, `dry_run`, `engine_name`, `venue_count`, `venues` | as for `fastmm-live` |
| `kill_flags` | bit 0 while the account is killed |
| `kill_reason`, `kill_latched` | the account's; latching needs `[gateway] max_loss` |
| `realized_pnl_raw`, `unrealized_pnl_raw`, `fees_raw`, `pnl_carry_raw` | the account's |

The gateway block:

| Field | Type | Meaning |
|---|---|---|
| `attachment_count` | u32 | entries used in `attachments` |
| `kill_active` | u8 | the account's kill switch is tripped |
| `net_pnl_raw`, `gross_raw`, `net_raw` | i64 | the account's net PnL (carried + realized + unrealized − fees), gross and net exposure |
| `trip_net_raw` | i64 | the net PnL when it tripped |
| `max_loss_raw`, `max_gross_raw`, `max_net_raw`, `max_open_notional_raw` | i64 | `[gateway]` limits, 0 off |
| `venues` | 8 x routing entry | per venue: `md_discarded`, `order_discarded`, `unrouted`, `gateway_cancels`, `untracked`, `stale_replays`, `account_skipped`, `account_md_lost` (u64), `refused` (11 x u64), and the account on that venue: `realized_raw`, `unrealized_raw`, `fees_raw`, `gross_raw`, `net_raw` |
| `attachments` | 16 x attachment | `engine` (char[32]), `pid`, `id` (u32), `epoch` (u16), `blocks` (u8: its engine sleeps when idle), `attached_ns` (i64), `md_dropped` (u64: market data its rings dropped), `refused` (11 x u64) |
| position table | `position_count` x position | after the fixed part ([above](#reading-it-safely)), one per instrument of the gateway's table: `symbol` (char[24]), `venue` (u8, index into `venues`), `shared` (u8, `[gateway.shared]`), `owner_epoch` (u16, the one attachment that trades it; 0 for none, and always for a shared one), `traders` (u16, attachments trading it), `attachments` (u16, bit n set when `attachments[n]` trades it), `qty_raw` (i64, the account's), `unattributed_raw` and `unexplained_raw` (i64, a shared one's: see [Shared instruments](../how-to/operations/run-behind-a-gateway.md#shared-instruments)) |
| `underlyings` | 8 x underlying entry | `[gateway.underlying]`: the account's net position per base asset over every venue, as the snapshot's `underlyings` |

`refused` counts in the order `GatewayNotOwner`, `GatewayAccountKilled`, `GatewayOpenNotional`, `GatewayGrossNotional`, `GatewayNetNotional`, `GatewayRateLimit`, `GatewayFxRateUnknown`, `GatewayUnderlyingNet`, `GatewayUnderlyingMarkUnknown`, `GatewaySelfTrade`, `GatewayBalanceShort` ([Reject reasons](errors.md#gateway)).

`fastmm-top --json` prints the snapshot as one JSON object, with states, kill reasons and latency intervals by name ([Command lines](cli.md#fastmm-top)); `scripts/bench-e2e.sh` reads it.
