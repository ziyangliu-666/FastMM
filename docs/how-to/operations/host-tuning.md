# Tune the host

Cores, connections, idle states, interrupts and scheduling for a low-latency session, and how to receive less market data. What to set before any keyed session: [Run in production](running-in-production.md).

These `[engine]` keys are off by default. When the process lacks the permission for one, it logs a warning and runs without it.

| Key | Effect | Section |
|---|---|---|
| `cpu`, `net_cpus` | pin the engine and network threads | [Cores](#cores) |
| `aux_cpus` | place every other thread | [Cores](#cores) |
| `endpoint_select` | connect to the fastest of a venue's addresses | [Venue addresses](#venue-addresses) |
| `cpu_dma_latency_us` | keep CPUs out of slow idle states | [Idle states](#idle-states) |
| `log_irq_affinity` | log where NIC interrupts land | [NIC interrupts](#nic-interrupts) |
| `rt_priority`, `net_rt_priority` | `SCHED_FIFO` for the hot threads | [Real-time scheduling](#real-time-scheduling) |

## Cores

Before its hot threads start, `fastmm-live` moves every other thread of the process (journal, store, audit, treasury, resolvers, main) to the CPUs in `[engine] aux_cpus`. Without `aux_cpus` they go to every CPU the process may use except `cpu`, `net_cpus` and the venues' `md_copy_cpus`. When those take every CPU, the other threads share the cores of network threads that block when idle, and only if every network thread polls do they share a polling core; a warning says which. Threads started later inherit the mask. The log shows `thread affinity: <n> thread(s) of this process moved to CPUs <list>`. `fastmm-gateway` does the same for `net_cpus`.

A thread that polls is preempted by every other thread that lands on its core, thousands of times a second when the store and audit threads are busy, and each time its market data waits. With no core to spare, give the host more cores, or name in `aux_cpus` the core whose network thread can best take the turns.

The start-up `topology:` lines name each hot thread with its CPU, the cores online and where the other threads may run. A warning follows for each problem:

| Warning | Why it costs latency |
|---|---|
| two hot threads share a CPU, or are hyperthreads of one core | they take turns; with `spin_mode = "busy"` each spins through the other's time |
| more hot threads than physical cores | the same, for some of them |
| a pinned CPU is not online | the thread runs wherever the scheduler puts it |
| the journal, store, log and control threads may run on a hot core | they preempt it; the line names the CPUs to start on with `taskset -c` |
| `spin_mode = "adaptive"` with threads alone on their cores | an idle thread sleeps and pays a wake-up on the next event |

Count one hot thread for the engine and one per venue. Five accounts on one venue plus a hedge venue make seven: seven physical cores and one more for everything else, 16 vCPUs on a VM where CPU n and n + 8 share a core.

Venues that `net_cpus` puts on one core, other than the engine's, share one polling network thread when it polls (`spin_mode = "busy"`, or `"adaptive"` with `net_spin_dedicated = true`). It gives each venue its turn and never sleeps, so an order waits at most for the other venues' turns. The topology line shows them as one thread (`net 1 (spot_b) + net 2 (spot_c)`). Without polling, each venue keeps its own thread.

## Redundant market data

`[venues.<name>] md_copies = n` opens `n` more connections that carry the venue's top-of-book streams again (Binance and Binance USDⓈ-M: the bookTicker streams). Each update reaches the engine once: whichever connection delivers it first pushes it, and the others drop it by the update id. A push server that stalls, or a network thread that waits for its core, then costs nothing while another connection delivers.

By default the copies run on the venue's own network thread, so they cover a slow connection but not a slow thread. `md_copy_cpus` gives copy `k` a thread of its own on that core, with its own ring into the engine:

```toml
[venues.binance_usdm]
md_copies = 2
md_copy_cpus = [5, 6]   # copy 1 on core 5, copy 2 on core 6; the venue's thread keeps its own md connection
```

When the session stops, each copy logs how many of its updates it delivered first: `binance_usdm: md copy 1: ... delivered 40210 of its 98311 updates first (40.9%)`. A copy that is never first adds nothing. The same line gives the bytes the copy received; the venue's status line gives its own connections' (`market data: ... MB received`).

## Market data on demand

A session configured with many instruments, of which the strategy quotes a few at a time, receives every instrument's depth, tickers and trades all day. On a cloud host that pays for its traffic, that is most of the bill: a session of 85 Binance Spot pairs (SBE) and their 85 USD-M perpetuals with four md copies received about 490 GB a day, 0.1 GB per spot pair at the median and 0.6 GB per perpetual, and each copy 89 GB of bookTickers. With `md_on_demand` the engine tells each venue which instruments it needs:

```toml
[engine]
md_on_demand = true
md_release_s = 60   # an instrument unneeded this long is released
```

An instrument is needed while the strategy wants it, while it has a position or working orders, and while the FX conversion prices with its book. Every instrument is wanted at the start; the strategy says which it does not want with `ctx.need_market_data(id, false)` ([Strategy API](../../reference/strategy-api.md)), and keeps wanting the ones it derives a fair value or a hedge from. Nothing is released before the first reconciliation, while the positions are not known.

A released instrument's streams are unsubscribed on the open connections, md copies included, and the engine gets a `Disconnected` state for it (`reason_code` `0x4d44`): its book is empty. `ctx.need_market_data(id, true)`, or a position or order on it, asks for it again; the venue subscribes the streams and the book comes back with a depth snapshot, within a second or two. Every change is an `MdDemand` control in the journal, and the book's state follows from the market-data events after it, so a replay sends the same messages. Binance Spot and USD-M follow the demand; other connectors keep every stream, and `fastmm-gateway` ignores it, since its books serve every attached strategy.

## Venue addresses

A venue's host name stands for several addresses, and from one host they are not equally near. From a Tokyo cloud host, each Binance host name resolved to 4 to 8 addresses at a time, from a larger set that rotates between lookups; a TCP connect took 170 to 200 µs to most of them and about 90 µs more to the rest. The system resolver hands out whichever comes first, so some connections sit on a slow address for their whole life.

With `endpoint_select = true` each connection to a host name goes to the fastest address instead:

```toml
[engine]
endpoint_select = true         # every venue; or set it per venue under [venues.<name>]
endpoint_probe_interval_s = 300
endpoint_probe_samples = 8
endpoint_switch_us = 50
```

Every lookup's addresses are added to those the host already had, and each is probed with `endpoint_probe_samples` TCP connects, closed with a reset at once; the median ranks it. A connection probes when it connects and on every reconnect, and a background thread probes every host in use each `endpoint_probe_interval_s`, off the network threads. An address no lookup has returned for three intervals (at least 10 minutes) is dropped.

A new connection takes the fastest address. Addresses within `endpoint_spread_us` of it count as equally fast, and among those it takes the one with the fewest connections, so the [market-data copies](#redundant-market-data) of a venue land on different addresses. When a connection to an address fails before it is up (connect, TLS, WebSocket upgrade), the next attempt takes the next address, and the failed one is skipped for a minute. A live connection that rolls over (Binance and Binance USDⓈ-M, which roll over before the 24-hour cut) moves to the fastest address by the same make-before-break once its own is `endpoint_switch_us` slower or has left the lookups; other connections, and the REST connections, move when they next connect. TLS and the HTTP `Host` header keep the host name, so certificates are checked as before. Every connector that takes `source_ip` takes `endpoint_select`, and the probes leave from that source address.

The log names the address each connection took:

```text
binance_usdm: endpoint selection on: 8 connects per address, probed again every 300 s, moves when 50 us slower
ws fstream.binance.com:443 -> 18.180.152.40:443 connect 182 us, fastest 182 us of 8 addresses, 1 here
rest orders fapi.binance.com:443 -> 13.193.171.142:443 connect 170 us, fastest 170 us of 8 addresses, 1 here
endpoints stream.binance.com:9443: 9 addresses, fastest 54.249.96.217:9443 171 us, slowest reachable 287 us
ws rollover stream.binance.com:9443 -> 54.249.96.217:9443 connect 171 us, fastest 171 us of 9 addresses, 2 here
```

A `ws` line comes with each WebSocket connection that goes live, a `rest` line when a REST channel connects to a different address than before, an `endpoints` line when a background probe finds a new fastest address, and a `ws rollover` line when a connection moved. `here` counts the WebSocket connections on that address. To check the result from outside, compare the peers of the process's connections with the probe: `ss -tnp | grep fastmm-live`.

## Idle states

A core in a deep idle state (C-state) takes tens to hundreds of microseconds to wake. A busy-spinning thread keeps its own core awake; an adaptive thread blocked in a wait, and the core taking the NIC's interrupt, do not.

On an 8-vCPU Sapphire Rapids cloud VM with C6 at 190 µs exit latency:

| Wake-up of a thread blocked in `epoll_wait` on another CPU | default | `cpu_dma_latency_us = 10` | `cpu_dma_latency_us = 0` |
|---|---:|---:|---:|
| p50 / p99 | 114 / 166 µs | 8.1 / 8.9 µs | 3.3 / 3.8 µs |

On the same VM a DNS reply reached a busy-polling thread in 118 µs at the median with the NIC's interrupt CPU allowed into C6, and in 64 µs with C6 disabled on that CPU. A busy session pays that on every packet after a quiet spell.

When no limit is held, `fastmm-live` names the slow states at start: `idle states: CPUs 0-7 may enter C6 (190 us exit latency): ...`.

To hold every CPU of the host out of slow states while the session runs:

1. Let the service's group write `/dev/cpu_dma_latency`, then `sudo udevadm trigger --name-match=cpu_dma_latency`:

    ```text
    # /etc/udev/rules.d/99-cpu-dma-latency.rules
    KERNEL=="cpu_dma_latency", GROUP="fastmm", MODE="0660"
    ```

2. Set `[engine] cpu_dma_latency_us = 0` to keep every CPU in C0, or a few microseconds to allow C1.
3. Check the log for `cpu_dma_latency: CPUs held at <us> us exit latency or less (intel_idle)`. Without permission it says `cpu_dma_latency: 0 not held: /dev/cpu_dma_latency: Permission denied`.

The host then draws more power and leaves less turbo headroom to other cores. To limit only some cores, until the next reboot, disable their deep states in sysfs:

```bash
scripts/host-setup.sh cstates --cpus 2-3                     # each state's exit latency and whether it is disabled
sudo scripts/host-setup.sh cstates limit 10 --cpus 2-3       # disable the states slower than 10 us on CPUs 2 and 3
sudo scripts/host-setup.sh cstates restore --cpus 2-3        # enable them again
```

`--dry-run` prints the changes and needs no root. `scripts/host-setup.sh tune --cstate-max-latency 10 --cstate-cpus 2-3` applies the limit after the other tuning. Include the CPUs that take the NIC's interrupts.

## NIC interrupts

A receive interrupt runs the kernel's network processing on the CPU it lands on. Put a venue's queues on or next to its network thread's core and off the engine's:

```bash
sudo systemctl disable --now irqbalance                    # it moves interrupts back otherwise
scripts/host-setup.sh irq-affinity eth1 6 --dry-run        # the queue interrupts and where each would go
sudo scripts/host-setup.sh irq-affinity eth1 6,7           # queue 0 to CPU 6, queue 1 to 7, queue 2 to 6, ...
```

Run `irq-affinity` after `tune`, which first sends every interrupt to CPU 0. A managed interrupt refuses the change and the script says so.

With `[engine] log_irq_affinity = true`, `fastmm-live` logs each queue interrupt and its CPUs at start. One that may run on the engine's CPU is a warning:

```text
irq affinity: eth1 irq 45 eth1-TxRx-0 -> CPUs 6 (net 0)
irq affinity: eth1 irq 46 eth1-TxRx-1 -> CPUs 0-7 (engine net 0): it interrupts the engine's core
```

Most NICs, virtual ones especially, also hold receive interrupts back to batch packets (`ethtool -c eth1` shows `Adaptive RX: on` or a non-zero `rx-usecs`). A packet then waits that long, and a spinning thread does not shorten the wait. Turn it off on the trading interface, until reboot:

```bash
sudo ethtool -C eth1 adaptive-rx off rx-usecs 0
```

On a virtual NIC this cut a packet's delay from the sender's interface to the receiving socket from 17 to 15 µs at p50, 48 to 22 µs at p90 and 60 to 46 µs at p99. `log_irq_affinity` warns while it is on:

```text
irq affinity: eth1 holds receive interrupts back (adaptive-rx on, rx-usecs 20, rx-frames 0): a packet can wait that long before the kernel reads it; ethtool -C eth1 adaptive-rx off rx-usecs 0
```

For busy polling and kernel-bypass stacks on the order path, see [Low-latency TCP](low-latency-tcp.md); for AF_XDP and DPDK market data, [Receive a multicast feed](multicast-feeds.md).

## Real-time scheduling

`[engine] rt_priority = <1..99>` runs the engine thread under `SCHED_FIFO`, and `net_rt_priority` the network threads; with `threading = "single"` `rt_priority` covers both. A stray process or kernel worker on the core then waits instead of taking a time slice. The log says `rt_priority: fm-engine runs SCHED_FIFO at priority <n>`.

The process needs `CAP_SYS_NICE`, or an `RLIMIT_RTPRIO` at least as high. Under systemd, add one to `[Service]`:

```ini
LimitRTPRIO=50                     # an unprivileged user may then use priorities up to 50
AmbientCapabilities=CAP_SYS_NICE   # or: any priority, and other scheduling changes too
```

Without either the log says `rt_priority: SCHED_FIFO 50 for fm-engine refused: Operation not permitted (needs CAP_SYS_NICE or LimitRTPRIO)` and the thread runs on the default scheduler. A kernel built with `CONFIG_RT_GROUP_SCHED` also needs an RT budget (`cpu.rt_runtime_us`) for the unit's cgroup.

A busy-spinning FIFO thread never yields, so it starves the kernel's per-CPU threads on its core. Use it only when:

- the core is isolated (`isolcpus`, `nohz_full`, `rcu_nocbs`) with one pinned thread on it;
- no NIC interrupt lands on it ([NIC interrupts](#nic-interrupts));
- RT throttling stays on: `kernel.sched_rt_runtime_us` (default 950000 per 1000000) leaves 5% of each second to other threads, so the spinning thread can be held off up to 50 ms a second.

`sysctl -w kernel.sched_rt_runtime_us=-1` removes that stall and the safety net with it: a FIFO thread on a core the kernel needs can then hang the host. Set it only on cores proven isolated, and watch `dmesg` for `rcu_sched detected stalls`. With `spin_mode = "adaptive"` the threads sleep when idle and the risk is smaller, but the same rules apply under load.

## Connectors and the OMS

- A live session is not repeatable; its journal is. A replay needs the same binary and the embedded configuration ([Determinism](../../explanation/determinism.md)).
- The engine consumes L2 books. The `nasdaq_itch` connector keeps its L3 book on the venue thread and emits L2 deltas.
- Bybit covers spot and linear perpetuals (`category = "linear"`, one-way mode only); linear futures and inverse contracts are refused.
- `nasdaq_itch` order entry exists for `fastmm-sim-itch` (`order_entry = "sim_ouch"`).
- Deribit skips its whole open-order reconciliation if any currency's request errors, until the next reconnect.
- The OMS deduplicates executions in a 4096-entry window. A longer replay, as a Nasdaq SoupBinTCP re-login from sequence 1 can produce, would double-book.
- Items not yet confirmed against a live venue are listed on [Venue connectors](../../reference/venues.md#capabilities).
