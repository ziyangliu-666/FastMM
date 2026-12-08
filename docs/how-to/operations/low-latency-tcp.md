# Low-latency TCP

Order entry runs on the kernel TCP stack by default: the OUCH connection of `nasdaq_itch` and the WebSocket and REST connections of the crypto venues. Every one of them sets `TCP_NODELAY`, and `nasdaq_itch` writes all the orders of one drain of the order ring with a single `write`. Three steps make that path faster without changing FastMM: no interrupt coalescing on the NIC, busy polling in the kernel, and a kernel-bypass stack loaded with `LD_PRELOAD`. The fourth, for `nasdaq_itch`, takes the kernel out of both directions: the feed read from a ring, OUCH sent from a TCP that FastMM runs itself, and one thread doing all of it.

## 1. Receive interrupts

The TCP connections read what the NIC's receive interrupt delivered to their sockets. A NIC that coalesces interrupts (`ethtool -c eth1`: `Adaptive RX: on`, or a non-zero `rx-usecs`) holds each packet back for up to that long first. Turn it off on the trading interface:

```bash
sudo ethtool -C eth1 adaptive-rx off rx-usecs 0
```

The [NIC interrupts](running-in-production.md#nic-interrupts) section has what it changes and the warning `log_irq_affinity` prints while it is on. Pin the network thread and steer the NIC's interrupts as described there.

## 2. Busy polling

Busy polling makes a thread that waits for a socket poll the NIC queue itself instead of waiting for its interrupt:

```bash
sudo sysctl -w net.core.busy_read=50     # µs; the SO_BUSY_POLL default of every socket
sudo sysctl -w net.core.busy_poll=50     # µs; epoll_wait and poll
echo 2      | sudo tee /sys/class/net/eth1/napi_defer_hard_irqs
echo 200000 | sudo tee /sys/class/net/eth1/gro_flush_timeout     # ns
```

It runs where a thread would wait: an adaptive network thread blocked in `epoll_wait` while idle. A network thread that polls (`spin_mode = "busy"`, or `net_spin_dedicated`) calls `epoll_wait` with a zero timeout, which returns without polling the queue, and reads a socket only once it is readable, so for it the interrupt setting above is what counts. The TCP connections do not set `SO_BUSY_POLL` themselves, so `net.core.busy_read` is what applies to them.

## 3. Kernel bypass: OpenOnload or XLIO

Both stacks intercept the socket calls through `LD_PRELOAD` and run TCP and UDP in user space on their own NICs. FastMM needs no rebuild.

| Stack | NICs | Start |
|---|---|---|
| [OpenOnload](https://github.com/Xilinx-CNS/onload) | AMD Solarflare | `onload --profile=latency fastmm-live --config live.toml` |
| [NVIDIA XLIO](https://docs.nvidia.com/networking/category/xlio) | NVIDIA ConnectX, BlueField | `LD_PRELOAD=libxlio.so fastmm-live --config live.toml` |

- Keep `[engine] net_backend = "epoll"` (the default). Both stacks intercept `epoll_wait`, `read` and `write`; `io_uring` goes around them.
- Keep `rx_backend = "kernel"` on the accelerated NIC: the stack then takes the multicast feed's UDP sockets too. `af_xdp` and `dpdk` own the NIC queues themselves.
- Run with `spin_mode = "busy"` and the network thread on an isolated core; the stacks poll from the calling thread.
- Check that the stack is in use: `onload_stackdump` lists the process's stacks; XLIO prints its banner on start.

`bench_order_tcp` measures the kernel path over a veth pair.

## 4. Run to completion

`nasdaq_itch` can send OUCH over its own TCP (`order_transport = "user_tcp"`, `net::UserTcp`): it builds the segments in user space and writes them as Ethernet frames to the device the feed is read from. With `[engine] threading = "single"` the engine thread then polls the feed, runs the strategy and writes the order's frame, with no ring between threads and no system call on the way:

```toml
[engine]
threading = "single"
spin_mode = "busy"

[venues.itch]
kind = "nasdaq_itch"
rx_backend = "af_packet"       # or af_xdp, dpdk
interface = "eth1"
order_entry = "sim_ouch"
ouch_url = "10.0.0.6:18002"
order_transport = "user_tcp"
user_tcp_ip = "10.0.0.9"       # an unused address on eth1's subnet
# user_tcp_gateway = "10.0.0.1"   when the OUCH server is not on-link
```

| `rx_backend` | Needs | Frames in and out |
|---|---|---|
| `af_packet` | `CAP_NET_RAW`, any interface | a mapped `AF_PACKET` ring at the device tap; the kernel sees the frames too, so `user_tcp_ip` must not be one of its addresses (it would answer the server with a reset) |
| `af_xdp` | the capabilities of [AF_XDP](multicast-feeds.md#af_xdp) | the XDP socket's rings; the program also redirects the connection's TCP, so the host's own address works with a fixed `user_tcp_port` |
| `dpdk` | a `-DFASTMM_WITH_DPDK=ON` build | the DPDK port; the kernel's traffic through the exception tap |

The connection answers ARP for `user_tcp_ip` and finds the server's MAC address by ARP or, on `af_packet`, from the kernel's neighbour table. It is a client subset of RFC 9293: retransmission with RFC 6298 timers, fast retransmit and Reno congestion control, no window scaling, SACK, IP fragments, VLAN tags or IPv6 (`include/fastmm/net/user_tcp.hpp`). The defaults stay as they were: `rx_backend = "kernel"` and `order_transport = "kernel"`.

Measured over the veth of `scripts/bench-e2e.sh` on one machine: [Benchmarks](../../explanation/benchmarks.md#run-to-completion). AF_XDP in native or zero-copy mode and DPDK need a real NIC to show what they save; on a veth both fall back to copies.

