# Troubleshooting

Search this page for the message in your log or on stderr, then follow its row. Exit codes are in [Errors and exit codes](../../reference/errors.md#exit-codes).

Messages are quoted as the code writes them: `<...>` stands for a value, and `<venue>` is the `[venues.<name>]` name. Messages marked stderr are printed before the logger starts. Log lines start with a timestamp, the level (`INFO`, `WARN`, `ERROR`), the thread id and the source file.

## Startup and configuration

| Message | Cause | Action |
|---|---|---|
| `fastmm-live: --config is required` (stderr) | No config file given | Pass `--config configs/<file>.toml` |
| `fastmm-live: venue '<venue>' needs API keys: environment variable <VAR> is not set` (stderr) | A `${VAR}` in `api_key` or `api_secret` is not exported | Export the variable ([Run on a testnet](run-on-testnet.md#2-keys-in-the-environment)) or add `--dry-run` |
| `fastmm-live: venue '<venue>' has no api_key/api_secret` (stderr) | The keys are empty and this is not a dry run | As above |
| `fastmm-live: venues.<venue>.<key>: environment variable <VAR> is not set` (stderr) | A `${VAR}` in a URL or extra key is not exported | Export it or write the value into the config |
| `unknown key '<section>.<key>'` (exit 3) | Neither the schema nor, for a `[venues.<name>]` key, the connector its `kind` names knows the key ([Venue connectors](../../reference/venues.md#configuration-keys)) | Check the spelling against [Configuration](../../reference/configuration.md); the message carries the line |
| `fastmm-live: unknown strategy '<name>' (available: ...)` (stderr) | `[strategy] name` or `--strategy` is not registered in this app | Pick one from `./build/release/bin/fastmm-live --list-strategies`, or [register it](../strategies/register-a-strategy.md) |
| `fastmm-live: <strategy>: unknown parameter '<key>' (see --list-strategies)` (stderr) | `[strategy.params]` or `--param` names a parameter the strategy does not have; after `--strategy` switches strategies the config's parameters are ignored | Use the names from `--list-strategies` |
| `<program>: strategy '<name>' (<kind>) is already registered by different code; ...` (stderr, exit 3) | Two strategy libraries in the app use the same strategy name, or one reuses a built-in name | Rename one of the strategies |
| `fastmm-live: no [[instruments]] configured` (stderr) | The config has no instruments | Add `[[instruments]]` tables |
| `fastmm-live: cannot open journal <path>` (stderr) | The journal file cannot be created | Check the directory permissions and free space, or pass `--journal <path>` |
| `cannot create session epoch directory <dir>: <error>` | The parent directory of `[engine] epoch_file` cannot be created; without the epoch file, client order ids can repeat across restarts | Fix the path |
| `fastmm-live: [engine] epoch_file <path> is missing, and the store holds sessions of this engine up to epoch <n> ...` (stderr, exit 9) | The epoch file was lost and the store was not | Write the counter back as the message says ([A start refuses the state it carries over](runbook.md#a-start-refuses-the-state-it-carries-over)) |
| `fastmm-live: [engine] kill_file <path> is missing, and the store's newest session ... ended on a max_loss trip ...` (stderr, exit 6) | The kill file was lost after a latched `max_loss` trip | Reconcile the account, then start with `--clear-kill` |
| `fastmm-live: the store's newest session (<id>) booked executions more than once ...` (stderr, exit 9) | The position the store would restore counts executions twice, and the venue does not report its own | `fastmm-pnl duplicates --engine <name>`; then `--accept-position` or `[engine] restore_position = false` |
| `[engine] net_backend = "io_uring" but io_uring is not available (kernel too old, disabled or not permitted); falling back to epoll` | The kernel refuses io_uring (`kernel.io_uring_disabled`, seccomp, an old kernel); the session runs on epoll | Set `net_backend = "epoll"` |
| `fastmm-live: fatal: <error>` | An uncaught error in the session; exit code 5 | Read the lines before it |
| `thread affinity: no CPU is free of the engine and the network threads ...: the other threads share CPUs <list> with ...` | `cpu`, `net_cpus` and `md_copy_cpus` take every CPU; the other threads preempt network threads | Leave a CPU unpinned, set `[engine] aux_cpus`, or run on a host with more cores |
| `thread affinity: [engine] aux_cpus takes in CPU <n> where the engine or a network thread polls` | `aux_cpus` names a polling core | Name another core |
| `<venue>: the connector opens no market-data copies here; md_copies ignored` | The connector has no copies, or not in this configuration (a pool member; Binance with `md_format = "sbe"`) | Remove `md_copies` |

## Python strategies

`python -m fastmm run` and `fastmm.run_live` print these on stderr; the session's log lines are the ones above.

| Message | Cause | Action |
|---|---|---|
| `fastmm.run_live needs the live runtime (fastmm_live); install it with: pip install "fastmm-engine[live]" (from source: <url>)` (ImportError) | The live runtime is not installed | Install it; from a checkout, `pip install ./python/live` ([Install from source](../../getting-started/install.md#install-from-source)) |
| `fastmm: py:<Class> has no @fastmm.hot methods; a strategy runs live only with hot hooks` (exit 3) | The class defines `fastmm.Strategy` hooks only | Write the hooks as [hot hooks](../strategies/python-hot-hooks.md) |
| `fastmm: <Class>.<hook> is rejected by the IR check: ...`, `fastmm: <Class>.<hook> does not compile in Numba nopython mode: ...` (exit 3) | A hot hook does not compile; no venue was contacted | Fix the hook ([What compiles](../../reference/python-api.md#what-compiles)) |
| `fastmm: note: ignoring [strategy.params] of '<name>' for py:<Class>` | `[strategy] name` names another strategy, so its parameters do not apply to the class | Set `name = "py:<Class>"` or pass the parameters with `--param` |
| `fastmm: cannot load strategy '<module>:<Class>': <error>` (exit 3) | The module is not importable from the current directory or `PYTHONPATH`, or has no such class | Check the name and `PYTHONPATH` |
| `fastmm: py:<Class>.<hook> raised an exception (engine time <n> ns); kill switch tripped: StrategyError` (exit 6 with `on_kill = "exit"`) | The hook raised, for example an index outside a book array | Reproduce it in a backtest with the session's journal |
| `fastmm: a live session is already running in this process; run one session per process` (RuntimeError) | `run_live` was called while another session runs | Run the second session in another process |
| `fastmm: this process was forked while a live session was running and cannot run one; ...` (RuntimeError) | A child process started with `fork` during a session | Use the `spawn` or `forkserver` start method |

## Reference data

| Message | Cause | Action |
|---|---|---|
| `<venue>: exchangeInfo failed (<error>); keeping configured tick/lot` (Binance), `<venue>: instruments-info failed (<error>); keeping configured tick/lot` (Bybit), `<venue>: get_instruments <currency> <kind> failed (<error>)` (Deribit) | The REST reference-data request failed at startup; unless `allow_offline_reference_data = true` the start fails with exit code 4 | Check `rest_url` and the network |
| `venues.<venue>: <symbol> <field> is <value> in [[instruments]], <value> on the venue: using the venue's` | The venue's rule differs from the config; `rules_mismatch = "adopt"` uses the venue's ([Trading rules](../../reference/venues/trading-rules.md)) | Update the config |
| `<venue>: <symbol> tick/lot from instruments-info override config (<tick> / <lot> -> <tick> / <lot>)` (Bybit) | The venue's tick or lot differs from the config; the venue's values are used | Update the tick and lot in the config |
| `<venue>: <symbol> status is <status>: nothing is sent for it until it trades` (Binance) | The symbol is halted or closed at start-up; quoting starts when a later read finds it trading | Wait, or choose another symbol |
| `<venue>: <symbol> status is <status> (not Trading): disabled` (Bybit), `<venue>: <symbol> is not open for trading (state <state>): disabled` (Deribit) | The symbol is halted, delisted or expired | Choose another symbol |
| `<venue>: <symbol> rules changed on the venue: tick <a> -> <b>, lot <a> -> <b>, ...` (Binance) | The venue changed the symbol's rules or status during the session, for example a token split or a break; the engine takes the new ones | None; with orders refused `-1013 Filter failure: LOT_SIZE` before it, the refusal made the connector read the rules again ([Trading rules](../../reference/venues/trading-rules.md#while-the-session-runs)) |
| `<venue>: <symbol> not in reference data; keeping the configured values` (Deribit) | The instrument name does not exist, typically an expired option | Replace the `[[instruments]]` with live names ([Run on a testnet](run-on-testnet.md#deribit-testnet)) |
| `<venue>: <symbol> does not allow LIMIT_MAKER (post-only)` (Binance) | Post-only orders on this symbol are rejected | Choose another symbol, or quote without `post_only` |
| `<venue>: the account is in hedge mode (dualSidePosition=true); binance_usdm needs one-way mode. ...` (stderr, exit 3), `<venue>: <symbol> is in hedge mode (positionIdx <n>); the bybit connector trades one-way mode only: ...` (stderr, exit 3) | The connectors trade one-way positions only | Switch the account or the symbol to one-way mode on the venue; on Binance USDⓈ-M, `one_way_mode = true` in the venue section does it at start when the account holds no position and no open order |

## Clock

| Message | Cause | Action |
|---|---|---|
| `<venue>: clock offset to venue is <n> ms`, `... (recvWindow <m> ms)` (Binance), `... (recv_window <m> ms)` (Bybit) | The local clock differs from the venue's by more than 1000 ms; signed requests are rejected once the offset nears `recv_window_ms` | Synchronise the system clock (chrony or systemd-timesyncd; on WSL2, the Windows host's clock). Raising `recv_window_ms` only postpones the rejects |
| `host wall clock stepped by <n> ns relative to CLOCK_MONOTONIC_RAW within <t> s; the engine clock follows it` | The system clock was stepped: NTP, or the hypervisor on WSL2 and VMs (several hundred times an hour in WSL2 sessions) | On bare metal, make the time daemon slew instead of step |
| `TSC recalibration stepped the engine clock by <n> ns (threshold <m> ns)` | The engine clock's offset exceeded the threshold, so it was stepped instead of slewed ([Clock calibration](../../explanation/architecture.md#clock-calibration)) | As above |
| `TSC recalibration skipped (no TSC mapping or baseline too short)` | The calibrator had no TSC mapping yet or too short a baseline; the previous calibration stays in use | If it repeats at every `[engine] tsc_recalibrate_s`, raise that period |

## Connectivity and market data

| Message | Cause | Action |
|---|---|---|
| `<venue>: md channel lost`, `<venue>: private channel lost` (Bybit, Deribit), `<venue>: trade channel lost` (Bybit) | A WebSocket connection dropped; the connector reconnects with backoff, quotes are pulled, and orders are cancelled over REST when the order channel is lost | If it repeats, check the network, DNS and the endpoint URL |
| Status line stays `md=conn` or `md=down`, or `books=0/1` | The market-data connection or the book never came up | Check `ws_url`; try `--dry-run` |
| Status line shows `md=stale` and quotes are pulled during quiet markets | No traffic for `stale_ms` ([Venue connectors](../../reference/venues.md#configuration-keys)) | Raise `stale_ms` |
| `<venue>: malformed market-data frame (<n> so far)` | A frame did not parse; it is counted in `malformed=` | If it grows, record frames with `--record-raw <dir>` and report it: the venue's format may have changed |
| `<venue>: depth snapshot for <symbol> failed: status=<s> err=<e>` (Binance) | The REST depth snapshot for a resync failed; it is retried | Check REST access and rate limits |
| `<venue>: market-data subscribe rejected: <msg>` (Bybit), `<venue>: market-data subscription incomplete or rejected: <msg>` (Deribit) | The venue refused a subscription, usually an unknown symbol | Check the `symbol` of the instrument |

## Keys and authentication

| Message | Cause | Action |
|---|---|---|
| `<venue>: session.logon failed: <code> <msg>`, `<venue>: userDataStream.subscribe failed: <code> <msg>` (Binance) | The WebSocket API refused the key: a key from another environment ([Run on a testnet](run-on-testnet.md)), or a `key_type` that does not match it | Use a key of this environment with the matching `key_type` |
| `<venue>: private auth failed: <msg>`, `<venue>: trade auth failed: <code> <msg>` (Bybit) | Bybit refused the key or signature | Check the key, its permissions, its IP allowlist and the clock |
| `<venue>: could not send the auth request` (Bybit), `<venue>: could not send public/auth` (Deribit) | The connection closed before the request was written | If it repeats, see `channel lost` |
| `<venue>: public/auth failed: <code> <msg>` (Deribit) | Wrong client id or secret, or a main-net key on the testnet | Use a key created on test.deribit.com |
| `<venue>: token refresh failed (<code> <msg>); re-authenticating` (Deribit) | The refresh token was refused; the connector logs in again | If `public/auth failed` follows, see that row |
| `<venue>: fatal venue error (<code> <msg>); order entry disabled`, then `<venue>: asking the engine to kill this venue (VenueFatal)` | Bad key, bad signature, missing permission or failed authentication; the venue's kill switch trips ([Venue kill switch](kill-switch-and-shutdown.md#venue-kill-switch)) | Cancel that venue's orders on its website (the key cannot), fix the key, restart |

## Rate limits

| Message | Cause | Action |
|---|---|---|
| `<venue>: rate limited (<code> <msg>); cooling down <n> ms` (Binance, Bybit), `<venue>: rate limited (<code> <msg>)` (Deribit) | The venue signalled a rate limit; the connector sends nothing for the cooldown | Lower `[risk] orders_per_sec`, raise `[engine] min_requote_ticks` and `min_requote_interval_ms` |
| `<venue>: HTTP 403 IP ban: no REST request for 600 s, until it ends` (Bybit) | Bybit's per-IP limit; orders on the trade connection go on, and cancels and queries over REST wait for the ban's end | Reduce the request rate |
| `<venue>: HTTP 418 IP ban: no REST request for <n> s, until it ends (<msg>)` (Binance) | Binance banned the IP after ignored 429 responses; the venue's kill switch trips (`VenueHardStop`) and no REST request goes out until the ban's end; then the user stream, the reconciliation and the cancels resume | Lower the request rate; every process on the host shares the IP's limit |
| `<venue>: this IP is refused (<code> <msg>): no REST query for 600 s` (OKX, Gemini) | The venue does not serve this address; the venue's kill switch trips (`VenueHardStop`) and the queries try again every 10 minutes | Run from an address the venue and the key allow |
| `<venue>: <symbol> takes only reduce-only orders (-4400 <msg>): no opening order for 300 s` (Binance USDⓈ-M) | The symbol or the account broke Binance's quantitative rules | Fewer orders per fill, or fewer symbols ([Quantitative rules](../../reference/venues/binance-usdm.md#quantitative-rules)) |

## Orders and reconciliation

| Message | Cause | Action |
|---|---|---|
| `order <id> rejected: <reason> (<code>)` | The venue or a local check rejected a new order or replace; `[engine] reject_backoff_ms` pauses that side after rejects other than post-only crosses. `PostOnlyWouldCross`: the post-only quote would have crossed the book, frequent when quoting at the touch | For other reasons, look up the venue's error code |
| `risk reject <reason> on new order: <venue>:<symbol> <side> <qty> @ <price>` (or `on replace order`), optionally `(<n> more suppressed)` | A pre-trade check refused the order; nothing was sent. `<n>` counts that reason's rejects since its previous line ([Reject logging](monitor-with-fastmm-top.md#reject-logging)) | Find the limit in [Risk reject reasons](#risk-reject-reasons) |
| `<venue>: venue rejected a filter/precision rule (<code> <msg>); check tick/lot config` (Binance), `... a precision/filter rule ...` (Bybit), `<venue>: venue rejected an instrument rule (<code> <msg>); check the instrument` (Deribit) | Price or quantity is off the venue's grid, or below its minimum notional | Check `quote_qty` against `min_qty` and `min_notional`, and the strategy's price rounding |
| `order <id> exceeded cancel-reject retries; asking the venue to reconcile` | A cancel was rejected four times; the connector fetches the venue's open orders and settles the order | If it recurs, check the order on the venue |
| `cancelling unknown live order <id>` | The venue reported a live order the engine does not know, left by a previous session (swept on first connect) or with a lost acknowledgement; it is cancelled | After a restart, nothing. If frequent otherwise, check for a second engine on the account |
| `fill for unknown order <id> qty <q> @ <price>` | A fill for an order that is not in the OMS; the position is still booked from the fill | Reconcile the account ([Journals, replay and PnL](journals-replay-pnl.md#check-pnl)) |
| `order <id> on <symbol>: the venue reports <qty> filled ahead of its executions, booked at the order's price <px> until one names it` | A cancel ack, expiry or reconciliation snapshot reported more fill than the fills received. The execution usually follows within milliseconds and replaces the estimate (`execution ... replaces the estimate booked at ...`); after a private-stream outage, once the trade history is replayed | Nothing while `fastmm_estimates_pending` returns to 0. An estimate forgotten before an execution named it is an ERROR and counts in `fastmm_estimates_forgotten_total` |
| `order <id> has no ack after <n> ms: cancelling it` | `[engine] ack_timeout_ms` elapsed with the order still `PendingNew`: the request or its ack was lost | If frequent, check the order channel's latency and the venue's rate limits |
| `fill commission in an asset other than base or quote is not included in fees or positions (first on order <id>)` | Commission paid in a third asset, for example BNB on Binance | Turn off paying fees with BNB, or account for them outside FastMM |
| `<venue>: open orders reply could not be parsed; reconciliation skipped` (Binance Spot), `... reconciliation retried` (Binance USDⓈ-M), `<venue>: open orders reply rejected (<msg>); reconciliation skipped` (Bybit), `<venue>: open orders could not be fetched for every currency; reconciliation skipped` (Deribit) | Reconciliation after a connect did not complete | Check the open orders on the venue |
| `<venue>: only <n> of <m> user channels subscribed; cancels are acknowledged from request responses` (Deribit) | Some private channels were refused | Check the key's scopes |
| `<venue>: listenKey user streams are gone (HTTP 410); switching to the WebSocket API user stream` (Binance) | `user_stream = "listen_key"` is no longer offered | Set `user_stream = "ws_api"` (the default) |

### Risk reject reasons

The limit behind each reason in a `risk reject` line; the full list is in [Reject reasons](../../reference/errors.md#reject-reasons).

| Reason | Limit or cause |
|---|---|
| `MaxOrderQty`, `MaxOrderNotional` | `[risk] max_order_qty`, `max_order_notional` |
| `MaxPosition` | `max_position`, counting the position plus open orders on the same side |
| `MaxOpenOrders` | `max_open_orders` |
| `PriceCollar` | `price_collar_bps`, distance from the mid |
| `FatFinger` | `fat_finger_bps`, distance from the last trade |
| `MaxGrossNotional`, `MaxNetNotional` | `max_gross_notional`, `max_net_notional` |
| `StaleMarketData` | `stale_md_ms`, or a book that stopped updating |
| `FeedLag` | `max_feed_lag_ms`: the venue's market data arrives late |
| `RateLimit` | `orders_per_sec`, `burst` |
| `SelfTradePrevention` | `stp` |
| `InvalidTick`, `InvalidLot`, `BelowMinNotional` | the instrument's tick, lot and minimums |
| `InstrumentDisabled` | `enabled = false`, or not trading at the venue |
| `ReduceOnly` | `fastmm-ctl reduce-only`, `[risk] reduce_only`, a window, or the venue takes only reducing orders |
| `FxRateUnknown` | the `[accounting]` rate of the settlement currency is unknown or stale |
| `MaxUnderlyingNet` | `[risk.underlying.<BASE>] max_net` |
| `UnderlyingMarkUnknown` | an inverse contract of the underlying has no current mark |
| `KillSwitch`, `VenueKilled` | the kill switch is engaged |

## Rings, kill switch and shutdown

| Message | Cause | Action |
|---|---|---|
| `order ring overflow on <venue>: tripping the kill switch` | The engine did not drain order events fast enough; the session shuts down with exit code 5 | Raise `[engine] order_ring_bytes`; check that the engine thread is not starved (`cpu`, `spin_mode`) |
| `journal write failed (<error>): tripping the kill switch and shutting down` | The journal cannot be written, usually a full filesystem; exit code 5 | Free space in `[engine] journal_dir` |
| `the gateway closed the attachment: no market data, no orders` | `fastmm-gateway` exited or dropped this strategy (`--gateway`), and cancels its orders; exit code 5 | Read the gateway's log ([Run behind a gateway](run-behind-a-gateway.md)) |
| `store: <n> write error(s), <m> record(s) dropped: a restart restores positions from an incomplete record` | The store failed a write (the line before it names the SQLite error) or its ring dropped records; trading goes on | Check the disk and the store file; raise `[storage] ring_bytes` for drops. Compare the next start's restored position with the venue's. `[storage] kill_on_failure = true` trips the kill switch instead (`StoreFailure`) |
| `outbound transport full: <n> message(s) dropped; tripping kill switch` | The ring to the venue's network thread was full; the global kill switch trips (`TransportFull`) | Raise `[engine] order_ring_bytes`; check the network thread |
| `control ring full: kill switch message dropped` | The shutdown command did not reach the engine; the venues' REST cancel-all still runs | Check the venue for open orders ([Go-live checklist](go-live-checklist.md#stopping)) |
| `kill switch engaged (<reason>, flags=<hex>); pulling quotes and cancelling all` | The engine tripped the global kill switch itself, for example `MaxLoss` (`[risk] max_loss`), `TransportFull`, `JournalOverflow` or `AllVenuesKilled` ([Kill reasons](../../reference/errors.md#kill-reasons)); `[engine] on_kill` decides what follows ([Kill switch and shutdown](kill-switch-and-shutdown.md#after-a-kill-the-engine-trips-itself)) | Find the cause before restarting: PnL, ring sizes, the venue errors before it |
| `fastmm-live: shutting down (kill switch: <reason>; [engine] on_kill = "exit")` | The shutdown after that kill | [Read the last lines](kill-switch-and-shutdown.md#reading-the-last-lines) |
| `fastmm-live: kill switch engaged (<reason>, flags=<hex>) and [engine] on_kill = "stay": quoting is off ...` | Repeated every 10 s while a `stay` session is killed | Inspect it with `fastmm-top`, then stop it (Ctrl-C, SIGTERM or `fastmm-ctl stop`) |
| `venue <id> kill switch engaged (<reason>, flags=<hex>); pulling its quotes and cancelling its orders, other venues keep trading`, `[<venue>] venue kill switch engaged (<reason>): ...; <n> of <m> venue(s) still trading` | A connector reported a fatal error (`VenueFatal`, `VenueHardStop`) or could not refresh its dead man's switch (`DeadMansSwitchLost`); only that venue stopped trading | Read the venue's error line before it; fix and restart |
| `fastmm-live: shutdown took <n> ms (cancel_all FAILED)` | A venue's REST cancel-all failed | Follow [When cancel_all failed](kill-switch-and-shutdown.md#when-cancel_all-failed) |

## Monitoring

| Message | Cause | Action |
|---|---|---|
| `status file <path> unavailable: <error>` | The status file for `fastmm-top` could not be created | Check `/dev/shm` permissions and space, or pass `--status <path>` or `--no-status` |
| `fastmm-top` shows `STALE` | The engine has not published for more than 3 s; the process has usually died | Check the process and the end of its log ([Monitoring](monitor-with-fastmm-top.md)) |

## Symptoms without a message

| Symptom | Cause | Action |
|---|---|---|
| No orders at all (`orders=0`) | The book is not synced, or a risk limit refuses every order (`risk_rejects` grows). In `--dry-run` the venue lines say `orders=0` and the orders are on paper: read the `dry run <symbol>` lines | Check the status line, and the `risk_rejects` reasons in `fastmm-top` or the log |
| Orders but no fills | Quotes too far from the touch ([Binance Demo example](journals-replay-pnl.md#example-binance-demo)) | Narrow the spread |
| The strategy is missing from `--list-strategies` | The app does not pass the registration function of the library that defines it | Pass it to `fastmm::cli::live` / `backtest` / `replay` ([Register a strategy](../strategies/register-a-strategy.md)) |
| `fastmm-replay --verify` reports a mismatch | Different binary, config or parameters, or a determinism bug | See [Replay](journals-replay-pnl.md#replay) |
