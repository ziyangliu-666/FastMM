# Operate a running session

You need a running `fastmm-live` session and `fastmm-ctl` from the same build. Each `fastmm-ctl` call sends one command and prints the reply:

```bash
fastmm-ctl --name sim-local status
fastmm-ctl --name sim-local pull --instrument BTCUSDT
fastmm-ctl --name sim-local flatten --max-slippage-bps 30
```

The journal records every command that reaches the engine, so a replay reproduces the session ([Determinism](../../explanation/determinism.md)). `status`, `stop`, `handoff`, `succession`, `journal` and `ab` do not go through the control ring. `param` is checked against the strategy's schema first; the update it sends is journaled with its `--source`.

## The socket

| Property | Value |
|---|---|
| Path | `<journal_dir>/<engine name>.ctl`; `fastmm-live --control <path>` moves it, `--no-control` leaves it out |
| Type | `AF_UNIX`, `SOCK_SEQPACKET`: one datagram per request, one per reply |
| Mode | 0600, created at start, removed at shutdown |
| Reach | local only; tunnel over SSH from another host |

The socket's file mode is the only authorisation. Keep `journal_dir` out of shared directories, and run the session and `fastmm-ctl` as the same user, or give the directory a group and `chmod g+x`.

Any `SOCK_SEQPACKET` client works. `nc -U` does not, because it speaks stream and datagram sockets only:

```bash
echo status | socat - UNIX-CONNECT:runs/mm.ctl,socktype=5
```

A reply means the command is queued. The engine runs it at its next step; `fastmm-ctl status` or `fastmm-top` shows the effect.

## The commands

Replies start with `ok` or `error`, and `fastmm-ctl` exits 0 or 1, except for `status` and `help`.

| Command | What it does |
|---|---|
| `pull [--instrument SYM \| --venue NAME]` | Stops quoting and pulls the quotes, in the whole session or in one scope. Working orders that are not quotes stay. |
| `resume [--instrument SYM \| --venue NAME]` | Quotes again. Without a scope it also clears every scoped pull and stops a running flatten. |
| `kill` | Trips the global kill switch: quoting off, quotes pulled, working orders cancelled. The position stays. |
| `unkill` | Clears the kill switch and quotes again, as `SIGHUP` does, including a [latched `max_loss`](kill-switch-and-shutdown.md#the-latched-loss-budget). |
| `flatten [--instrument SYM] [--max-slippage-bps N]` | The engine works the position off itself, also while the kill switch is set ([below](#flatten)). |
| `reduce-only on\|off [--instrument SYM \| --venue NAME]` | Refuses every order that would take a position further from zero, in the whole session or one scope ([below](#reduce-only-mode)). |
| `pool home SYM ACCOUNT [--free]` | Moves the instrument's home in its account pool to that account and pins it there; `--free` leaves later moves to the planner ([Keep each position on one account](home-placement.md)). |
| `universe add VENUE:SYM [--tier T]` | Lists a symbol the session was not started with ([below](#add-an-instrument)). |
| `universe tier SYM T` | Sets an instrument's tier: `known`, `watched` or `quoted` ([below](#tiers)). |
| `universe retire SYM` | Retires an instrument: reduce-only until no position or order is left, then `known` ([below](#retire-an-instrument)). |
| `universe list` | The instrument table: id, venue and symbol, trading status, tick, lot, minimums. |
| `pool sweep on\|off\|pause VENUE`, `pool sweep SYM` | Turns the pool's sweep on or off or pauses it, or moves one instrument's pieces home now ([Sweep pieces](sweep-pieces.md)). |
| `param <name>=<value> ... [--instrument SYM \| --group G] [--source WHO]` | New strategy parameters ([below](#confirm-a-parameter-change)). |
| `param --reset <name> ... [--instrument SYM \| --group G]` | Gives the scope the shared values again ([Values per instrument](../strategies/live-ab-by-instrument.md#set-values-per-instrument)). |
| `params [--instrument SYM]` | The parameters' values and the update counters. |
| `limits <key>=<value> ... [--force]` | New risk limits ([below](#change-a-limit)). |
| `ab`, `ab stop`, `ab promote <arm>` | Show, end or promote the A/B test ([Run an A/B test](../strategies/ab-test.md#run-it-live)). |
| `stop` | Shuts down as `SIGTERM` does: kill switch, cancel-all on every venue, exit. |
| `handoff` | `stop` for a successor waiting on the instance lock; the lock is released last ([Hand over a running session](hand-over-a-session.md)). |
| `handoff keep` | The same, but the orders on the venues that can keep them stay for the successor to adopt; cancelled if it has not settled them within `[engine] succession_timeout_ms` ([Keep the orders resting](hand-over-a-session.md#keep-the-orders-resting)). |
| `succession` | `ok settled adopted=<n>` once every venue's first reconciliation has ended (the orders an earlier session left were adopted or cancelled), else `ok waiting`. |
| `journal` | `ok <path>`: the first part of the journal the session writes, which a [following standby](hand-over-a-session.md#when-the-running-session-dies) replays. |
| `log-reopen` | Opens the log file again, as `SIGUSR1` does ([below](#rotate-the-log)). |
| `status` | The `fastmm-top` frame plus the limits in force. |
| `help` | The command list. |

`--instrument` takes a symbol, or `<venue>:<symbol>` when a symbol trades on more than one venue. A scoped pull stays until a matching `resume`; `unkill` does not clear it.

## Confirm a parameter change

`param` validates the values before it sends anything. An unknown name, a value out of range or a failed `validate()` is refused ([Strategy parameters](../../reference/strategy-api.md#parameters)):

```bash
fastmm-ctl --name mm param half_spread_bps=99999
```

```text
error parameter 'half_spread_bps': value 99999 outside [0, 10000]
```

1. Send the change with `--wait`, so `fastmm-ctl` waits until the engine has applied it. It exits 4 if that takes longer than the wait in ms. `--source` names who asked, at most 39 bytes.

    ```bash
    fastmm-ctl --name sim-local --wait 5000 param half_spread_bps=7 --source scheduled:drain
    ```

    ```text
    ok param queued seq=1 source=scheduled:drain (every instrument)
    ok param applied seq=1
    ```

2. Read the values back:

    ```bash
    fastmm-ctl --name sim-local params
    ```

    ```text
    ok published=1 applied=1 pending=0 engine_updates=1 last_seq=1 last_origin=control last_source=scheduled:drain
    values=applied
    half_spread_bps=7
    skew_bps_per_unit=1
    quote_qty=0.001
    max_inventory=0.01
    requote_threshold_ticks=1
    pull_on_stale_ms=2000
    levels=1
    level_step_ticks=1
    ```

`published` counts the updates sent; `applied` is the sequence number of the last one the engine applied. While they differ, the values shown are the ones about to be applied (`values=published`). The same counters are under `params` in the [status file](../../reference/status-file.md), and the journal records each update ([Journal format](../../reference/journal-format.md#parameter-updates)).

A strategy that publishes its own parameters (`LiveStrategy::set_params`) numbers the updates itself. Its replies carry no `seq`, `--wait` cannot confirm them and `params` shows no values.

## Change a limit

The keys are the `[risk]` keys, `check_balance` included, and `factor.<NAME>.max_net` for a factor of the session (`[factors]`, `[risk.underlying]`; `underlying.<BASE>.max_net` is the older name). Keys you do not name keep their values.

```bash
fastmm-ctl --name mm limits max_position=0.5 orders_per_sec=10
```

```text
ok limits queued (2 key(s))
```

A new limit applies at the next pre-trade check. `price_collar_bps` and `fat_finger_bps` apply at each instrument's next book or trade update, when their bands are recomputed.

Turning a limit off (`0`, or `false` for `stp` and `check_balance`) needs `--force`. `burst=0` is not off: it means `orders_per_sec`.

```bash
fastmm-ctl --name mm limits max_loss=0
```

```text
error this turns off max_loss; add --force to mean it
```

A session whose instruments settle in more than one currency and that has no `[accounting]` refuses to turn on `max_loss`, `max_gross_notional` or `max_net_notional`, as it does at start-up.

Each applied change is logged (`risk limit replaced by the operator: max_loss 100 -> 0 (--force)`), journaled and stored with the values before and after. List them with `fastmm-pnl limit-changes` ([Storage](../../reference/storage.md#limit_changes)).

## Flatten

The engine runs `flatten` itself, so it works when the strategy is what broke. It goes in three steps:

1. Stops quoting in its scope, pulls those quotes and cancels the working orders there.
2. Every `[engine] flatten_interval_ms` (500 ms by default), sends a reduce-only IOC limit order for each instrument that is not flat and has no slice in flight. The price is `--max-slippage-bps` through the touch (default `[engine] flatten_slippage_bps`, 25 bps), rounded to the tick.
3. Ends when every instrument in scope is flat.

One slice per instrument is out at a time, so a position is never sold twice. A slice is capped at `[risk] max_order_qty`, so a large position takes several sweeps.

| Check | Applies to a flatten order |
|---|---|
| Global kill switch, `max_position`, self-trade prevention | no |
| Venue kill switch, price collar, fat-finger band, `max_order_qty`, `max_order_notional`, `min_notional`, rate limit | yes |

A slice a limit refuses is retried at the next sweep. If the price collar is narrower than the slippage, no slice can pass; widen it with `limits price_collar_bps=...`.

Progress is in `fastmm-ctl status` and the status file. `fastmm-top` shows `FLATTENING (1 left)`, and Prometheus gets `fastmm_flatten_state`, `fastmm_flatten_instruments_left` and `fastmm_flatten_orders_total`.

```text
flatten    state=Working instruments_left=1 orders=3
```

### When it cannot fill

| Case | What happens |
|---|---|
| A slice is rejected or does not fill | The next sweep reprices against the touch and tries again. |
| No valid book | Nothing is sent for that instrument until the book is back. |
| The rest is below the lot or `min_qty` | Logs `flatten leaves <qty> on <symbol>: below the tradable minimum` and counts the instrument as done. |
| `[engine] flatten_timeout_ms` (60000 by default) elapses | `state=TimedOut`, an ERROR line with the instruments still holding a position, no more orders; quoting stays off. Widen the slippage or collar and `flatten` again, or `resume`. |
| `flatten_timeout_ms = 0` | No deadline. |

`resume` without a scope stops a running flatten (`state=Stopped`). `kill` does not, and a `flatten` after a kill runs with the kill switch still set. The session's own shutdown (`stop`, `SIGTERM`, `--duration`) ends it.

When the engine trips its own kill switch, `fastmm-live` exits. Set `[engine] on_kill = "stay"` to keep the session running and able to take `flatten`.

### A restart during a flatten

A restart does not resume a flatten. The shutdown cancels the slice in flight, the new session quotes as `[engine] quoting_enabled` says, and the position is still there; run `flatten` again. `tools/journal_dump.py` on the old journal prints the `Flatten` command, each sweep and each order.

## Reduce-only mode

`reduce-only on` keeps the strategy trading out of its positions and stops it from building new ones, for example over a market open. Orders that reduce keep working. For an event that recurs, a [scheduled window](schedule-windows.md) switches it on and off at local time.

```bash
fastmm-ctl --name sim-local reduce-only on --instrument BTCUSDT
fastmm-ctl --name sim-local reduce-only off
```

While the mode holds an instrument:

| Order | What happens |
|---|---|
| New order or replace that leaves the position, with our open orders on its side, nearer zero | sent; one through zero passes when it closes more than it opens (long 10, a sell of 15) |
| Any other new order or replace, every one on a flat position | refused with `ReduceOnly` ([Reject reasons](../../reference/errors.md#pre-trade-checks-engine)) |
| Working order on the side that adds when the mode comes on | cancelled; one still in flight is cancelled at its acknowledgement |
| Cancel, flatten slice | sent |

The scopes add up: an instrument is held while its own, its venue's or the session's switch is on; a pool's members follow the primary's venue switch. `off` with a scope clears that switch only; `off` without one clears every switch. `[risk] reduce_only = true` starts the session with the session's switch on, and `[venues.<name>] reduce_only = true` with that venue's ([Configuration](../../reference/configuration.md#risk)).

A strategy reads the mode with `ctx.reduce_only(id)` ([Strategy API](../../reference/strategy-api.md#context)) and quotes only the reducing side; one that does not read it has its adding quotes refused. `fastmm-top` shows `REDUCE-ONLY`, and `status` adds a line:

```text
reduce     session=off venues=0x0 instruments=1
```

Each switch is journaled, so `fastmm-replay` reproduces it, and a backtest over the journal replays it with `[backtest] controls_from_journal = true`. A restart starts from the configuration, not from the last switch.

## Rotate the log

`fastmm-live` and `fastmm-gateway` keep `[logging] file` (or `--log`) open. After logrotate renames the file, `SIGUSR1` or `fastmm-ctl log-reopen` flushes to the renamed file and opens the path again. This avoids `copytruncate`, which loses the lines written between its copy and its truncate.

```text
/var/log/fastmm/*.log {
    daily
    rotate 14
    compress
    delaycompress
    postrotate
        systemctl kill -s USR1 'fastmm-live@*' fastmm-gateway
    endscript
}
```

If the path cannot be opened, the log keeps going to the old file, stderr says so, and `log-reopen` replies with an error.

## Add an instrument

`universe add binance:SOLUSDT` lists a symbol while the session runs. The venue reads its rules (`exchangeInfo`), the engine gives it the next id, and the venue subscribes its streams on the open market-data connection; the other instruments' books are not touched. The strategy hears of it in `on_instrument` ([Strategy API](../../reference/strategy-api.md#instruments-listed-while-the-session-runs)).

The session needs room for it from the start:

```toml
[engine]
max_instruments = 64   # the configured instruments count; 0 lists nothing more
```

Each slot costs about 9 KB of book and state on the engine thread, allocated at start, so a listing allocates nothing there. Ids are never reused: an instrument stays in the table until the session ends. `universe add` on a symbol the table has already sets its tier.

Binance Spot, Binance USD-M and Deribit list symbols; other connectors refuse it, and so does a session attached to `fastmm-gateway`, where the gateway lists them: `fastmm-ctl --gateway <name> universe add VENUE:SYM`, and every attached strategy hears of the listing at the gateway's id. A strategy then claims the instruments it trades ([Strategy API](../../reference/strategy-api.md#under-a-gateway)); `universe list` on the gateway shows who trades each. A USD-M symbol is listed with the account's current leverage and margin type and an 8-hour funding interval until the next start reads `fundingInfo`. Fees are the venue's `[venues.<name>.fees]`.

Rather than adding symbols one by one, [`[[universe]]`](../../reference/configuration.md#universe) rules let the connector find them: it reads the venue's list at start and every `refresh_s`, and lists each symbol a rule matches that the table lacks, at the rule's tier.

The journal records the listing, so a replay lists the same instrument at the same id. A journal part opened after it has the instrument in its header table ([Journal format](../../reference/journal-format.md)).

### Tiers

| Tier | Market data | Orders |
|---|---|---|
| `quoted` | the whole book, trades | yes (the default, and every configured instrument's tier at the start) |
| `watched` | best bid and ask, trades | no new orders; cancels and `flatten` go |
| `known` | none | no new orders; cancels and `flatten` go |

Moving an instrument below `quoted` pulls its quotes. While it has working orders or a position it keeps the whole book. On Binance a lower tier unsubscribes the depth stream, or every stream, on the open connection, as [market data on demand](host-tuning.md#market-data-on-demand) does; with `md_on_demand` an instrument nobody needs gets no data whatever its tier.

## Retire an instrument

`universe retire binance:SOLUSDT` takes an instrument out of trading without dropping its position on the floor. Reduce-only holds it and its orders that add to the position are cancelled; the strategy keeps quoting the side that reduces. Once it has no position left to trade and no order open, its tier is `known` and its market data goes. `universe tier SYM quoted` calls a retire off. To trade the position away rather than wait for the strategy, run `flatten --instrument SYM` after it.

The strategy does the same with `ctx.retire` and `ctx.admit` ([Admit and retire](../../reference/strategy-api.md#admit-and-retire)). With `[engine] expiry_pull_s` the engine retires an instrument with an expiry that long before it expires, and refuses to admit it again; past its expiry it is gone.

## Behind a gateway

A strategy attached to `fastmm-gateway` has its own socket and takes every command above. The gateway's socket, `fastmm-ctl --gateway <name>`, takes `pull`, `resume`, `kill` and `clear-kill` for every attached strategy or the account ([Run behind a gateway](run-behind-a-gateway.md#control)).

## What needs a restart

The control socket changes strategy parameters, risk limits and quoting state, in scopes of session, venue or instrument, and lists and retires instruments up to `max_instruments`. Removing an instrument from the table, venues, threads, ring sizes and the strategy itself need a restart. Single orders cannot be placed or cancelled from it, and `flatten` trades a position away without undoing its PnL.

Next: [Kill switch and shutdown](kill-switch-and-shutdown.md).
