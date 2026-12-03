# Hand over a running session

Replace a running `fastmm-live` with a new build or configuration on the same `[engine] name`, with never two processes trading the account. The old session cancels its orders and exits; the new one starts from its position, loss budget, client order ids and strategy state. Quoting pauses for one restart. With `[engine] succession = "adopt"` the orders stay at the venue instead and the new session takes them over, queue positions included ([Keep the orders resting](#keep-the-orders-resting)).

## 1. Turn on the instance lock

Start the running session with the lock on:

```toml
[engine]
name = "mm"
instance_lock = true          # one process of this engine name at a time
# lock_file = "/run/fastmm/mm.lock"   # default <journal_dir>/<name>.lock
```

The lock is an exclusive `flock(2)`. A session takes it before it touches the kill file, the store, the epoch file or a venue, and releases it after its shutdown has cancelled, flushed and closed them. A second start on the same name exits 8 and touches nothing:

```text
fastmm-live: process 41377 holds the instance lock runs/mm.lock and trades this engine's account. Take it over with --takeover, wait for it with --standby, or stop it.
```

The kernel drops the lock when the process dies, so a crash, `kill -9` or OOM kill never leaves it held. The file stays, holding the last holder's pid. `flock` is local to one host: two hosts sharing a `journal_dir` over NFS are not kept apart.

A session also refuses to start when another session without the lock answers on its control socket.

## 2. Start the new process

Take over at once:

```bash
fastmm-live --config mm-v2.toml --takeover
```

Or start a waiting process and choose the moment yourself:

```bash
fastmm-live --config mm-v2.toml --standby &
fastmm-ctl --name mm handoff
```

The new configuration may change anything except `[engine] name`, `journal_dir`, `lock_file` and the control socket path, which is how the two processes find each other. `--standby` and `--takeover` take the lock whatever `instance_lock` says. Python takes the same options: `python -m fastmm run ... --takeover` or `fastmm.run_live(..., takeover=True)`.

A `--standby` without `--takeover` waits for the lock however long it takes. Run it under a supervisor that does not also restart the running session.

## What happens

| Step | New process | Running process |
|---|---|---|
| 1 | Loads the configuration and the strategy, the venues' reference data and the account fees (read-only REST); finds the lock held | trades |
| 2 | Warm standby: takes the next session epoch, opens its journal, connects to the venues' market data only and starts its engine and strategy; every order is refused (`NotReconciled`) | trades |
| 3 | Once every book is synced (at most 30 s), `--takeover` sends `handoff` to the control socket; `--standby` waits for whoever stops the running session | answers `ok handing over` |
| 4 | keeps reading market data | `fastmm-live: shutting down (control socket: handoff)`: control socket closed, kill switch, cancel-all on every venue, engine and network threads stopped, journal trailer, `[strategy] state_file` written, store session closed, kill file written |
| 5 | | `instance lock <path> released`, exit 0 |
| 6 | Takes the lock (it polls every 10 ms): `standby: instance lock <path> taken over`. Reads the kill file, the strategy state and the store's positions, opens the store, the status file and the control socket, and opens each venue's private channels: `standby: took over after <n> ms warm` | |
| 7 | Replays the venue's executions since the store's last fill, reconciles, quotes: `every venue has reconciled its orders and executions since the start; orders are sent from now on` | |

The new process logs each stage:

```text
standby: instance lock <path> taken over
standby: took over after <n> ms warm
every venue has reconciled its orders and executions since the start; orders are sent from now on
```

Against the local simulator, a warm standby's first order comes about 35 ms after the `handoff`; a cold start's comes 100 to 200 ms after the old process exits. On a real venue the warm pause is the private-channel connect and the reconciliation.

A cold standby stops after loading, before it connects at all. After the lock it does everything a warm one does, plus the market-data connect and the book snapshots.

No order rests at the venue between the cancel-all and the new quotes. An old order the cancel-all missed carries the old session epoch, so the new session's start-up sweep cancels it (`cancelling unknown live order <id>`).

## Keep the orders resting

Set this in the new process's configuration:

```toml
[engine]
succession = "adopt"
succession_timeout_ms = 10000   # default
```

`--takeover` then sends `handoff keep`, and the old session leaves its orders where they are. The new session adopts them at its first reconciliation: each order the venue reports with a client order id of an earlier epoch of this engine joins the order book of the new engine and its strategy's quote ladder, ranked by price from the touch. The strategy's next quotes keep an order whose level still asks for about its price (the usual `min_requote_ticks` and `min_qty_bps` hysteresis) and move or cancel the rest. An order kept this way keeps its place in the venue's queue.

| Step | New process | Old process |
|---|---|---|
| 3 | sends `handoff keep` | answers `ok handing over, keeping the orders`; its engine sends nothing new from here, and the quotes rest where they are |
| 4 | | waits up to 1 s for orders in flight to be acknowledged, then shuts down as usual without the kill switch and without a cancel-all; venues that cannot keep orders are cancelled as before |
| 5 | | releases the lock, then asks the new process's control socket `succession` every 20 ms |
| 6 | takes the lock, replays the executions, reconciles: `<venue>: <n> order(s) an earlier session left resting adopted so far` | |
| 7 | answers `ok settled adopted=<n>` once every venue has reconciled | `succession: the successor settled the orders`, exit 0 |

An order that fills between the two sessions is booked by the new one from the venue's execution replay, the way a restart books it. Nobody moves the orders between step 3 and step 6. That gap is the new process's lock pick-up, private-channel connect and one open-order snapshot.

If the new process has not settled the orders `succession_timeout_ms` after the lock was released (it failed to start, it cannot reach the venue), the old process cancels them with each venue's cancel-all and logs `no successor settled the orders`. A new process that was only slow then sees its adopted orders cancelled and quotes again. With a [sentinel](run-a-sentinel.md) the old process keeps renewing the lease until the orders are settled or cancelled and does not release it; the new process takes the lease over.

Which venues keep their orders is the connector's call (`VenueCapabilities::adopt_orders`). Binance Spot does. On the others the old session cancels as before and the new one starts from an empty book. Adoption also needs a session that connects to the venue itself (a strategy behind `fastmm-gateway` has its orders cancelled by the gateway when it detaches) and no `--dry-run`.

`fastmm-ctl --name mm handoff keep` asks the same of a running session by hand, for a `--standby` with `succession = "adopt"`. Sent to a session with no successor waiting, it ends with the cancel after the timeout.

A session that starts with `succession = "adopt"` adopts an earlier session's orders at any start, not only a handoff: after a crash, or a `--standby` that takes over from a session that died, the orders the dead process left are adopted instead of cancelled by the start-up sweep. Orders of the current epoch, orders without a FastMM client order id and orders on an instrument the session does not trade are cancelled as unknown, and an order found at a later reconciliation (after a reconnect) is always cancelled.

## Warm standby

A standby waits warm when all of these hold:

- it holds no lock at start;
- it connects to the venues itself, not through `--gateway`;
- it runs `threading = "split"`;
- every venue it trades can hold its private channels back and replay executions before it quotes. Binance Spot can ([Venue connectors](../../reference/venues.md)).

Otherwise it waits cold. A pool member opens nothing before the lock.

Until it takes the lock, a warm standby:

| Does | Does not |
|---|---|
| read market data, sync books and run the strategy's hooks, so the strategy warms up | send, cancel or query anything of the account: no order entry, user stream, execution replay or open-order sweep |
| refuse its own quotes quietly (`set_quotes` returns false, an order fails with `NotReconciled`), counting no reject | write the kill file, strategy state file, store, status file or control socket |
| write its own journal | |
| use the next session epoch, so its client order ids are its own | |
| read the kill file once, and exit 6 on a latched `max_loss` trip | |

At takeover the engine receives the PnL from the kill file and the strategy state from `[strategy] state_file`. `restore()` runs then, after the warm-up, so the strategy keeps what it learnt from market data. A strategy whose `restore()` replaces everything loses only the warm-up. A replay of the journal applies the carried PnL and restores nothing.

A standby that stops before it took over cancels nothing: the orders at the venue are the running session's.

## When the running session dies

A warm standby next to a session that crashes, is killed or loses its host's process takes the lock as soon as the kernel frees it, within 10 ms, and starts as the session's successor. With `succession = "adopt"` it takes over the orders the dead process left resting, the way a [kept handoff](#keep-the-orders-resting) does: its first reconciliation adopts each one, the strategy's next quotes keep those that still match, and nothing is cancelled first. Fills between the death and the reconciliation come back with the venue's execution replay.

The strategy state is the part a crash loses. The dead session wrote its state file last up to `[strategy] state_interval_s` before it died. Set this in the standby's configuration to restore the state the session had where its journal ends instead:

```toml
[engine]
standby_follow = true
```

The standby then asks the running session for its journal (`fastmm-ctl journal` answers the same) and replays it on a thread of its own as it is written, the replay `fastmm-replay` runs, one record behind the writer. At takeover it reads to the end of what the dead process wrote and restores the replayed strategy's `state()`:

```text
standby: following the running session's journal runs/mm-1796400461879419132.fmj
standby: instance lock runs/mm.lock taken over
standby: the strategy's state is where the journal runs/mm-1796400461879419132.fmj ends (412907 events replayed exactly, 5120 bytes), not the state file's
```

It uses the state file as before when the replay is no proof of the session's state:

| Case | Log line |
|---|---|
| The session ended its engine itself (a stop or a handoff, which write the state file last) | `the session before ended its journal ... itself` |
| A message the replay sent differs from the journal's outbound records | `the replay of ... did not send what the session sent (message <n> differs ...)` |
| The replay was still catching up with a long journal, or did not reach the end within 2 s | `the replay of ... had not reached its end` |
| The journal is another strategy's, or a state in it has another `state_version` | `following ... stopped: ...` |

Following needs the strategy's replay runner: a registered C++ strategy has one, a `LiveStrategy` sets `make_replay`. It costs the standby one replay of the session's inbound events, on the cores of its other threads. A `--takeover` does not follow: the session it replaces stops and writes its state file last.

## When a step fails

Until the running session accepts the handoff, every failure leaves it trading. After that, every failure ends with no process trading and no order resting.

| Failure | Result |
|---|---|
| The new process cannot load its configuration, strategy or reference data | It exits 3 or 4; the running session never hears of it. |
| The running session refuses `handoff`, has no control socket or does not answer within 5 s | `--takeover` exits 8; the running session trades on. |
| The old session's cancel-all fails | It exits 5 and releases the lock; the new session's start-up sweep cancels what is left. |
| The old session's shutdown hangs | The [shutdown watchdog](kill-switch-and-shutdown.md#shutdown-sequence) ends it 60 s after the stop; the new session starts and sweeps. |
| The lock is not free `[engine] handoff_timeout_ms` (75000 ms) after the handoff | `--takeover` exits 8. The old session is already stopping, so start again. |
| After `handoff keep`, the new process does not settle the orders within `succession_timeout_ms` | The old process cancels them on every venue that kept them, then exits (5 if a cancel-all failed). |
| The new process fails after taking the lock | It exits with that code and releases the lock. Start the old or the new build again. |
| The running session crashes while a `--standby` waits | The standby takes the lock and starts as [after a crash](running-in-production.md#restarts), adopting the orders left with `succession = "adopt"` ([When the running session dies](#when-the-running-session-dies)). |
| `SIGINT` or `SIGTERM` to a waiting `--standby` | It exits 0 and cancels nothing. |
| The kill file holds a latched `max_loss` trip at takeover | It exits 6 before opening its private channels. |

## What carries over

| State | How |
|---|---|
| Position | the store and the venue's execution replay; the old session writes its last fill before releasing the lock |
| Kill switch and `[risk] max_loss` budget | `[engine] kill_file`, written last by the old session |
| Client order ids | the next epoch from `[engine] epoch_file`; the epoch is the high 16 bits of every id, so the two sessions' ids never meet |
| Strategy state | `state()` and `restore()` with `[strategy] state_file` ([Strategy API](../../reference/strategy-api.md#state-across-sessions)), in C++ and Python; after a crash, from the replayed journal with `standby_follow` |
| `fastmm-ctl param`, `limits` and scoped pulls | not carried: put them in the new configuration |

The handoff cancels and requotes, so the old orders' queue positions are lost, unless the orders are [kept](#keep-the-orders-resting).

## Behind a gateway

A strategy attached to `fastmm-gateway` hands over the same way:

```bash
fastmm-live --config mm-v2.toml --gateway runs/gw.gw --takeover
```

The old process detaches and the gateway cancels its orders. The new one attaches once it holds the lock, so the gateway never sees two attachments with the same name. Books come from the gateway and its venue connections stay up, so the pause is shorter than a direct restart's.

A standby behind a gateway waits cold: the reference data and books are the gateway's, and an early attachment would claim the running session's instruments.

## Venue sessions across the handoff

| Venue feature | Across a handoff |
|---|---|
| Cancel-on-disconnect per connection (Deribit) | nothing to do |
| Account-wide dead man's switch (Binance USDⓈ-M `countdownCancelAll`) | the old process stops it, the new one arms it; the lock orders the two |
| User stream, Binance USDⓈ-M | the new process reuses or renews the account's listenKey, which FastMM never deletes |
| User stream, Binance Spot | one subscription per WebSocket API connection |
| Request weight | both processes use it while the new one loads reference data, a few requests |
| Account settings set at load (Binance USDⓈ-M `leverage`, `one_way_mode`) | changed while the old session still trades; change them only when its position allows |
