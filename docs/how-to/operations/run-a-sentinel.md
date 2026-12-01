# Run a sentinel

Cancel a session's orders from a second host when the session's host dies, hangs or loses its network. Use it for venues with no venue-side dead man's switch, `none` in the [capabilities table](../../reference/venues.md#capabilities).

The session holds a lease from `fastmm-sentinel` and renews it over UDP every quarter of `sentinel_lease_ms`. When the session cannot renew, it pulls its quotes and cancels its orders itself. When the sentinel hears nothing for the lease plus its grace, it cancels every order on the session's accounts.

| Event | Session | Sentinel |
|---|---|---|
| Lease not granted yet (start-up) | does not quote | idle |
| Lease runs out (sentinel or network gone) | pulls quotes, cancels its orders, keeps running; quotes again on the next grant | cancels on every account the grace later, then every `--repeat-ms` for `--repeat-for-s` |
| Session killed or host down | gone | cancels the lease plus the grace after the last renewal |
| Clean stop (`SIGTERM`, `fastmm-ctl stop`, a handoff) | cancels, then releases the lease | goes idle, cancels nothing |
| Handoff that keeps the orders (`handoff keep`) | renews until the successor has settled the orders or it cancelled them, then stops without a release | the successor's renewals carry the lease on; without them it cancels the lease plus the grace later |

The session's lease is measured from the send time of each renewal, the sentinel's from its arrival, so the session always stops at least the grace before the sentinel cancels. A renewal that reaches the sentinel during its cancels is answered "pending", and the session quotes again only after they finish.

## 1. Configure the session

```toml
[engine]
name = "mm"
sentinel = "10.0.2.15:7400"            # the sentinel's host, in another availability zone
sentinel_lease_ms = 1000                # renewed every 250 ms
sentinel_key = "${FASTMM_SENTINEL_KEY}"
```

`sentinel_key` signs every datagram with HMAC-SHA256; the sentinel also drops a datagram whose clock is more than 5 s from its own, so keep both hosts on NTP. Without a key, anyone who can reach the port can hold or release the lease: leave it out only on a private network.

A session behind a `fastmm-gateway` has no sentinel of its own: the sentinel cancels whole accounts. A dry run ignores the setting.

## 2. Start the sentinel on the other host

The sentinel reads the session's own configuration file. Give its host API keys of the same accounts in the same environment variables, with trading permission only and bound to that host's address.

```bash
export FASTMM_SENTINEL_KEY=... BINANCE_API_KEY=... BINANCE_API_SECRET=...
fastmm-sentinel --config mm.toml --check
fastmm-sentinel --config mm.toml --listen 0.0.0.0:7400 --log sentinel.log
```

`--check` loads every venue's reference data and exits. Several `--config` guard several sessions from one sentinel, each by its `[engine] name`; `--venue` restricts the cancels to some venues. The [command line](../../reference/cli.md#fastmm-sentinel) lists the timing flags.

The grace (`--grace-ms`, default 500 ms) has to cover the session's reaction: up to 50 ms for its main loop to see the lost lease, then one round trip for its cancels.

## 3. Check it

A session waiting for its first grant logs every 10 s:

```text
sentinel 10.0.2.15:7400: no lease (40 renewals sent, 0 granted, 0 pending, 0 dropped): not quoting
```

`fastmm-ctl status` shows the lease:

```text
sentinel   10.0.2.15:7400 lease=held left_ms=912 sent=5120 granted=5118 pending=0 dropped=0 rtt_us=410
```

The engine journals every change as a `Lease` control, so a replay with `[backtest] controls_from_journal` pulls quotes where the session did.
