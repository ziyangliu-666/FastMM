# Changelog

All notable changes are recorded here (Keep a Changelog format).

## [Unreleased]

### Breaking changes
- live: the gateway protocol is version 9 (63 venues, room for 8192 known executions); strategies and gateway run from the same build.
- core: the journal format is version 7 (the trading status in the instrument table, `InstrumentList` records); 0.14 does not read it.
- apps: the status file is version 34 (63 venue rows; `kill_flags`, `venue_kills` and `reduce_only_venues` are 64-bit; `ends_ns`); run `fastmm-top` from the same build as `fastmm-live`.
- core: `EngineLiveStats` has no quote or perp table; `IEngineRunner::live_quotes` and `live_perps` return them.
- python: the hot hook ABI is version 5; hooks cached for version 3 are compiled again.
- python: a hot hook that writes a float to an int `State` field raises `HotCompileError`; it dropped the fraction before.
- store: schema 16, migrated in place after a copy to `<path>.v15.bak`; its old fills have NULL decision columns.
- store: a store opened by this version does not open in 0.14.

### Added
- python: `@fastmm.hot` on `on_trade`, with `ctx.trade_side`, `trade_price` and `trade_qty`.
- python: `run_backtest(..., jit=False)` and `replay(..., jit=False)` run hot hooks as plain Python, with `print()`, `breakpoint()` and tracebacks.
- python: `fastmm.HotContext` and `fastmm.HotBook` annotate the arguments of a hot hook.
- python: `run_backtest`, `sweep` and `walk_forward` take the path of a TOML file as the config.
- python: a hot hook that reads an unknown name says where, and which name is close.
- python: the `StrategyError` of a sweep names the point that failed.
- backtest: a sweep does not wake a hot strategy without `on_trade` for trades.
- backtest: the summary says why orders were rejected or refused by `[risk]`.
- core: `InstrumentRules` events change an instrument's tick, lot, limits or trading status live.
- core: an instrument the venue does not trade is sent nothing, cancels included, until it trades.
- core: an instrument that trades again has its venue reconcile before quoting resumes.
- core: `on_instrument_rules(ctx, id, m)` runs after a rules change; Python gets `inst.trading`.
- core: `TradingStatus::ReduceOnly`: an instrument whose venue takes only reducing orders is sent no others.
- venues: a Binance USD-M symbol refused with -4400 is reduce-only for 5 minutes, not `InstrumentDisabled` and quoted on.
- venues: `Venue::refresh_rules()` reads the trading rules again while the session runs.
- venues: Binance Spot reads `exchangeInfo` every `rules_refresh_s` (60 s) and after a filter refusal.
- venues: a Binance Spot rules read refused with `-1121` finds the delisted symbol one by one and closes it.
- venues: Binance Spot's kill-switch cancel-all skips a symbol that is not trading.
- live: `[venues.<name>] rules_mismatch` adopts, warns about or refuses start-up rule differences.
- apps: `fastmm-top` and Prometheus show a side of a halted instrument as `not_trading`.
- tools: `journal_dump.py` prints `InstrumentRules` records.
- core: `[[windows]]` pulls a scope's quotes or holds it reduce-only on weekdays or dates at local time.
- core: windows take an IANA zone or POSIX rule, `end` or `duration`, `from`, `until` and `except`.
- core: the IANA tzdata (2026e) is compiled in; `tools/tzdata_gen.py` regenerates it.
- apps: `fastmm-top`, `status` and Prometheus show each window, whether it is open and its next edge.
- apps: a side a window pulls shows `window` as its quote obstacle (12).
- core: every fill record carries its order's trail: placed when and at what price, last moved, acked, what was in flight.
- core: `ctx.quote_context(id, side, {...})` publishes up to four numbers per side that each order and fill keeps.
- core: `ctx.quote_context_names({...})` names them for the store and the tools.
- core: `[engine] journal_compress = "zstd"` compresses closed journal parts to `.fmj.zst` on a background thread.
- core: `[engine] journal_max_total_bytes` caps the journals in `journal_dir`, oldest first.
- core: `JournalReader` and the `journal:` source read `.fmj.zst`, also when asked for `x.fmj`.
- core: the journal writer holds a `flock` on the part it writes.
- store: schema 16 adds the decision columns to `fills` and the `quote_context_names` table.
- apps: `fastmm-pnl fill-context` prints each fill's decision record with the context named.
- backtest: `BacktestConfig::record_ring` and `ReplayOptions::record_ring` hand out the engine's records.
- python: hot `ctx.quote_context`, `bid_context`, `ask_context` and `Strategy.quote_context_names`.
- python: `Store.fill_context()`.
- strategies: `basic_mm` publishes the mid and its inventory-skewed centre as its quote context.
- core: `[engine] md_on_demand` releases the market data of instruments nothing needs, after `md_release_s`.
- core: `ctx.need_market_data(id, on)` says whether the strategy needs an instrument's market data.
- core: a position, a working order or an FX price keeps an instrument's market data; the engine journals each `MdDemand`.
- venues: Binance Spot and USD-M unsubscribe and subscribe an instrument's streams on open connections and md copies.
- live: the venue status line reports the market-data bytes received, and each md copy its own.
- tools: `journal_dump.py` names `MdDemand` and the engine's window and md demand timers.
- core: `[engine] max_instruments` makes room for instruments listed while the session runs.
- core: an `InstrumentList` event lists an instrument at the next id, its book and state set up without allocating.
- core: instruments have a tier: `known` (no data, no orders), `watched` (top of book, no new orders), `quoted`.
- core: `on_instrument(ctx, id, e)` runs when an instrument is listed or its tier changes.
- core: `MdDemand` asks for the whole book, the top of book and trades, or nothing.
- core: a journal part opened after a listing has the instrument in its header table.
- python: `on_instrument(self, ctx, inst, kind, tier)`; `ctx.instruments`, books and positions grow with a listing.
- tools: `journal_dump.py` prints `InstrumentList` records and the listing and tier commands.
- venues: Binance Spot and USD-M read a symbol's rules for `universe add` and subscribe its streams on the open connections.
- venues: Binance Spot and USD-M keep the bookTicker and trades of an instrument at the top-of-book level.
- live: `fastmm-ctl universe add VENUE:SYM [--tier T]`, `universe tier SYM T` and `universe list`.
- core: `ctx.admit(id, tier)` and `ctx.retire(id)`: a retire holds the instrument reduce-only and drops its tier to known once nothing is left to trade.
- core: `[engine] expiry_pull_s` retires an instrument before its expiry; past it the instrument is gone and keeps its id.
- core: `on_instrument` also reports `Halted`, `Resumed`, `Expiring`, `Retired` and `Gone`.
- core: `ctx.tier`, `ctx.retiring`, `ctx.gone`, `ctx.max_instruments` and `ctx.underlying`.
- python: `ctx.admit`, `ctx.retire`, `ctx.tier`, `ctx.retiring`, `ctx.gone` and `ctx.max_instruments`; `on_instrument` kinds for halts, expiry and retires.
- live: `fastmm-ctl universe retire SYM`.
- tools: `journal_dump.py` names `Retire` and the engine's instrument-life timer.
- core: `[[universe]]` rules list the instruments a venue's list matches while the session runs, by symbol pattern, class, base, quote and expiry, at a tier.
- venues: Binance Spot, Binance USD-M and Deribit read their instrument lists every `refresh_s` for `[[universe]]`.
- venues: Deribit lists an instrument for `universe add` and subscribes its channels on the open connections.
- live: `fastmm-gateway` lists instruments for every attachment at its own ids, with `universe add` and `universe list` on its control socket.
- live: a strategy under `fastmm-gateway` claims an instrument to trade it; the gateway grants it unless another strategy trades it.
- backtest: an `[[instruments]]` entry a `[[universe]]` rule matches is listed when the data first names it.
- tools: `journal_dump.py` prints a listing's cause and the `Claim` command.
- core: `[risk.underlying."*"]` and `[gateway.underlying."*"]` give every other base asset a net limit of its own, a listed instrument's included.
- apps: `fastmm-sentinel` on a second host cancels a session's orders when its lease runs out.
- live: `[engine] sentinel`, `sentinel_lease_ms` and `sentinel_key` make a session renew a lease over UDP.
- core: a session quotes only while it holds its sentinel's lease; losing it pulls quotes and cancels orders.
- live: a clean stop releases the lease; a failed cancel-all leaves it to the sentinel's sweep.
- live: `[engine] succession = "adopt"` hands a session over without cancelling: `--takeover` sends `handoff keep`.
- core: the new session adopts an earlier session's resting orders at each venue's first reconciliation.
- core: adopted orders join the quote ladder ranked from the touch, so matching quotes keep their queue place.
- core: `ControlCommand::HandOver` stops a session sending while its orders rest for the successor.
- live: an old session cancels its kept orders if the successor has not settled them in `succession_timeout_ms`.
- apps: `fastmm-ctl handoff keep` and `succession` (settled or waiting) on the control socket.
- venues: `VenueCapabilities::adopt_orders`; Binance Spot has it and learns snapshot orders for replaces.
- core: the journal header records `adopt_venues`, so a replay adopts what the session adopted.
- tools: `journal_dump.py` names the `Lease` control.
- live: a warm standby adopts the orders of a session that died, with `succession = "adopt"`.
- live: `[engine] standby_follow` replays the running session's journal as it is written; after a crash the standby restores the strategy state where the journal ends.
- backtest: `JournalFollower` replays a journal while it grows and checks every message against the recording.
- apps: `fastmm-ctl journal` answers the path of the journal a session writes.
- core: `JournalReader::set_pull` reads past the end of what is mapped; `IEngineRunner::snapshot_strategy_state`.
- live: `LiveStrategy::make_replay` builds a strategy's runner on a replay.
- core: `[factors]` tables and `[[instruments]] loadings` keep a net exposure per risk factor, updated on every fill and order change.
- core: a factor's `max_net` refuses an order on any instrument that loads it, beta and negative loadings included.
- core: `options = "venue_delta"` or `"venue_vega"` loads options by the venue's greeks times the multiplier.
- core: a factor's `window_ms`/`max_change` holds the side that adds on every member for `hold_ms` once fills move it too far.
- core: `ctx.factor`, `exposure`, `loading`, `set_loading` and `add_factor` read and change the ledger from a strategy.
- strategies: `HedgeExecutor::why(ctx, i, now, residual)` and `Reason::ReduceOnly`; `Stats::hedge_refusals` counts refusals that pass.
- strategies: `HedgeExecutor::set_factor` hedges a factor's net exposure over the hedge instrument's loading.
- apps: `fastmm-ctl limits factor.<NAME>.max_net=...` sets a factor's limit; `underlying.<BASE>.max_net` still works.
- config: `[markets]`, `[accounts]`, `[groups]` and `[links]` describe venues by exchange account and market; each account on each market is a venue, and `[venues]` still works.
- core: `collateral = "unified"` puts an account's markets on one set of balance rows, in the engine and the simulator; the gateway refuses it.
- core: a permit table answers whether an instrument may quote; every pull, hold and reduce-only is a holder of its own over the session, a venue or an instrument.
- core: `ctx.set_permit(id, level)` holds the strategy's own `Pull`, `Hold` or `ReduceOnly` over an instrument.
- apps: the quote table's obstacle names the permit's holder: `killed`, `lease`, `params_stale`, `reconciling`, `handed_over`, `strategy` are new, `quoting_off` is the operator's pull only.
- core: `[[inputs]]` streams bring typed records from other processes to `on_input`, the latest per instrument in `ctx.input<T>`.
- core: an input older than `max_age_ms` pulls, holds or notifies on the engine's timer until its next record.
- core: `sink = "loading:<factor>"` sets factor loadings from an input stream.
- core: `[[outputs]]` streams take the strategy's `ctx.emit` records to another process.
- core: the journal records inputs as `Input` events and emitted records as `Output` events; a replay delivers the same inputs.
- core: `InputWriter` and `OutputReader` (`core/input_ring.hpp`) are the producer and reader ends of a stream's ring.
- live: the session's `fm-input` thread reads the input rings, resolves `venue:symbol` and conflates per instrument.
- python: `fastmm.InputWriter` and `fastmm.OutputReader` write and read stream records with the schema's fields.
- apps: `fastmm-top` shows an instrument held by a stale input as `input_stale`.
- tools: `journal_dump.py` prints `Input` and `Output` records.
- venues: `nasdaq_itch` `rx_backend = "af_packet"` reads the ITCH lines from a mapped `AF_PACKET` ring with `CAP_NET_RAW`.
- venues: `nasdaq_itch` `order_transport = "user_tcp"` sends OUCH over a user-space TCP on the feed's device (AF_PACKET ring, XDP socket or DPDK port).
- venues: `nasdaq_itch` with `user_tcp` and `[engine] threading = "single"` goes from datagram to order frame on one thread.
- scripts: `bench-e2e.sh --backend af_packet` and `--order-transport user_tcp`.
- bench: `BM_TickToOrder_SimCold/<KiB>` times tick to order after the core's caches and branch predictors were cleared.
- bench: `bench_json` times the USDⓈ-M bookTicker and the general path of both bookTickers.

- live: the status, `fastmm-ctl status` and Prometheus (`fastmm_ends_in_seconds`) show when `--duration` ends the process, and the log warns before it.
- deploy: alerts for a session that stopped, one that ends within the hour and an exporter that reads no status.
- store: a store records the oldest version that reads it, so `fastmm-pnl` and `fastmm.store` open a newer one that only added columns.
### Changed
- backtest: the Tardis, Binance and CSV readers split and parse a row without a loop over its bytes; four hours of BTCUSDT depth run in half the time.
- core: a decimal of up to 16 characters is parsed without a loop over its digits; 20 levels of Binance or Bybit JSON decode 12 to 15 % faster.
- core: `L2Book` finds a level in about half the cycles on recorded BTCUSDT depth, and 30 % fewer on its top 20 levels.
- core: the functions between a book update and its orders sit next to each other in the binary (`FASTMM_HOT`), so tick to order depends less on where unrelated code falls.
- venues: the Binance Spot and USDⓈ-M parsers decode a bookTicker in Binance's own layout without simdjson, 115 to 65 ns and 133 to 92 ns.
- core: `[[windows]]` and `[engine] base_flows` are engine services (`core/service.hpp`) that reach the engine through `Engine::Kernel`.
- core: a permit that blocks quoting is reported before the engine's other obstacles, the tightest first: a venue kill before a reconciliation.
- live: `fastmm-gateway` logs each venue's final line as `fastmm-live` does, books and resyncs included, and skips a `public_only` venue's cancel-all.
- core: a pool holds up to 31 accounts, not 8; the per-account tables are as wide as the widest pool.
- core: a session takes 63 venues and pool accounts, not 31; the kill switch and every set of venues is one 64-bit word.
- core: `PoolHomesPlan` keeps its per-pool tables on the heap, so `EngineConfig` stays small inside the engine.
- apps: the status file has a row for every instrument in its quote, perp and gateway position tables, not the first 256, 32 and 256.
- core: a strategy declares up to 256 parameters, not 128.
- core: the instrument tables are sized at start-up from the instrument table, no longer capped at 256.
- core: `[engine] order_slots` sets the open orders the engine holds (4096 by default, 64 to 1048576).
- core: `[risk.underlying]` and `[gateway.underlying]` take up to 255 base assets, not 8.
- core: the engine keeps its own copy of the instrument table.
- venues: a Binance Spot symbol not trading at start-up is held instead of disabled.
- core: `journal_retention_days` covers `.fmj.zst` and runs every minute in `fastmm-live`, not only at start.
- core: the OMS keeps an `OrderTrail` per order, open or recently terminal; `request_cancel` takes the send time.
- deps: zstd 1.5.7, built from source as `fastmm_zstd`.
- core: `[risk.underlying.<BASE>]` is a base-asset factor of the exposure ledger; `RiskInputs::underlying` and `RiskEngine::set_underlying` are gone.
- core: an inverse contract's base exposure uses its last mid, not refused once the book is older than `stale_md_ms`.
- store: the limit history keys a factor change `factor.<NAME>.max_net` (was `underlying.<BASE>.max_net`).

### Fixed
- core: a restarted session puts a new status file in place, so a running `fastmm-top` follows it instead of crashing on a shorter one or reading nothing.
- live: a kill state that could not be written (a full disk) is tried again until it is on disk.
- live: a control reply over 64 KiB arrives whole; one too long for a datagram is cut and says so.
- codecs: the MDP3 codec compiles again.
- sim: under `matching`, a fill that took its whole price level has a venue mid; it was left out of the spread capture and the markouts.
- python: `to_pandas()["fills"]` holds NaN, not 0, for a missing mid, and no capture against a mid of 0.
- core: a timer beyond the wheel's horizon fires at the poll that reaches its expiry, not the next.
- venues: the orders a cancel-all on order-channel loss takes out end in the engine when its replies are in, not at the reconnect.
- deploy: the systemd units do not restart `fastmm-live` after exit 9.
- configs: `deribit-testnet.toml` trades the 24 September 2027 options; its December 2026 ones expire.
- venues: with a venue's fill stream and order connection both down, the first one back no longer ends the hold on new orders.
- venues: every connector holds new orders after a private reconnect until it has reconciled, as the Binance ones did.
- net: a venue that accepts a WebSocket and drops it at once is called again with growing delays, not every 250 ms.
- venues: a Bybit HTTP 403 IP ban holds every REST request until its end, then the venue reconciles; snapshots and cancels went out into it.
- venues: REST resumes by itself after OKX or Gemini refused the IP, not at a restart.
- venues: an IP ban answered to one account of a pool holds the others' REST requests too.
- venues: Bybit, OKX, Gate and Coinbase REST requests are signed when sent, so a cancel that waited in the queue is not out of date.
- venues: orders Gemini's cancel/session took out after an order-channel loss end in the engine at its reply.
- net: an HTTP reply preceded by any 1xx, such as 103 Early Hints, is read whole, not only after a 100.
- strategies: `HedgeExecutor` no longer halts on refusals that pass (a venue not reconciled, the rate limit, a kill switch); the next instrument takes the hedge at once.
- strategies: `HedgeExecutor` waits out a reduce-only hold: hedges that add go to the next instrument, reducing ones still go, and `can_hedge` is false when none can add.
- strategies: `HedgeExecutor` starts with a maker order again after one that filled before its `taker_after` cancel, not with an IOC.
- core: `max_loss` waits for the reconciliation after an execution replay, so a position closed while the session was down no longer trips it.
- live: `[gateway] max_loss` waits for that reconciliation too.
- core: an order in flight at a kill, a lost lease or a hand-over is cancelled when the venue answers it.
- core: a replace whose reply was lost with its connection is settled by the next reconciliation.
- core: an execution that names an estimated fill takes its base-asset commission off the position, and `Fill::fee` has it.
- core: a private connection up for the first time no longer ends the hold on new orders while another's reconciliation is due.

## [0.14.0] - 2026-11-19

A group of instruments priced off one factor can pull one side of its quotes at once when it is
being picked off, and a venue's market data can arrive over redundant connections on threads of
their own, each connected to the fastest of its host's addresses.

### Added
- core: `[[risk.hazard]]` pulls one side of a group's quotes once its score reaches `threshold`.
- core: a hazard group with `mode = "log"` logs the sides it would pull and sends nothing.
- core: `ctx.hazard_add(group, side, amount)` adds evidence; `ctx.hazard(group)` reads it.
- core: `[engine] base_flows` reports or books base-asset balance changes no fill or transfer made.
- venues: `[venues.<name>] md_copies` opens redundant top-of-book connections on Binance and USD-M.
- venues: `md_copy_cpus` runs each market-data copy on a network thread of its own.
- net: `endpoint_select` connects each venue connection to the fastest of its host's addresses.
- net: `[engine] endpoint_probe_interval_s` and the other `endpoint_` keys tune the probes.
- apps: `[engine] aux_cpus` places the threads that are not the engine's or a network thread's.
- apps: `fastmm-top` and Prometheus show a side held by a hazard group as `hazard`.
- store: `[storage] retention_days` deletes old orders, snapshots, markouts and rejects.
- tools: `journal_dump.py` prints `BaseFlow` records.

### Changed
- core: the home planner balances the orders each home carries against each account's window.
- core: `plan_interval_s` defaults to 30 and `plan_lookback_h` to 1.
- core: a sweep waits `sweep_delay_ms` after the free part of a piece last changed, too.
- core: refusals for want of balance trip the sweep's breaker at ten in ten minutes.
- core: the sweep moves free balance rounded down to the lot.
- venues: Binance USD-M `md_ticker_conns` is the older spelling of `md_copies`.
- apps: with every core pinned, other threads avoid the cores of polling network threads.

### Fixed
- venues: a Binance USD-M depth event whose `pu` is the snapshot's `lastUpdateId` no longer resyncs.

## [0.13.0] - 2026-11-09

A pool of accounts can keep each spot position on its home by itself: the engine moves the pieces
there by internal transfer, held, budgeted and confirmed like orders, and sends the pool's sells home.

### Breaking changes
- apps: the status file is version 29; run `fastmm-top` from the same build as `fastmm-live`.

### Added
- core: `[venues.<primary>.pool] sweep = true` moves a spot piece to its home by internal transfer.
- core: a sweeping pool sends spot sells to the home; a piece's resting sell moves at its reprice.
- core: `[venues.<primary>.transfers]` caps a sweep's transfers per minute, hour and day.
- core: a breaker pauses the sweep after refusals, lost answers or a rate-limit answer.
- core: the engine holds each transfer out of the payer and confirms it from both accounts' flows.
- core: `[venues.<primary>.transfers] dry_run = true` journals the transfers a sweep would make.
- core: `ctx.sweeping(venue)` says whether a pool sweeps now.
- apps: `fastmm-ctl pool sweep on|off|pause VENUE` and `fastmm-ctl pool sweep SYM`.
- apps: the status file, `fastmm-top` and Prometheus show the pools' transfers and their breaker.
- backtest: a backtest simulates a pool's sweep; `summary.json` counts its `transfers`.
- sim: a simulated transfer reports a flow on each account ahead of its balances.
- venues: a refused transfer carries the venue's error code and HTTP status.
- python: `ctx.sweeping(venue)`.
- tools: `journal_dump.py` prints a lane's transfers and `PoolSweep`.

### Changed
- venues: a Binance transfer answered 429 is refused at once instead of sent again.

## [0.12.0] - 2026-11-09

A pool's home can hand the adding orders it cannot take now to another account, and
`fastmm-sim-exchange` serves a whole pool of sub-accounts with internal transfers between them.

### Added
- core: `[engine] send_token_reserve` keeps `[risk]` order tokens for the orders a strategy sends itself.
- core: `[venues.<primary>.pool] spill = "busy"` sends an adding order its home cannot take elsewhere.
- core: `spill_at` sets the share of the home's 10 s window from which adding orders spill.
- backtest: `summary.json` counts `home_spills` and `home_unavailable`.
- sim: `[sim.accounts.<name>]` serves a pool of sub-accounts, each with its own key and streams.
- sim: `[sim.master]` signs `POST` and `GET /sapi/v1/sub-account/universalTransfer` between them.
- sim: a transfer sends `balanceUpdate` and `outboundAccountPosition` to both accounts' streams.
- sim: `transfer_p_fail`, `transfer_p_lost`, `transfer_delay_ms` and `transfer_ban_after` faults.
- sim: `transfer_refused_assets` and `[sim.limits] uid_weight_per_minute` refuse transfers.
- sim: `configs/sim-pool.toml` runs a pool of five accounts.
- venues: the Binance transfer key can be an Ed25519 key (`transfer_key_type = "ed25519"`).

### Fixed
- backtest: a simulated transfer reaches an account that held none of the asset.

## [0.11.0] - 2026-11-07

A strategy's learnt state now lives in versioned checkpoints, and its parameters and `[ab]` arms can
be set per instrument. A pool of accounts can keep each position on one home account and fund it by
what its instruments need, and `[capacity]` prices every order against the account's order limits.

Highlights:
- Strategy state in versioned checkpoints, also written when the strategy asks (Added, core)
- Parameters and `[ab]` arms per instrument or group of instruments (Added, core)
- Home placement and a demand treasury for pools of accounts (Added, core)
- `[capacity]` prices each order slot against the account's order windows (Added, core)
- Shadow sweeps run variants beside a live session as its journal is written (Added, backtest)
- `HedgeExecutor` hedges with post-only orders at the touch (Added, strategies)

### Breaking changes
- python: the hot hook ABI is version 3; hooks cached for version 2 are compiled again.
- store: schema 15; a store opened by 0.11 does not open in 0.10.
- apps: the status file is version 28; run `fastmm-top` from the same build as `fastmm-live`.
- core: the `[strategy] state_file` starts with a 16-byte head; 0.10 cannot read a file 0.11 wrote.
- sim: under the queue fill models our orders at the touch show in the feed at once; results change.

### Added
- core: checkpoints and the `[strategy] state_file` record the strategy's `state_version`.
- core: a backtest, replay or live session refuses strategy state of another `state_version`.
- core: `ctx.request_checkpoint()` writes a checkpoint when the strategy asks, in C++ and Python.
- core: a checkpoint that would leave under a quarter of the journal ring free is skipped.
- core: `[strategy.overrides]` and `[strategy.groups]` set strategy parameters per instrument.
- core: `[ab.assign]` assigns arms by a list; `[ab] block_offset_s` moves the block boundaries.
- core: `[engine] markout_ms` writes the mid at each fill and horizons after it to `markouts`.
- core: `[venues.<primary>.pool] placement = "home"` keeps each position on one account of a pool.
- core: a home planner moves at most `plan_max_moves` homes every `plan_interval_s`.
- core: home moves by the planner, `fastmm-ctl pool home` and `ctx.set_home` are journaled.
- core: `HomeUnavailable` refuses an adding order whose home is out of reach.
- core: `spill = "flat"` re-homes a flat instrument whose home is out of reach.
- core: `ctx.holding`, `ctx.home`, `ctx.pieces`, `ctx.placement` and `ctx.set_home`.
- core: `[venues.<primary>.treasury] targets = "demand"` funds each account for its homes' needs.
- core: `ctx.set_funding_need(id, quote)` declares an instrument's funding need.
- core: a treasury with `reserve = true` holds each payout out of the payer's free balance.
- core: `[capacity]` prices each new order and each move against the order slot it takes.
- core: `[capacity] mode` is `"observe"`, `"new"` or `"enforce"`; the last two refuse `PricedOut`.
- core: quote levels and orders carry a value; `[capacity] value = "learned"` values the rest.
- core: `ctx.capacity(venue)` returns what an order slot on that account costs now.
- core: `[risk] fill_cluster_names` pulls one side's quotes everywhere after a burst of fills.
- core: `ctx.fill_cluster()` reports the fill-cluster guard.
- core: reduce-only mode (`[risk] reduce_only`, `fastmm-ctl reduce-only`) refuses adding orders.
- core: `ctx.reduce_only(id)` reads reduce-only mode.
- core: `[engine] quote_room_reserve` holds a quote in place while its account has few orders left.
- core: `OrderBudget::wait_ns` gives the time until the next order fits the venue's windows.
- strategies: `StateWriter` and `StateReader` write and read a strategy's state bytes.
- strategies: `HedgeExecutor` with `maker = true` hedges with post-only orders at the touch.
- strategies: `HedgeExecutor` `band` and `flat` leave a small residual unhedged.
- python: `fastmm.shadow` follows a journal with a C++ strategy or a class with hot hooks.
- python: a quote level is `(price, qty, value)` or `(price, qty, value, keep)`; `send(value=)`.
- python: `engine_stats()` counts checkpoints written and skipped.
- store: the `capacity` table holds each account's priced, sent and refused orders by minute.
- backtest: `[shadow]` and `fastmm-shadow` run variants of a strategy beside a live session.
- backtest: a shadow reports its error against the session's real fills.
- backtest: `JournalTail` and `FollowSource` read a journal while it is written.
- backtest: `[backtest] controls_from_journal` replays a session's operator commands.
- backtest: `[backtest] params_pinned` keeps the named parameters from the journal's updates.
- backtest: `[backtest] reconcile_on_unknown_cancel` follows an unknown cancel with a snapshot.
- backtest: `MultiverseWatch` reads and stops a multiverse's runs while they run.
- sim: `[backtest] transfer_p_fail`, `transfer_p_unknown` and `transfer_hang_ms` fail transfers.
- sim: `[backtest] orders_credit_fills` gives a filled order's slot back to the order windows.
- sim: `fastmm-sim-exchange` reports and enforces per-account order limits (`[sim.limits]`).
- venues: Binance Spot sizes its order windows by the account's own order limits.
- apps: `fastmm-pnl ab` reads an `[ab]` test from the store: fills, markouts and PnL per arm.
- apps: `fastmm-top` shows each instrument's arm, own parameters, home and pieces.
- apps: `fastmm-top` shows a shadow's status, and `--metrics` its `fastmm_shadow_*` gauges.
- apps: `fastmm-data mark` gives a journal's mid at each row of a CSV and horizons after it.
- live: `fastmm-ctl param` takes `--group` and `--reset`; `params --instrument` lists its own.
- tools: `tools/replay_board.py` sets a backtest over a live journal beside the session.

### Changed
- core: a parameter update for every instrument keeps the values an instrument holds as its own.
- core: a refusal for a full order window says when the window frees.
- store: a refusal repeated without a break is written less often, down to once a minute.
- backtest: `initial_state = "journal"` takes no checkpoint from after the session's first order.
- backtest: a journal read from a later part of its session warns about earlier parameter updates.
- backtest: a sweep's point with `params_from_journal` keeps the parameters it sets.

### Fixed
- core: one account's reconciliation no longer cancels and re-sends every account's quotes.
- sim: a cancel that loses its race with a fill no longer leaves the sold quantity in the balance.

### Documentation
- docs: restore a strategy's learnt state from a checkpoint.
- docs: run a live A/B test by instrument.
- docs: keep each position on one account of a pool, and fund each account by its homes' needs.
- docs: shadow sweeps: turning them on, reading them, their keys and their cost.
- docs: the home page names the features for what they do.

## [0.10.1] - 2026-10-29

### Fixed
- core: a quote replace the venue refuses backs off its side for `reject_backoff_ms`.
- core: a quote the price collar or the fat-finger band refuses backs off its side.
- core: a side in reject backoff quotes again when the backoff ends.
- backtest: a sweep over a journal no longer crashes on a depth snapshot deeper than 256 levels.
- backtest: every point of a sweep gets each message its strategy needs and equals its own backtest.
- backtest: `fastmm-data fill-check --market` keeps depth snapshots deeper than 256 levels a side.

### Documentation
- docs: the venue reference is an overview, a page on shared connector behaviour and one per venue.
- docs: the pages put steps in numbered lists and like facts in tables, with real command output.
- docs: tables, steps and hand-drawn diagrams with dark variants replace the Mermaid diagrams.
- docs: the entry pages show the architecture, memory and sweep animations.
- docs: how the benchmarks are measured moves to `bench/README.md`.

## [0.10.0] - 2026-10-28

Sweeps, walk-forwards and `[ab]` branches under the queue fill models run all their points in one
pass over the data, each with the result it gives alone, from C++ and from `@fastmm.hot` Python.
Backtests also run order by order on a day of Nasdaq TotalView-ITCH, and `alpaca` trades US stocks.

Highlights:
- Sweeps run every point in passes shared over the data, on every core (Changed, backtest)
- A sweep's point sets latency, fees and queue conservatism as well as parameters (Added, backtest)
- `fastmm-backtest --sweep --folds K` runs a walk-forward and writes `sweep.jsonl` (Added, backtest)
- `fill_model = "l3_queue"` takes queue positions from order-by-order data (Added, sim)
- `alpaca` trades US stocks on an Alpaca paper or live account (Added, venues)
- The engine turns a book update into an order in 143 ns (p50), from 159 (Changed, core)

### Breaking changes
- core: journal format 5; a journal written by 0.10 does not open in 0.9.
- python: the hot hook ABI is version 2; hooks cached for version 1 are compiled again.
- sim: a backtest no longer writes our resting quantity into the recorded book.
- sim: no book ticker is made up for our orders; results of strategies that read the book change.
- sim: `latency_md_jitter_us` draws from its own stream; results of runs that set it change.
- backtest: a journal takes the configuration's instrument ids by symbol; `remap=0` keeps its own.
- backtest: a sweep's points keep no order rows; run a point as its own backtest for its orders.
- live: `LiveOptions::confine_other_threads` is gone; a pinned session confines its other threads.

### Added
- core: `StrategyContext::watch` and `quiet_book` declare the market data a strategy ignores.
- core: `basic_mm` and `lead_mm` declare the market data they ignore.
- sim: `fill_model = "l3_queue"` takes each order's queue position from order-by-order data.
- backtest: `fastmm-backtest --sweep key=v1,v2` runs a grid; `--solo` runs its points apart.
- backtest: sweeps and walk-forwards take a list of points as well as a grid.
- backtest: a sweep's point sets `latency_*`, `p_drop`, `queue_conservatism` and the fees.
- backtest: `fastmm-backtest --sweep --folds K` runs a walk-forward; `--out` writes `sweep.jsonl`.
- backtest: `--verify K` and `fastmm.sweep(verify=K)` run K points again alone and compare them.
- backtest: `bt::run_multiverse` runs many configurations of one strategy in one pass.
- backtest: `bt::ResultHook` receives each result of a sweep as it is done.
- backtest: `bt::score_walk_forward` and `fastmm.walk_forward(metric=)` take a score function.
- backtest: the `itch` source runs a backtest over a day of Nasdaq TotalView-ITCH, every order.
- backtest: `summary.json` has `risk_rejects`, the risk checks' refusals by reason.
- backtest: the summary and report split each markout into maker and taker, and by instrument.
- backtest: a run warns of each configured instrument the data had no events for.
- backtest: `fastmm-data convert` reads any `--data` spec, several merged with `;` included.
- python: `fastmm.sweep` and `fastmm.walk_forward` run `@fastmm.hot` classes in shared passes.
- python: `ctx.quiet_book(lo, hi)` declares the band a hot `on_book` ignores.
- python: the `fastmm init` strategy declares its requote band.
- python: `summary_only=True` in `fastmm.sweep` and `fastmm.walk_forward` keeps the metrics alone.
- python: `sweep_frame` adds `kill_reason` and each horizon's `markout_bps_<label>`.
- python: `BacktestConfig.keep_orders` and `BacktestResult.instruments`.
- venues: `alpaca` trades US stocks on an Alpaca paper or live account with IEX quotes and trades.
- venues: `alpaca` replaces with PATCH and reconciles from FILL activities and positions.
- venues: `nasdaq_itch` `max_overflow_levels` sets the L3 overflow store's capacity.
- configs: `alpaca-paper.toml`, `backtest-xmm.toml` and `backtest-itch.toml`.
- scripts: `alpaca-paper-check.sh` runs the opt-in `live.alpaca` check on a paper account.
- bench: `fastmm-bench-multiverse` times a multiverse against separate backtests.
- bench: `fastmm-bench-queue-truth` scores `l2_queue` and `l3_queue` against a day of ITCH.
- bench: `fastmm-bench-l3-itch` takes `--max-overflow` and `--from` and reads files over 4 GiB.

### Changed
- core: tick to order takes 143 ns at p50, from 159.
- core: the quote manager reconciles the levels asked for and those still holding an order.
- core: the OMS keeps one map of order ids.
- core: `RecentMap` indexes its keys with 8-byte slots; 64Ki executions take 1.6 MiB, not 2.5.
- core: `OwnQuantity` keeps each order's quantity with the order; an order event never allocates.
- core: `Engine::warm_up()` touches the timer wheel and `OwnQuantity` too.
- core: the timer wheel keeps its next expiry and its poll returns inline when nothing is due.
- core: an engine holds books for its own instruments, not 256.
- core: a new level deep in an L3 book moves one block of 64 levels.
- core: `L3BookConfig::max_overflow_levels` defaults to 8192 levels per side.
- core: backtest and replay log lines carry the simulated time and name instruments `venue:symbol`.
- codecs: `ItchL2Bridge` keeps each book's top up to date as it applies messages.
- backtest: sweeps, walk-forwards and `[ab]` branches under `l2_queue` and `l3_queue` share passes.
- backtest: shared passes take runs with our orders in the feed and with jittered market data.
- backtest: the passes of a sweep that run at the same time read the data once.
- backtest: a sweep deals its points in waves of at most 128 runs a pass.
- backtest: `--threads` and `threads=` of a sweep are no longer capped at 32.
- backtest: `fastmm-backtest --sweep` says whether points share passes and prints their rejects.
- backtest: a sweep's log lines carry their run's simulated time and name its point.
- backtest: the walk-forward table gives each fold's first instant in UTC.
- backtest: fill places count resting orders only; inventory max is the peak at any fill.
- backtest: a day of data within one bar of 86,400 s has an annualised Sharpe.
- strategies: a hedge residual under every hedge instrument's minimum waits for more.
- strategies: the hedge executor's log lines name instruments `venue:symbol`.
- live: a session moves its other threads off the CPUs of the engine and network threads.
- live: `fastmm-gateway` moves its other threads off `net_cpus`.
- live: a restart takes a stock's position from its venue's report.
- live: a dry run keeps the keys of a venue whose market data needs them (`market_data_keys`).
- data: `fetch` deletes a ZIP or gzip once it is unpacked.

### Fixed
- core: an L3 book crossed by more than its window keeps its window on the touch it holds.
- codecs: ITCH P and Q trades carry `TradeMsg::kNoAggressor`.
- sim: `l2_queue` no longer fills a resting order from a trade that names no side.
- sim: `fastmm-sim-itch` timestamps count from midnight US/Eastern.
- venues: `nasdaq_itch` dates ITCH and OUCH timestamps from midnight US/Eastern, not UTC.
- venues: `nasdaq_itch` buffers only its stocks' messages while it waits for a snapshot.
- venues: a `nasdaq_itch` book that refuses an order no longer resynchronises every book.
- venues: a busy Nasdaq stock's open no longer fills the L3 overflow store.

### Documentation
- docs: Sweep performance gives time, memory and scaling on 1 to 64 cores, against 0.9.0.
- docs: How fast it is reads a 45-hour session; the benchmark results live on one page.

## [0.9.0] - 2026-10-24

A live session can now be replayed from any point: the journal records every outside input,
checkpoints included, and a backtest starts from a checkpoint to compare configurations from the
same moment. Backtests also fill resting orders the way a venue does when the book trades through.

Highlights:
- `[backtest] start_at` replays a live session from a checkpoint (Added, backtest)
- `[ab] assignment = "branch"` compares configurations from the same moment (Added, backtest)
- `l2_queue` fills a resting order when the book comes to or through it (Changed, sim)
- `[engine] stall_ms` cancels every order when the engine thread stops (Added, live)
- REST orders and cancels no longer wait behind snapshots (Fixed, venues)
- L3 and L2 books and the OMS no longer do work in proportion to their capacity (Fixed, core)

### Breaking changes
- core: `[strategy] state_snapshot_interval_s` is now `[engine] checkpoint_s`; rename the key.
- core: journal format 4; a journal written by 0.9 does not open in 0.8.
- core: status file version 24; use the `fastmm-top` of the same build.
- deploy: the systemd units are `Type=notify`; a copied unit needs the new binaries.

### Added
- core: `[engine] checkpoint_s` journals the positions and open orders of any strategy.
- core: an `AccountFlow` event records money moved in or out of an account outside its trades.
- core: `[risk] max_loss_period = "utc_day"` makes `max_loss` a budget for each UTC day.
- venues: Binance Spot `balanceUpdate` and USDⓈ-M transfers are `AccountFlow` events.
- venues: `nasdaq_itch` reports L3 window moves as `fastmm_feed_book_recentres_total`.
- live: `[engine] stall_ms` cancels every order and exits 5 when the engine thread is stuck.
- live: `fastmm-live` and `fastmm-gateway` speak sd_notify: ready, watchdog and stopping.
- live: `SIGUSR1` and `fastmm-ctl log-reopen` reopen the log file for logrotate.
- live: `fastmm-live` warns about deep CPU idle states a blocked thread would wake from.
- live: `log_irq_affinity` warns about a network interface that coalesces receive interrupts.
- backtest: `[backtest] start_at` warms up on the data and starts trading at a checkpoint.
- backtest: `[ab] assignment = "branch"` runs each arm over the same data and seed.
- backtest: `latency_from_journal` takes the session's own latencies where longer than the model.
- backtest: `latency_*_sigma` set the shape of each latency path's jitter.
- backtest: `latency_fill_us`, `_jitter_us` and `_sigma` give fills a path apart from the acks.
- backtest: `[backtest.positions]` sets the engine's positions at the start.
- backtest: `fastmm-data events` writes a session's own traffic as CSV.
- bench: `fastmm-bench-l3-itch` replays an ITCH file into L3 books with latency percentiles.

### Changed
- core: the timer wheel keeps eight slots for the engine; a strategy gets 1016.
- core: the journal writer uses `pwrite`; a spinning core no longer takes TLB shootdowns from it.
- live: venues pinned to one core share one network thread that polls them in turn.
- live: a `fastmm-ctl` command is answered in about 0.1 ms; the control loops no longer sleep.
- live: a shutdown waits for the venues to confirm its cancels; a warm handoff takes about 35 ms.
- sim: under `l2_queue` an opposite level that comes in at or through a resting order fills it.
- sim: under `matching` over recorded data a recorded trade takes the book in price-time order.
- sim: `fastmm-sim-exchange` reports only the assets an order event changed.
- backtest: `strip_own` keeps a book ticker one side of which was only ours, that side empty.
- backtest: `balances_from_journal` replays the session's flows of money and account refreshes.
- backtest: `params_from_journal` works with `[ab]`; the arms keep their parameters.
- backtest: `calibrate` prints the latency shape it fitted with.
- replay: `fastmm-replay` restores the state of a warm standby's take-over.
- python: `open_store` reads the store the engine writes, through the same reader as `fastmm-pnl`.
- python: reading a `Param` in a hook takes about 22 ns.
- scripts: `host-setup.sh tune` sets transparent huge pages to `madvise`.

### Fixed
- core: a `TimerId` of a fired timer no longer cancels the timer that reused its slot.
- core: a timer callback that cancels the next timer no longer crashes the wheel.
- core: a replay fires the journal's timers and gives them the ids they had live.
- core: an L3 book recentre moves only the levels that change sides.
- core: an L3 book's `clear()` costs the resting orders, not its capacity.
- core: an L2 book loads a deep snapshot in linear time.
- core: the OMS finds an unknown order id and an instrument's best own price in its own orders.
- core: a full balance-move buffer drops its oldest move in constant time.
- core: a journal part after the first carries the engine clock its records continue from.
- venues: REST orders, cancels and dead man's switch refreshes no longer wait behind snapshots.
- venues: a REST connection that dies fails only its request in flight.
- venues: a REST host is looked up off the network thread, and again after a failed connect.
- venues: the kill switch's cancel-all reuses one connection for every symbol.
- venues: a Binance Spot `PERCENT_PRICE` refusal is `PriceCollar`, not `InvalidTick`.
- venues: OKX's checksum book moves only the levels next to a change near the touch.
- net: TLS client connections share one context per CA bundle.
- net: DNS lookups run on at most four shared threads, off the pinned network cores.
- net: reconnect backoff jitter differs per connection.
- sim: `l2_queue` checks post-only orders against a book ticker newer than the depth.
- sim: a reduce-only order is refused on a flat or growing position and fills only down to flat.
- sim: an order under a duplicate id no longer leaves a balance held for good.
- sim: a spot market buy is held at the levels it would take.
- sim: a FOK order under self-trade prevention fills whole or not at all.
- sim: an inverse contract's entry price is the harmonic mean of its fills.
- backtest: `tardis` with `start=` begins from the book of that time.
- backtest: `strip_own` takes out orders that rested before the journal's first record.
- backtest: `strip_own` strips snapshots deeper than 256 levels a side.
- backtest: `remap=true` renumbers a journal's recorded latencies, balances and flows too.
- backtest: a CSV book-ticker row fills its own side; a delta past 256 rows a side is split.
- backtest: a CSV file streams from disk.
- backtest: sweep points, folds and branch arms start from one strategy state and write none.
- backtest: an A/B arm's per-hour figures weigh each pair by its time.
- backtest: `calibrate --backtest` counts live fees in another asset apart.
- backtest: fills after a replace count for the quote that began it.
- backtest: converting deep snapshots to an `.fmj` journal no longer stops with "ring full".
- python: a session report values each instrument at its own mark.
- python: the hot-hook cache is rebuilt when a helper or constant the hook reaches changes.
- python: the IR check refuses calls through function pointers and inline assembly.
- python: a hot hook failure names its instrument.
- python: Ctrl-C while a live session starts ends the process.
- python: `fastmm sim` passes its options on to `fastmm-sim-exchange`.
- python: balances or perp states merged into a synthetic backtest keep its market data.
- python: slow-method timings keep a bounded sample.

### Documentation
- docs: a how-to replays a live session from a checkpoint and compares configurations from it.
- docs: the production guide gives the measured cost of C-states, timer ticks and TLB shootdowns.
- docs: rotating the log of a running session.

## [0.8.0] - 2026-10-22

A/B tests of strategy parameters: an `[ab]` section runs arms side by side in `fastmm-live` and in
backtests, split by instrument, by time block or both, every order carrying its arm into the journal
and the store, and `fastmm-data ab` compares the arms with paired, resampled intervals.

### Breaking changes
- store: schema 12; a store opened by 0.8.0 does not open in 0.7.
- strategies: `StrategyEntry::PublisherFactory` takes the number of instruments.

### Added
- core: `[ab]` runs parameter arms by `instrument`, `time` block or `crossover`, live and backtest.
- live: `fastmm-ctl ab` shows the test; `ab stop` and `ab promote <arm>` end it.
- core: `ParamScope::PerInstrument` keeps a parameter set per instrument; `params(id)` reads it.
- strategies: `basic_mm` and `avellaneda_stoikov` keep their parameters per instrument.
- core: orders carry the `[ab]` arm they were sent under (`Order::arm`), in the journal too.
- store: `ab_arms`, and an `arm` column in `fills`, `orders` and `param_updates`.
- backtest: `fastmm-data ab` reads a test from its journals: markouts, net, paired intervals.
- store: an older store is copied to `<path>.v<version>.bak` before it is migrated.

### Changed
- store: `fastmm-pnl fills` and `orders` print each row's `arm`.
- backtest: the parts of a journal load in parallel.
- backtest: a book update visits only its instrument's own orders in the queue model and the OMS.

### Fixed
- backtest: `balances_from_journal` restores the balances of an account pool's members.

## [0.7.0] - 2026-10-16

A live session now refuses to start where its limits, its store or its position cannot be trusted,
and the store's health is in the status file and the metrics. Python strategy classes run in
`fastmm.sweep` and `fastmm.walk_forward`, and `fastmm init` writes a live config for Binance.

Highlights:
- keyed sessions need position and loss limits, or `allow_unlimited` (Breaking changes, live)
- a start refuses a position the store booked twice, a lost epoch file or kill file (Added, live)
- store failures in the status file, the metrics and `kill_on_failure` (Added, live)
- `fastmm.sweep` and `fastmm.walk_forward` take a `fastmm.Strategy` class (Added, python)
- `fastmm init --venue binance-demo|binance-testnet|binance` (Added, python)
- the exposure caps check an order that goes through zero (Fixed, core)

### Breaking changes
- live: a session with keys refuses to start without `[risk]` `max_position` (or
  `max_order_notional`) and `max_loss`; set `[risk] allow_unlimited = true` to run without them.
- live: `fastmm-ctl limits` turns a limit off (0, false) only with `--force`.
- live: a restored position the newest session booked twice exits 9; pass `--accept-position`.
- live: a start without `[engine] epoch_file` exits 9 while the store holds sessions of the engine.
- live: a lost `[engine] kill_file` no longer clears a `max_loss` trip the store recorded (exit 6).
- store: schema 11; a store opened by 0.7.0 does not open in 0.6.
- live: status file version 23.
- backtest: a configuration's synthetic market defaults to a book about 2.7 bps wide with 0.5 bps
  mid steps; set `[sim] spread_bps` or use `configs/backtest-example.toml` for the one-tick market.

### Added
- live: the status file and the metrics show the store's rows, failed writes and dropped records.
- live: `[storage] kill_on_failure` trips the kill switch (`StoreFailure`) when the store fails.
- deploy: `FastMMStoreFailing` alerts when the store fails a write or drops a record.
- live: the status file and the metrics show estimated fills: booked, pending, forgotten.
- live: `fastmm-ctl limits` changes `max_gross_notional`, `max_net_notional` and `check_balance`.
- store: each run-time limit change is kept with its values before and after (`limit_changes`,
  `fastmm-pnl limit-changes`).
- core: `[engine] cancel_unknown = "own"` cancels only FastMM's own unknown open orders.
- core: `flatten` works the position off while the global kill switch is set.
- venues: Hyperliquid and Lighter public trades carry the buyer and the seller the venue names
  (`TradeMsg::parties()`, `TradeView.buyer` / `.seller`), journaled and replayed.
- python: `fastmm.sweep` and `fastmm.walk_forward` take a `fastmm.Strategy` class (plain or hot
  hooks) and run its points in forked worker processes; `BacktestResult` pickles.
- python: `run_backtest`, `sweep` and `walk_forward` import a `module:Class` strategy name.
- python: `fastmm init --venue` writes `live.toml` for Binance Spot Demo Mode (`binance-demo`, the
  default), the Spot testnet (`binance-testnet`) or the real market (`binance`, with `--dry-run`).
- python: `fastmm init`'s `live.toml` has a `[backtest]` section for the journals it records, and
  `backtest.py --sweep` runs its points in parallel through `fastmm.sweep`.
- backtest: `[sim] spread_bps`, `mid_step_bps` and `depth_bps` shape the synthetic market.
- python: `BacktestConfig.set_market()` shapes the synthetic market of a config built by hand.
- docs: the Python page records real Binance BTCUSDT spot data with `--dry-run` and backtests it.

### Changed
- python: `BacktestConfig.single_instrument()` gives the synthetic market of a `[sim]` without
  keys; `fastmm init`'s strategy quotes 1 bps either side of the mid there.
- core: an estimated fill booked from a cancel ack logs a warning; an estimate no execution named
  before its order was forgotten logs an error.
- python: the `hot` extra installs pandas.

### Fixed
- core: the `[risk]` and `[gateway]` exposure caps check an order past zero (long 1, sell 100).
- core: an execution replay naming more than 64 estimated fills no longer books the oldest twice.
- core: executions after a replace (old leg, or amended to a new id) correct the earlier estimate.
- core: an execution a replay re-sends thousands of executions later is no longer booked twice.
- store: `fastmm-pnl pnl` counts each execution once.
- store: fills, positions and the day roll-up carry the account's name (`account`).
- live: a stop's venue cancel-all waits for the engine to take the kill switch.
- live: `--strategy` naming no strategy prints its error in one write.
- live: `fastmm-ctl limits` no longer turns on `max_loss` where the totals mix currencies.
- sim: a restarted `fastmm-sim-exchange` does not repeat the trade ids of its last run.
- venues: Binance orders early in a minute no longer hold the depth snapshots and reconciliations.
- venues: Binance spot replays and fill audits read myTrades of the symbols with executions only.
- venues: a Binance spot cancel refused for an order already over no longer reads every symbol.
- python: `fastmm init` names the strategy `strategy:Class` in every config.
- python: the scaffold's `testnet` is false for the real market.
- python: `fastmm.convert_data('synthetic', out, config)` records the synthetic market.
- backtest: the summary of a run without fills says so on the queue-ahead line.

### Documentation
- docs: the reference backtest outputs are this build's, and `docs.reference_output` checks them.
- docs: one table maps the metric and column names of `stats()`, `summary.json`, the CSV files,
  the numpy columns and `to_pandas()`.
- docs: a restart cancels every unknown open order on its symbols, not only FastMM's.
- docs: `compatibility.md`, `storage.md` and `status-file.md` give the current versions.

## [0.6.0] - 2026-10-13

Connectors for Hyperliquid and Lighter, both signing natively. The store and `fastmm-top` show why
an order went out or did not, and parameter changes are confirmed and kept as history.

Highlights:
- `hyperliquid` connector, main and HIP-3 dexes (Added, venues)
- `lighter` connector for Lighter perpetuals (Added, venues)
- `fastmm-top` shows per side what is asked, what works and the first obstacle (Added, live)
- every refused order is stored with the limit that refused it (Added, store)
- `fastmm-ctl param --wait`, with parameter history in the store (Added, live, store)

### Added
- venues: `hyperliquid` connector for perpetuals, main and builder-deployed (HIP-3) dexes.
- venues: Hyperliquid order signing with libsecp256k1 0.6.0, pinned and built in-tree.
- configs: `hyperliquid.toml`, BasicMM on the Hyperliquid BTC perpetual.
- venues: `lighter` connector for Lighter (zkLighter) perpetuals.
- venues: Lighter transaction signing, native and checked against the official Go signer.
- configs: `lighter.toml`, BasicMM on the Lighter NVDA perpetual.
- tools: `tools/lighter_api_key.py` registers a Lighter API key.
- live: `fastmm-top` shows the session's threads from `/proc`: CPU, core, context switches, faults.
- data: `fastmm-data analyze <live.fmj> [--json]` marks a live session's fills against its mids.
- replay: `fastmm-replay --check [--json]` lists what a replay needs, without replaying.
- store: `fastmm-pnl ledger` gives one row per execution across sessions, with its flags.
- store: `fastmm-pnl order --order <id>` shows one order's sends, refusals, fills and state.
- live: `fastmm-top` shows per side what is asked, what works and the first obstacle (v21).
- api: `ctx.note_quote` and `ctx.metric` publish the strategy's reasons and numbers live.
- store: refused orders with the limit that refused them and the budget then (schema 9).
- live: the status shows each account's order windows, refusals by limit and the risk bucket.
- store: parameter history (schema 8): `fastmm-pnl params --at`, `param-changes`, `param-diff`.
- store: `fastmm-pnl config` prints the configuration a session ran with, for a backtest of it.
- live: `fastmm-ctl param` answers `queued seq=N`; `--wait` waits for it; `params` reads them back.
- live: `param --source` names who changed a parameter, in the journal and the status file (v19).
- live: `fastmm-live` logs a topology check at start: hot threads sharing a core, and adaptive spin.
- python: `fastmm init --profile production` adds `production.toml`, tuned for a dedicated host.
- python: `fastmm sim` runs the simulated exchange; `fastmm init` writes `sim.toml` to trade it.

### Changed
- live: the network thread sends queued orders between one socket's event and the next.
- venues: a pool's accounts take their IP's shared weight without a kernel wait on each order.

### Fixed
- store: refusals of a pool's accounts in turn were counted under the first account's record.
- core: a pool order refused for a full or paused account takes no `[risk]` token.

### Documentation
- docs: the economics page, the tutorials and the `fastmm init` README give the numbers alone.
- docs: the README and Install name Linux x86-64 and run the quick start in Docker elsewhere.
- docs: Run on testnet has Hyperliquid and Lighter sections.
- docs: the README and the home page open on a two-minute film; the home page lists all three.

## [0.5.1] - 2026-10-07

### Fixed
- init: the generated README runs `pip` and `python` from the active environment.
- venues: a warm standby started early in a rate-limit minute has its books before the handoff.

## [0.5.0] - 2026-10-07

`fastmm-live --dry-run` quotes on paper, the release tarball runs on any Linux with glibc 2.28 or
newer, and `fastmm init` writes a live config next to the backtest. Python 3.9 is no longer supported.

### Breaking changes
- python: `fastmm-engine` requires Python 3.10 or newer; no cp39 wheels are built.
- live: a dry run runs as engine `<name>-dryrun`, with its own status file, socket and journal.
- live: `--dry-run` with `--standby` or `--takeover` exits with status 2.

### Added
- live: `--dry-run` quotes on paper: orders are acknowledged locally and never sent.
- live: a dry run logs what it would have sent per instrument every 5 s.
- init: `fastmm init` also writes `live.toml` (BTCUSDT on Binance Spot Demo Mode).
- init: the starter `backtest.py` takes `--config` and `--data` to replay a recorded journal.
- backtest: a kill-switch stop reports `kill_reason` and `kill_at_s` in the summary and `stats()`.
- hot: the `@fastmm.hot` check names each allocation and its line.
- logging: `[logging] status_interval_s` sets how often the per-venue status line is printed.

### Changed
- packaging: the tarball is built in `manylinux_2_28` with OpenSSL and libstdc++ linked statically.
- packaging: the tarball is tested on Ubuntu 22.04/24.04, Debian 12, Rocky 9 and Amazon Linux 2023.
- packaging: the tarball ships `fastmm-sim-exchange` and its configs; its README starts with it.
- live: a dry run leaves the keyed session's store, kill ledger, state file and instance lock alone.
- live: a planned stop logs `stopping: pulling quotes and cancelling all` at INFO.
- logging: the status line is printed every 10 s on stderr; a log file still gets it every second.
- init: the starter quotes 0.0001 BTC per side; its default backtest stays under `[risk] max_loss`.
- examples: `examples/quickstart` fetches the release tag, not `main`.

### Fixed
- logging: `[logging] file` opens the log file.
- logging: log files are flushed after each burst.
- build: `scripts/bootstrap.sh` honours `$CXX` and finds `g++-13`, `clang++-16` and later.
- python: `BacktestConfig.from_toml` accepts unset `${VAR}` in `[venues.*]`.

### Documentation
- docs: the quick start creates a virtual environment first (PEP 668).
- docs: Register a strategy installs FastMM as an SDK build without tests, benchmarks and examples.

## [0.4.0] - 2026-10-06

Account pools put several accounts of one exchange behind one venue, with a shared rate limiter, a
treasury and a hot handoff between processes. The release also adds the Gate USDT perpetual
connector, a fill audit against the venue's trade history and more realistic simulator fills.

Highlights:

- Account pools: up to 8 accounts of one exchange behind one venue (Added, venues)
- `fastmm-live --takeover` and `--standby` hand a running session to a new process (Added, live)
- A pool treasury keeps an asset spread over the accounts by internal transfer (Added, live)
- Gate USDT perpetual futures connector (Added, gate)
- Fill audit against the venue's trade history, live and in `fastmm-pnl` (Added, live)
- Simulated fills take the print's quantity, not the whole order (Breaking changes, sim)

### Breaking changes
- sim: a trade through a resting order fills the print's quantity, not the whole order.
- sim: one print is shared across our orders in price priority; backtest fills and hashes change.
- venues: `RateLimiter::weight_bucket` and `order_bucket` return `std::optional<RateBucket>`.
- live: the status file is at version 18 (fill audit and treasury counters).
- binance_usdm: an account in hedge mode exits with status 3.

### Added
- venues: `pool_of = "<primary>"` pools up to 8 accounts of one exchange behind one venue.
- venues: a pooled order goes to the account with room and the most order window left.
- venues: `Venue::transfer` moves an asset between the accounts of one exchange.
- venues: `BalanceMsg::withdrawable` caps a treasury move; USDⓈ-M reports `maxWithdrawAmount`.
- venues: `source_ip` / `source_interface` bind every connection of a venue to a local address.
- venues: `public_only = true` makes a venue market-data only, with no keys and nothing sent.
- engine: `.account(venue)` on a quote level names the pool account its order goes from.
- engine: `ctx.pool()` and `ctx.account_usable()` describe a venue's pool to the strategy.
- engine: `ctx.balance()`, `ctx.order_budget()` and `balance_room()` are per account.
- engine: `on_batch_end(ctx)`, requested by `ctx.request_batch_end()`, runs once after a burst.
- engine: a quote short of a `[risk] orders_per_sec` token is held and placed as the bucket refills.
- engine: `[engine] quote_token_reserve` keeps order tokens for other orders.
- engine: `[engine] feed_budget_per_ring` sets how many events a ring yields before the next one.
- engine: `[engine] net_spin_dedicated` lets network threads on dedicated cores busy-poll.
- engine: `[engine] rt_priority` and `net_rt_priority` run the threads under `SCHED_FIFO`.
- engine: `[engine] cpu_dma_latency_us` holds a CPU latency request for the session.
- engine: `[engine] log_irq_affinity` logs NIC queue interrupt placement at start.
- live: `--takeover`, `--standby`, `fastmm-ctl handoff` and `[engine] instance_lock`: hot handoff.
- live: a warm standby on Binance Spot runs market data and its strategy while the old one trades.
- live: `[venues.<primary>.treasury]` keeps an asset spread over a pool's accounts by transfers.
- live: a treasury has transfer limits, a crash-safe ledger and metrics.
- live: `fill_audit_interval_s` audits the stored fills against the venue's trade history.
- binance: Spot and USDⓈ-M transfer between sub-accounts with a separate transfer-only master key.
- binance: the fill audit runs on Spot and USDⓈ-M and can book the fills it finds missing.
- binance: `order_rate_threshold` (default 0.9) caps the share of the 10 s and daily order limits.
- binance_usdm: `md_ticker_conns` opens extra bookTicker connections; first copy of an update wins.
- binance_usdm: `one_way_mode = true` and `leverage = <n>` set the account up at start.
- gate: Gate USDT perpetual futures connector (`kind = "gate_usdt"`) with a dead man's switch.
- pnl: `fastmm-pnl audit --exchange <file>` exits 5 when stored fills differ from exported trades.
- journal: sessions record restored strategy state and snapshots (`state_snapshot_interval_s`).
- journal: `fastmm-replay` replays restored sessions exactly.
- backtest: the treasury runs on simulated time (`[backtest] transfer_latency_ms`, `transfers.csv`).
- backtest: `initial_state = "journal"` and `params_from_journal = true` start from a live session.
- backtest: `journal:x.fmj` reads all parts of a session split by `journal_max_bytes` as one stream.
- backtest: `journal:…,remap=1` maps a recording's instruments to the configuration's by symbol.
- backtest: `order_service_us` models per-connection order processing; `latency_cancel_us` cancels.
- backtest: `[backtest] orders_10s` / `orders_1d` simulate Binance's order-count limits.
- data: `fastmm-data calibrate` fits cancel latency, order service time and jitter from journals.
- data: `fastmm-data calibrate --from-live-state` compares runs started from live state.
- data: `fastmm-data fill-check` breaks down the fills `l2_queue` misses by markout, queue, print.
- sim: `SimExchangeServer::accepted_client_order_ids()`.
- tools: `scripts/host-setup.sh cstates` limits idle states per CPU.
- tools: `scripts/host-setup.sh irq-affinity` spreads NIC queue interrupts.

### Changed
- engine: a strategy can declare up to 128 parameters (was 64); the journal layout is unchanged.
- binance: the periodic execution replay queries only symbols with recent order activity.
- binance_usdm: a hedge-mode error names the setting and `one_way_mode`.
- binance_usdm: mixed settlement currencies without `[accounting]` print the lines to add.
- gate: a base coin label longer than the instrument field is shortened with a warning.

### Fixed
- binance: a signed REST request queued behind an execution sweep no longer fails with -1021.
- binance: pooled accounts share one request-weight window per IP.
- venues: a pooled account whose order window is full gets no automatic orders.
- venues: quotes on one pooled account are no longer sized to another's room.
- engine: a fill arriving after its order was cancelled marks it `Filled` and updates the store.
- sim: fees are charged on the contract's notional including its multiplier.
- journal: a journal with more parameters than the reader supports opens.
- journal: every journal refusal says which check failed.
- backtest: `--data "a;b"` no longer corrupts memory on depth snapshots deeper than 256 levels.

### Documentation
- docs: the README is rewritten around the engine's features.
- docs: How fast it is, a new page, shows the latency and load of a production session.

## [0.3.0] - 2026-10-03

This release adds OKX and Coinbase connectors, cross-venue hedging with `HedgeExecutor` and the
`xmm` strategy, balances, margin and perpetual mark and funding for strategies, and exact fill
recovery after a restart. Unknown configuration keys are now errors.

Highlights:

- OKX perpetual swaps and both Coinbase APIs (Added, okx and coinbase)
- `HedgeExecutor` and the `xmm` strategy: quote on one venue, hedge on another (Added, strategies)
- Balances, margin and perpetual mark, index and funding reach every strategy (Added, engine)
- Strategy state persists across sessions (Added, engine)
- Fills made during an outage are booked after a restart on Binance and Bybit (Added, venues)
- An unknown configuration key is an error (Breaking changes, config)

### Breaking changes
- config: an unknown key or section is an error with its line number, `[strategy.params]` included.
- config: `BacktestConfig.from_toml` raises `ConfigError` on an unknown key.
- config: a venue with `stale_ms` above `dead_ms`, or `stale_ms = 0`, is refused at start-up.
- net: user-space TCP is removed: `order_transport = "user_tcp"` is refused; OUCH uses kernel TCP.
- strategies: `lead_mm` no longer has the `own_in_feed` parameter.
- core: `sim::FeeModel` is renamed `FeeTable` (`core/fees.hpp`).
- core: `validate_venues` no longer takes a warnings argument.
- build: `FASTMM_BUILD_NET=ON` needs `make` to build liburing from source.
- gateway: attach protocol version 7; strategies and `fastmm-gateway` must be upgraded together.

### Added
- okx: OKX v5 connector for USDT-margined perpetual swaps, with fill replay and `cancel-all-after`.
- coinbase: Coinbase Advanced Trade connector (`kind = "coinbase_advanced"`, spot, CDP keys).
- coinbase: Coinbase Exchange connector (`kind = "coinbase_exchange"`, spot, sandbox).
- strategies: `xmm` quotes one venue and hedges with IOC orders on another (`xmm-demo.toml`).
- strategies: `HedgeExecutor` hedges across several instruments with failover, halt and de-risking.
- examples: `examples/cpp/hedged_mm.cpp`, a quoter on one venue hedged on two others.
- engine: `ctx.mark`, `ctx.funding` and `on_perp_state` carry a perpetual's mark, index and funding.
- engine: `[accounting] mark` values positions at the venue's mark.
- engine: `ctx.balance`, `ctx.margin` and `on_balance`: balances and margin from every connector.
- engine: `state()` / `restore()` and `[strategy] state_file` keep strategy state across sessions.
- engine: `on_risk_reject` reports orders refused by `[risk]`.
- engine: `ctx.order_budget(venue)` shows the remaining order and request-weight budget.
- engine: `ctx.fees`, `ctx.risk_headroom` and `ctx.venue_health`: fees, risk room and feed lag.
- engine: execution view: `ctx.own_qty`, `ctx.best_ex_self`, `ctx.queue_ahead`, `ctx.order_times`.
- engine: `[accounting]` converts several settlement currencies to `reporting_currency` through FX.
- risk: `[risk] check_balance` (default on) refuses orders the balance cannot cover.
- risk: `[risk.underlying.<BASE>] max_net` limits the net position in one base asset across venues.
- risk: `[risk] max_feed_lag_ms` pulls quotes while a venue's market data lags.
- gateway: `[gateway.underlying.<BASE>] max_net` does the same for the account behind a gateway.
- gateway: `[gateway.shared."<venue>:<symbol>"]` shares one instrument between strategies, with STP.
- ctl: `fastmm-ctl limits underlying.<BASE>.max_net=...` sets the limit on a running session.
- venues: perpetual state comes from Binance USDⓈ-M, OKX, Bybit, Deribit and Gemini.
- venues: a reconciliation on Binance Spot, USDⓈ-M and Bybit books the fills made during an outage.
- venues: a restart restores the position.
- venues: `api_passphrase` credential for venues that need one (OKX, Coinbase Exchange).
- venues: a book checksum mismatch resyncs the book.
- binance: `amend_keep_priority` reduces an order's quantity in place and keeps its queue position.
- binance: `fetch_fees = true` on Spot reads the account's commission rates at start-up.
- binance_usdm: venue-side dead man's switch, `dead_mans_switch_ms`, on by default.
- binance_usdm: a lost dead man's switch countdown kills the venue.
- binance_usdm: `post_only_rpi = true` sends RPI post-only orders.
- binance_usdm: `TRADIFI_PERPETUAL` contracts are accepted.
- bybit: venue-side dead man's switch, `dead_mans_switch_s`, off by default.
- backtest: `fastmm.walk_forward` / `bt::walk_forward` run walk-forward sweeps over K time folds.
- backtest: `[backtest] md_arrival = "recorded"` replays market data at its recorded receive time.
- data: `fastmm-data calibrate` fits `l2_queue` and latencies to live journals; prints `[backtest]`.
- net: the WebSocket client and server pass the Autobahn RFC 6455 suite (`scripts/autobahn.sh`).

### Changed
- engine: a strategy can declare up to 64 parameters (was 32); one more refuses the strategy.
- cli: command lines are parsed with CLI11; numbers are validated, flags and exit codes unchanged.
- cli: `fastmm-ctl` and `fastmm-top` take `--version`.
- backtest: the `l2_queue` queue model caps queue position with the book ticker and the trade tape.
- backtest: `queue_conservatism` defaults to `[engine] queue_conservatism`.
- strategies: `xmm` does not hedge on a venue that is killed, feed-lagged or stale.
- strategies: `HedgeExecutor` sizes hedges to the remaining `max_gross_notional`/`max_net_notional`.
- store: `fastmm-pnl duplicates` and the start-up duplicate check are about 10x faster (schema 7).
- net: the io_uring backend uses liburing 2.15.
- build: zlib is no longer needed.

### Fixed
- binance: starting with many symbols stays under the request-weight limit; the IP is not banned.
- binance: combined-stream URLs with more than about 14 symbols connect.
- binance: a book no longer resyncs right after connecting.
- binance: `cancel_all()` retries after a 418 or 429.
- binance_usdm: WebSocket order placement no longer charges request weight.
- binance_usdm: history queries respect the minute's weight and `Retry-After`; a 418 stops REST.
- venues: a requote is no longer refused `BalanceShort` after a cancel ack.
- venues: order and cancel acks carry the venue's time on all connectors.
- venues: a quiet channel returning to Live no longer logs a state change every 20 s.
- store: fills with the same execution id on different venues, symbols or sides are kept (schema 5).
- store: a restart after consecutive crashes no longer books executions twice.
- store: a session killed during its start-up replay keeps its fills on the next start (schema 6).
- engine: an order's fill reported both by cumulative quantity and by execution is booked once.
- engine: `[accounting.fx]` rates from a quiet book no longer go stale (`[accounting] stale_fx_ms`).
- strategies: `HedgeExecutor` and `xmm` split a hedge larger than a `[risk]` per-order limit.
- gateway: after a restart, fills made while it was down reach the strategy that owns the order.
- gateway: orders of several strategies no longer fill the connector's order table.
- okx: funding bills with more than 8 decimals are booked.
- data: `fastmm-data fill-check` keeps fills reported after their order ended.
- net: invalid UTF-8 text and malformed close frames are rejected with close code 1007 or 1002.

## [0.2.0] - 2026-09-23

FastMM 0.2.0 adds US equities through Nasdaq ITCH and OUCH with kernel-bypass receive, Python
strategies in backtests and live sessions, and a control plane for a running session. Strategy
registration, hook signatures and the journal format change; see Breaking changes.

Highlights:

- Nasdaq ITCH 5.0 / OUCH 5.0 venue with A/B arbitration and GLIMPSE recovery (Added, venues)
- Python strategies: Numba-compiled `@fastmm.hot` hooks and slow methods, live too (Added, python)
- `fastmm-ctl` pulls, resumes, retunes, flattens or kills a running session (Added, ctl)
- Run-to-completion threading and coalesced order sends (Added and Changed, engine)
- A SQLite trading record per session, queried with `fastmm-pnl` or from Python (Added, store)
- `fastmm report` writes a run as one self-contained HTML page (Added, backtest)

### Breaking changes
- engine: a strategy library exports one registration function that calls `register_strategy<S>(r)`.
- engine: `StrategyRegistry::add` is replaced by `try_add`.
- engine: `on_trade`, `on_book_ticker`, `on_option_ticker` take `(ctx, InstrumentId, const Msg&)`.
- engine: `on_fill` takes `(ctx, const Fill&)` and `set_quotes` returns `bool`.
- engine: `ParamDesc::parse` and `format` replace `set` and `get`.
- engine: built-in strategies move to the `fastmm::strategies` library.
- engine: `make_engine_runner`, `EngineConfig`, `LiveBackend` moved; the install exports components.
- strategies: `basic_mm` bps parameters keep four decimals; its golden hashes change.
- venues: venues resolve through `VenueRegistry`; `VenueKind` and `venue_factory.hpp` are gone.
- venues: connector keys are validated per venue; a key of the wrong type stops the session.
- live: `[engine] on_kill` defaults to `"exit"`; set `"stay"` for the old behaviour.
- live: an unrequested kill switch ends the session with exit code 6, or 5 if cancel-all failed.
- journal: format version 3 (readers open 1 to 3).
- journal: `fastmm-replay` refuses unclosed or damaged journals unless given `--allow-incomplete`.
- top: status segment version 5; `fastmm-top` and `fastmm-live` must come from the same build.
- backtest: shipped configs charge Binance spot VIP 0 fees, 10 bps a side.
- backtest: each instrument pays its own venue's fees.
- codecs: `moldudp::Receiver::on_packet` takes `(line, datagram, now_ns, meta)`.
- codecs: `L3Book` is no longer a template and takes an `L3BookConfig`.
- python: the PyPI distributions are `fastmm-engine` and `fastmm-engine-live`; imports unchanged.

### Added
- venues: Nasdaq TotalView-ITCH 5.0 venue (`kind = "nasdaq_itch"`) with GLIMPSE and OUCH 5.0 orders.
- net: multicast receive backends `rx_backend = "kernel" | "af_xdp" | "dpdk"`.
- net: AF_XDP loads its own BPF program without libbpf.
- net: DPDK needs `-DFASTMM_WITH_DPDK=ON` and `spin_mode = "busy"`.
- net: unicast market-data lines on all three backends.
- net: `order_transport = "user_tcp"` (experimental): OUCH over user-space TCP, `AF_PACKET` or XDP.
- net: `dpdk_exception_port`, a DPDK kernel exception path.
- sim: `fastmm-sim-itch`, an ITCH/MoldUDP64 publisher with seeded drops, GLIMPSE and OUCH 5.0.
- codecs: `fastmm::codecs`: FIX 4.4, ITCH 5.0, MoldUDP64, SoupBinTCP, OUCH 4.2/5.0 and CME MDP 3.0.
- engine: `[engine] threading = "single"` runs reactor, engine and sends on one thread (one venue).
- engine: `[engine] timer_slack_ns`, `lock_memory`, `net_backend = "io_uring"`, `reject_backoff_ms`.
- engine: `configs/profiles/production-latency.toml` for a dedicated host.
- engine: `[engine] ack_timeout_ms` cancels orders with no ack and frees their slots and exposure.
- engine: runtime parameter updates: `ParamUpdate`, `on_params` and `[strategy] max_param_age_ms`.
- engine: `quoting.hpp` helpers, `verify_strategy<S>()`, `on_quoting` and `every`/`once` timers.
- engine: `StrategyHarness<S>` for testing strategy hooks.
- core: `Ratio` and exact literals (`100.25_px`, `5_bps`).
- core: `Fixed::from_double_checked()`, `Ratio::from_bps_checked()` and `checked_add`/`sub`/`mul`.
- core: Black-76 pricing, greeks and an implied-vol solver.
- core: inverse (coin-margined) contracts booked in their settlement coin.
- risk: `[engine] kill_file` latches a `max_loss` trip and carries cumulative PnL across restarts.
- risk: per-venue kill switch: an unusable venue pulls its quotes and refuses orders; others trade.
- risk: `KillReason` records why a kill switch tripped.
- live: a latched start exits 6 until `fastmm-live --clear-kill`; SIGHUP clears a running session.
- live: `fastmm-live --strategy` and `--param key=value`.
- live: `fastmm-live` logs what the previous session of the same name left behind before it starts.
- ctl: `fastmm-ctl` over a per-session Unix socket, scoped to the session, a venue or an instrument.
- ctl: `pull`, `resume`, `param`, `limits`, `flatten`, `kill`, `unkill`, `stop` and `status`.
- ctl: `fastmm-ctl flatten` closes positions in reduce-only IOC slices within `--max-slippage-bps`.
- top: `fastmm-top`, a terminal dashboard over `/dev/shm/fastmm-<engine>.status`, with `--json`.
- top: `fastmm-top --metrics` serves a Prometheus endpoint.
- top: rejects are counted per `RejectReason`.
- cli: `--list-strategies --format json` on `fastmm-live` and `fastmm-backtest`.
- cli: `fastmm-pnl` reads the record: `sessions`, `fills`, `orders`, `pnl`, `positions`, `recover`.
- python: Python strategies in backtests: subclass `fastmm.Strategy`.
- python: `@fastmm.hot` hooks are compiled by Numba (extra `fastmm-engine[hot]`).
- python: `on_start`, `on_stop` and `@fastmm.every` slow methods.
- python: `fastmm.run_live()` and `python -m fastmm run module:Class` run a Python strategy live.
- python: a failing hook or slow method stops a live session with exit code 7.
- python: `fastmm.replay(journal, MyMM)` replays a hot strategy from a journal's parameter updates.
- python: `fastmm-engine-live` wheel (`fastmm-engine[live]`) with the connectors and static OpenSSL.
- python: `fastmm.data_sources()` and `fastmm.convert_data()`; `fastmm.data` is now a package.
- python: `fastmm.open_store(path)` returns the record as pandas DataFrames.
- python: `fastmm.features()` and `fastmm.evaluate_signal()`.
- deribit: Deribit connector (`kind = "deribit"`) for options and futures, plus `options_mm`.
- binance: USDⓈ-M perpetual futures connector (`kind = "binance_usdm"`); hedge mode is refused.
- binance: Spot SBE market data (`md_format = "sbe"`) decodes depth in 51 ns, JSON in 680 ns.
- binance: Ed25519 keys via `private_key_env` with `session.logon` on both Binance connectors.
- backtest: fill markouts at `[backtest] markout_horizons_s` (1, 10, 60 s) and fill-quality stats.
- backtest: markouts in the summary, `summary.json`, `fills.csv` and `BacktestResult.markouts()`.
- backtest: per-instrument `maker_bps` and `taker_bps` overrides.
- backtest: `--data binance:<SYMBOL>,<DATE>` and `tardis:<exchange>,<SYMBOL>,<DATE>`: public data.
- backtest: `fastmm report` and `fastmm.write_report()` write a run as one offline HTML page.
- data: `python3 -m fastmm.data fetch` fetches public data; `fastmm-data convert` packs `.fmj`.
- store: a SQLite record per session (`[storage]`): fills, orders, positions, daily PnL, kills.
- journal: `[engine] journal_sync`, `journal_max_bytes` (rollover) and `journal_retention_days`.
- journal: a journal write error trips the kill switch and exits 5.
- research: `fastmm::research` feature and forward-markout extractor with `evaluate_signal()`.
- tools: `tools/pnl_report.py`.
- tools: `scripts/bench-e2e.sh`, `bench-2host.sh`, `host-setup.sh` and `xdp-test.sh`.
- tools: `scripts/build-pgo.sh` builds with PGO and optionally BOLT.
- packaging: `scripts/package-release.sh` and the `release-dpdk` preset build a portable tarball.
- examples: `examples/quickstart/`, `cpp/tutorial/`, `external-project/` and `external-venue/`.

### Changed
- codecs: FIX 4.4 and CME MDP 3.0 are off by default (`FASTMM_CODEC_FIX`, `FASTMM_CODEC_MDP3`).
- codecs: MoldUDP64 packets ahead of a gap are buffered (`reorder_packets`, `gap_timeout_ns`).
- codecs: `L3Book` orders outside the price window go to an overflow store.
- codecs: OUCH 5.0 encode 4.4 µs → 0.1 µs; ITCH bridge 84 ns → 55 ns per message.
- venues: a connector registers itself in `VenueRegistry` with its keys and capabilities.
- engine: order sends are coalesced into one system call per drain (wire-to-wire p50 30-35 µs).
- engine: `BM_EngineStep_Sim` 9.2 µs → 2.9 µs; Binance `order.place` encode 1440 ns → 523 ns.
- engine: a venue's unreported `cum_qty` is booked as a synthetic fill (`OmsUpdate::missed_qty`).
- engine: a cancel ack for a fully filled order ends it as `Filled`.
- engine: `OmsUpdate::replaced_cl_ord_id` reports the id a cancel-replace superseded.
- live: `fastmm-live` refuses to start when the session epoch file cannot be written.
- live: `fastmm-live` trips `OrderIdsExhausted` instead of reusing client order ids.
- risk: `fastmm-live` refuses `[risk] max_loss` when instruments settle in more than one currency.
- core: `Fixed::from_double()` saturates out-of-range values and maps NaN to zero.
- backtest: the summary shows `net = spread capture + mid drift - fees + rebates + unexplained`.
- backtest: unknown config keys are reported with their line.
- backtest: `sharpe_annualized` is NaN for runs under a day.
- python: `run_backtest` takes `params=` and a `fastmm.Strategy` subclass; `request_stop()` ends it.
- python: wheels cover CPython 3.9 to 3.14.
- bench: CI benchmark budgets allow 10 % (was 25 %).
- build: `scripts/run-sim.sh` takes `--port` and `--tls-port`.

### Removed
- engine: `FASTMM_REGISTER_STRATEGY` and `StrategyContext::instrument_count()`.
- engine: `ctx.add_timer()`; use `every` and `once`.
- sim: `sim::make_sim_or_replay_runner`.

### Fixed
- deribit: fees are booked in `fee_currency`.
- net: a failed WebSocket send is no longer counted as sent; the REST fallback runs.
- net: `af_xdp` on virtio_net receives every line.
- bybit: a rate-limit or signature error during reconciliation no longer cancels the resting orders.
- bybit: open orders are paged past the first 50.
- bybit: `rejectReason` values map to specific reject reasons.
- bybit: positions deduct `spotBorrow`.
- venues: cancels and cancel-all go through after a venue-fatal error.
- venues: fills without a fee or trade id are no longer deduplicated away or given the previous fee.
- engine: a duplicate Binance ack no longer leaves a replaced order live and untracked.
- engine: reconciliation keeps in-flight cancels and orders sent after the request; quotes resume.
- engine: fills that arrive after the cancel ack reach positions, fees and PnL.
- engine: serialize latency is measured from the order call.
- engine: channels no longer flap to Live after a silent Stale.
- core: TSC calibration survives wall-clock steps (WSL2) and KVM hosts without `nonstop_tsc`.
- journal: live session journals replay exactly with `fastmm-replay --verify`.
- binance: Spot with `key_type = "ed25519"` sends `session.logon` and its order channel goes live.
- python: `hot_abi.h` is installed; hot strategies compile against an installed tree.
- tools: `tools/pnl_report.py` no longer double-counts commission charged in the base asset.

### Documentation
- docs: reorganised into getting started, tutorials, how-to, reference and explanation.
- docs: the site is served at <https://ziy.bio> with generated C++ and Python API references.
- docs: a nine-page tutorial, Your first market maker.
- docs: production operation pages and references for errors, exit codes, the journal and status.
- docs: Backtesting explains markouts and what the simulator cannot tell you.

## [0.1.0] - 2026-09-14

The first release. FastMM is a C++ market-making engine with a backtester, a simulated exchange,
Binance Spot and Bybit v5 connectors, and Python bindings for research.

### Added
- core: fixed-point `Price`/`Qty`/`Notional`, TSC clock, lock-free SPSC rings, async logger,
  latency histograms and the `.fmj` journal.
- engine: L2 and L3 order books, OMS, risk engine, quote manager and `Engine<Strategy, Clock, Transport, Feed>`.
- engine: BasicMM and Avellaneda-Stoikov strategies, registered per transport kind for backtest and live.
- engine: TOML configuration with `${VAR}` secrets; connector-specific venue keys are validated.
- net: epoll reactor, non-blocking TCP, OpenSSL TLS, WebSocket and HTTP/1.1 clients and servers,
  reconnecting connections.
- sim: price-time matching engine, seeded latency and queue-position fill models, synthetic market
  generator and journal replay with an outbound hash.
- backtest: journal, CSV, numpy and synthetic data sources, fees, PnL and metrics, parameter sweeps;
  `fastmm-backtest` and `fastmm-replay`.
- python: `run_backtest` and `sweep` with the GIL released, zero-copy numpy inputs and results,
  pandas conversion and an `OrderBook` research class.
- venues: Binance Spot and Bybit v5 connectors with book sync, WebSocket order entry with REST
  fallback, HMAC and Ed25519 auth, reconciliation and rate limiting.
- live: `fastmm-live` with dry run, raw recording, journaling, a kill switch that cancels everything
  on shutdown, periodic TSC recalibration and per-venue tick-to-trade latency.
- sim: `fastmm-sim-exchange`, a Binance-compatible simulated exchange over TCP and TLS with fault
  injection; `scripts/run-sim.sh` and `docker compose up` start it with `fastmm-live`.
- build: CMake + CPM with pinned dependencies, presets (debug, release, asan, tsan, coverage, clang,
  python), CI, clang-format, clang-tidy and pre-commit.
- bench: benchmarks for books, rings, OMS, risk, logger, journal, network and tick-to-order, with
  p50 budgets checked in CI.
- docs: architecture overview, ADR 0001-0011, configuration reference, strategy and venue guides.

### Fixed
- engine: a quote slot no longer stops quoting for good after a connection loss.
- engine: orders pending when quotes are pulled are cancelled as soon as they are acknowledged.
- engine: BasicMM and Avellaneda-Stoikov requote as soon as a venue is live again after a reconnect.
- engine: BasicMM keeps post-only quotes one tick inside the touch instead of crossing.
- venues: Binance and Bybit reconcile open orders exactly once per real reconnect.
- venues: Binance book sync no longer resyncs needlessly after a REST snapshot.
- live: TSC recalibration no longer drifts or steps the clock on virtualised hosts.
- live: a requested shutdown no longer logs a spurious "cancel-all failed" error.
- live: the final summary keeps its PnL and fee figures.
- core: the logger is safe to initialise from several threads at once, and exiting threads release
  their ring slots.
- sim: replay hashes match between a run and its replay.
- examples: the example backtest keeps both sides quoted and reports per-bar Sharpe instead of an
  annualised one.
