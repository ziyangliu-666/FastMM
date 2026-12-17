# Run in production

What to set before a keyed session runs unattended, and what the engine does on a restart, a lost connection or a full disk. The shipped configs point at a testnet, Demo Mode or a local simulator; a main-net config changes the URLs, sets `testnet = false` and supplies the keys.

| Section | Covers |
|---|---|
| [Restarts](#restarts) | what a new process carries over |
| [Venue-side cancel switches](#venue-side-cancel-switches) | who cancels after a hard kill |
| [Missed fills](#missed-fills) | executions the private stream did not deliver |
| [Monitoring](#monitoring) | status file, metrics, control socket |
| [The journal](#the-journal) | disk space and durability |
| [PnL and accounting](#pnl-and-accounting) | currencies, funding, fees |
| [Rate limits](#rate-limits-and-bans), [clocks](#clocks), [keys](#keys) | venue-facing settings |
| [Host setup](#host-setup) | service files, container, latency profile; [Tune the host](host-tuning.md) has the rest |

## Restarts

| State | After a restart |
|---|---|
| position | restored per venue and symbol from the store (`[engine] restore_position`, default on), then updated by the venue's executions since the last stored fill |
| orders | none go out until every venue has replayed and reconciled |
| orders the dead process left | swept on first connect; their ids belong to an earlier epoch, so the engine cancels them (`cancelling unknown live order <id>`) |
| kill switch, `max_loss` budget | carried in `<journal_dir>/<name>.kill`; a latched kill exits 6 at every start until cleared ([The latched loss budget](kill-switch-and-shutdown.md#the-latched-loss-budget)) |
| client order ids | stay unique through `[engine] epoch_file` (default `runs/session_epoch`); keep the file |
| session realised PnL | starts at zero; the previous session's is logged and kept in the store |
| a running flatten | abandoned ([Operating a running session](operate-a-running-session.md#a-restart-during-a-flatten)) |

Balance changes that are not trades never reach the position on their own: a tokenized stock's dividend paid as extra tokens, an airdrop, a venue's correction. A check that compares the position with the venue's balance then fails at the next start. `[engine] base_flows = "adjust"` books each such change of a spot base asset to the position at the mid, and `base_flows_from = "zero"` also books a difference found at the start ([Configuration](../../reference/configuration.md#engine)).

The executions replayed on start include fills of orders resting when the process died and trades made on the account outside FastMM. Two states make a start exit 9: a missing epoch file while the store holds sessions, and a stored position the newest session booked twice into, unless the venue reports its own ([Runbook](runbook.md#a-start-refuses-the-state-it-carries-over)).

The shipped systemd unit restarts after a crash ([Deploy](deploy.md#run-under-systemd)). To replace a running process with a new build or configuration, hand it over instead of stopping it first ([Hand over a running session](hand-over-a-session.md)). The new process loads its reference data while the old one trades, and `[engine] instance_lock` keeps them from trading at once.

## Venue-side cancel switches

A process that is gone cancels nothing. Its orders rest until the next session's start-up sweep, or until the venue's own switch clears them.

`cancel_on_order_channel_loss = true`, on by default, makes the connector cancel over REST when its order channel drops. That needs the process alive. After `kill -9`, an OOM kill, a kernel panic or a power loss, only the venue can clear the orders:

| Venue | Venue-side switch | Default | After a hard kill |
|---|---|---|---|
| Binance USDⓈ-M | `POST /fapi/v1/countdownCancelAll` per symbol, refreshed every third of `dead_mans_switch_ms` | 60 s | orders gone within the window |
| Deribit | `private/enable_cancel_on_disconnect`, scope `connection`, plus `public/set_heartbeat` | on, 10 s heartbeat | orders gone once the heartbeat misses |
| Bybit | `POST /v5/order/disconnected-cancel-all` plus the `dcp.spot` or `dcp.future` topic | off | orders rest until you cancel them |
| Binance Spot | none exists | | orders rest until you cancel them |
| `nasdaq_itch` | none | | orders rest until you cancel them |

On Binance Spot, and on Bybit without DCP, size quotes so that being filled on all of them while disconnected is survivable, and know where the venue's own cancel-all is.

- Deribit fires promptly because the connector sends heartbeats; without them the venue waits out a ten-minute inactivity timeout.
- Bybit enables DCP only on request through an account manager. Once the account has it, set `dead_mans_switch_s`; the connector arms the window and subscribes the `dcp.*` topic. Without it the connector logs `disconnect-cancel-all refused` and keeps quoting.
- Binance Spot has no countdown or cancel-on-disconnect in its REST, WebSocket or FIX APIs. The only venue-side primitive is the manual `openOrders.cancelAll`.

### A lapsed switch is a kill

On Binance USDⓈ-M, if the countdown cannot be refreshed for a whole window while the process runs, the venue has cancelled every order on that symbol. The connector does not put them back. It trips the venue's kill switch with `DeadMansSwitchLost`, so the quoter stops instead of racing a switch it cannot see. Restarting is an operator decision ([Kill switch and shutdown](kill-switch-and-shutdown.md)).

## Missed fills

Every connector with order entry replays the account's executions before each open-orders snapshot and once a minute. It books what the private stream missed at the venue's price and fee ([Executions the private stream never delivered](../../reference/venues/connector-behaviour.md#execution-replay)).

A replay can fail: the query errors, is rate limited or returns a full page. Until the retry succeeds, a partial fill is booked at the order's own price with no fee, and an order dropped with quantity still working is logged as unresolved. The engine counters `estimated_reconciles` and `unresolved_orders` count them.

Treat a lost private channel as an accounting event and reconcile against the account after it ([Check PnL](journals-replay-pnl.md#check-pnl)). The log line is `<venue>: private channel lost` on Bybit and Deribit, and `<venue>: user channel -> Disconnected` on Binance.

## Monitoring

| Tool | What it gives |
|---|---|
| `/dev/shm/fastmm-<name>.status` (`.gw.status` for a gateway) | the process's state, rewritten every 250 ms; engine counters refresh once a second |
| `fastmm-top` | reads the status file; `--json` prints it |
| `fastmm-top --metrics <port>` | Prometheus text; alerting rules in `deploy/prometheus/fastmm-alerts.yml` ([Monitoring a live session](monitor-with-fastmm-top.md#scrape-it-with-prometheus)) |
| `fastmm-ctl` | pull, resume, change parameters and limits, flatten, kill, stop ([Operating a running session](operate-a-running-session.md)) |
| the log | the per-second stats line, bursts shorter than a second, the shutdown summary |

`fastmm-top --json` for an engine leaves out PnL, `started_ns`, `updated_ns`, `dry_run`, the kill counts and the reject breakdowns; the text view and the exporter have them. Venues, threads, ring sizes and the strategy change only with a restart, instruments only with a restart or `fastmm-ctl universe add` ([Add an instrument](operate-a-running-session.md#add-an-instrument)).

Alert on the process exiting with 5, 6 or 7 from whatever starts it.

## The journal

A session writes `<journal_dir>/<name>-<session_id>.fmj`, grown in 64 MiB extents. One-symbol Binance Demo sessions write 23 to 32 MB per hour; a full-depth multicast feed writes far more ([Journal files](journals-replay-pnl.md#journal-files)).

1. Put `journal_dir` on its own filesystem.
2. Set `[engine] journal_max_bytes` to roll over into parts (`x.fmj`, `x.1.fmj`, ...), `journal_compress = "zstd"` to compress the closed ones, and `journal_retention_days` and `journal_max_total_bytes` to keep a bounded history: the session applies them every minute ([Rotation and retention](../../reference/journal-format.md#rotation-and-retention)).
3. Alert on free space with room for a full session ([Go-live checklist](go-live-checklist.md#the-host)).

The store grows too, mostly by one row per order. `[storage] retention_days` deletes old orders, position snapshots, markouts and rejects while the session runs ([Storage](../../reference/storage.md#retention)).

Each extent is reserved before it is written, so a full filesystem is an error, not a crash. The session logs `journal write failed (NoSpace): tripping the kill switch and shutting down` and exits 5. A full journal ring trips the kill switch with `JournalOverflow` ([What trips it](kill-switch-and-shutdown.md#what-trips-it)).

### Durability

| `[engine] journal_sync` | Process crash | Power loss or kernel panic |
|---|---|---|
| `"async"` (default) | loses nothing; the page cache outlives the process | loses up to the last 100 ms plus what the kernel had not written back |
| `"fdatasync"` | loses nothing | loses at most the last 100 ms |

After a power loss the file has no trailer: `tools/journal_dump.py` reports `trailer MISSING` and `fastmm-replay` needs `--allow-incomplete` ([Journal format](../../reference/journal-format.md#durability)). The [store](../../reference/storage.md) behaves the same way, losing a batch. After an unclean stop, reconcile against the venue, not either file.

## PnL and accounting

Each fill is booked in the instrument's settlement currency: `(px - avg_px) * qty * contract_multiplier` for a linear contract, `qty * contract_multiplier * (1/avg_px - 1/px)` coins for an inverse one ([Risk model](../../explanation/risk-model.md#inverse-contracts)).

| Case | What happens | Where it bites |
|---|---|---|
| two settlement currencies | with `[accounting]`, totals, `max_loss` and exposure caps convert to `reporting_currency` at each FX source's mid; an order adding exposure without a current rate is refused (`FxRateUnknown`). Without it, `max_loss` on a mixed table is refused | the rate is a mid, not the venue's conversion; a stale source keeps its last rate ([Configuration](../../reference/configuration.md#accounting)) |
| perpetual funding | booked as realized PnL, once per venue id: Binance USDⓈ-M from `GET /fapi/v1/income`, Bybit linear from `Funding` executions; counts against `max_loss`; the store's `funding` table shows it | up to a minute late when the stream event is missed; Deribit funding is not booked ([Venues](../../reference/venues/deribit.md#funding)) |
| commission in a third asset | the fee is set to zero and left out, with one WARN per session | BNB-discounted Binance fees under-report costs ([Troubleshooting](troubleshooting.md#orders-and-reconciliation)) |
| cross-instrument risk | position limits are per instrument; `max_loss` and the exposure caps are the only portfolio-wide limits | a hedged pair and two outright positions look the same to per-instrument limits |

Use `tools/pnl_report.py`, which recomputes PnL from the journal and reconciles it with account snapshots, as the record, not the engine's number.

## Rate limits and bans

The connectors hold themselves to 90% of the venue's limit; `[risk] orders_per_sec` and `burst` add an engine-side bucket, off by default. An order refused by either is rejected, never queued; cancels are exempt.

- Binance takes its limits from `exchangeInfo` at start-up, then sizes the order windows by the account's own limits (`GET /api/v3/rateLimit/order` and every WS API reply), so an account with raised limits uses them ([Binance Spot](../../reference/venues/binance-spot.md#rate-limits)). If `exchangeInfo` has no usable `rateLimits` and the account query fails, no bucket is active.
- A Binance HTTP 418 IP ban trips the venue with `VenueHardStop`. No REST request goes out until the ban's end, which the venue names (2 minutes when it does not): a request during it would lengthen it. Then the connector renews its listenKey, reconciles, and sends the cancels and cancel-all that waited. The ban is per IP: every process on the host shares it.

Set `[risk] orders_per_sec` and `burst` explicitly, and raise `[engine] min_requote_ticks` and `min_requote_interval_ms` to cut the request rate at the source.

## Clocks

Binance and Bybit sign requests with a timestamp and a receive window (`recv_window_ms`, default 3000 and 5000 ms). Both measure the venue's clock offset at start-up, every 30 minutes and after a timestamp error, and apply it when signing. An offset above 1000 ms logs `clock offset to venue is <n> ms`. Deribit needs no timestamp.

`[risk] stale_md_ms` uses the engine's own clock, not the host's. Run chrony or systemd-timesyncd set to slew, not step, and watch `clock_offset_ms` in `fastmm-top`.

## Keys

Keys come from the environment through `${VAR}` in `[venues.*]`. A literal secret is refused unless `--allow-inline-secrets` is given. An unset `${VAR}` is an error, except that `--dry-run` clears a missing `api_key`, `api_secret` and `api_passphrase`. Secrets print as `***` and are redacted from the journal.

The venue checks a key's permissions: a wrong one surfaces when a request is refused, and the venue trips with `VenueFatal`.

`--record-raw <dir>` writes WebSocket frames verbatim. On Binance the order channel's frames carry `apiKey` and `signature`, so record market data only.

Use one key per engine, trading permission only, no withdrawals, IP-allowlisted where the venue supports it ([Go-live checklist](go-live-checklist.md#keys-and-access)).

## Host setup

| Item | What to set |
|---|---|
| service files | `deploy/fastmm-live.service`, `fastmm-live@.service` and `fastmm-gateway.service` restart on failure; the `fastmm-live` units also set `LimitMEMLOCK=infinity` and `CPUAffinity=2 3`. Set the paths, user and cores ([Deploy a release](deploy.md#run-under-systemd)) |
| binaries | `scripts/package-release.sh` makes the release tarball with every `fastmm-*` program |
| container | `deploy/docker/Dockerfile.production` runs non-root with the distro CA bundle; set ulimits and a memory limit ([Deploy a release](deploy.md#run-the-container)). `deploy/docker/Dockerfile` and `compose.yml` are the demo, as root |
| latency profile | `fastmm init --profile production` writes `production.toml`, a Binance Spot config with these settings. `configs/profiles/production-latency.toml` is the same `[engine]` table for the Nasdaq simulator |
| log rotation | point `[logging] file` at a path your rotation handles, or let `mirror_level` send warnings to stderr |

The latency profile needs these host settings:

- `isolcpus`, `nohz_full` and `rcu_nocbs` on the engine and network cores;
- the `performance` governor;
- NIC interrupts on other cores;
- transparent huge pages at `madvise` or `always`;
- a raised `ulimit -l`.

`sudo scripts/host-setup.sh tune` sets the huge pages, IRQ affinity and governor.

Without `nohz_full`, a spinning thread is stopped for 5 to 10 µs by every timer tick, a thousand times a second; with it, by none. Isolation does not stop a TLB shootdown: when the process unmaps memory, every CPU it runs on takes a 1 to 2 µs interrupt. The journal writer avoids mapping files for that reason.

Next: the [Operations runbook](runbook.md) for first deploy, daily checks and incidents.
