#pragma once
// AF_PACKET datagram source (rx_backend = "af_packet"): the subscribed UDP datagrams of one
// interface read from a PacketRing (packet_ring.hpp), the mapped TPACKET_V2 ring an AF_PACKET
// socket fills at the device tap. Receiving takes no system call and the frames arrive before the
// kernel's IP and UDP layers have run, so it sits between the kernel backend (recvmmsg on UDP
// sockets) and af_xdp (no kernel copy at all). It needs only CAP_NET_RAW in the interface's
// network namespace: no BPF program, no root, nothing to install.
//
// The kernel still gets every frame. A kernel UDP socket per multicast subscription joins the
// group (the IGMP report and the NIC's multicast filter) and reads nothing; a unicast subscription
// to a local address gets a bound socket with a drop-everything filter, so the kernel does not
// answer the datagrams with ICMP port unreachable.
//
// UserTcp on the same ring (PacketSourceConfig::tcp_ip): ARP and TCP to tcp_ip go to the
// FrameSink, and frame_tx() sends through the ring's TX slots. tcp_ip must not be an address of a
// kernel interface: the kernel sees the same segments and would answer them with RSTs.
//
// Single-threaded: open, poll and the stats calls belong to the poll thread. poll() allocates
// nothing; payload spans are valid only inside the handler call.
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/net/datagram_source.hpp"
#include "fastmm/net/packet_ring.hpp"
#include "fastmm/net/udp_frame.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace fastmm::net {

struct PacketSubscription {
  std::uint32_t group = 0;   // IPv4 multicast group or local unicast address, network byte order
  std::uint16_t port = 0;    // host byte order
  std::uint32_t source = 0;  // network byte order; 0 = any. Joins only: the ring ignores it.
};

struct PacketSourceConfig {
  std::string interface;                          // every subscription arrives on it
  std::vector<PacketSubscription> subscriptions;  // line = index, at most 256
  std::uint32_t rx_frames = 4096;                 // RX ring slots of 2 KiB
  std::uint32_t tx_frames = 128;                  // TX ring slots (UserTcp)
  std::uint32_t batch = 64;                       // frames per poll
  bool verify_udp_checksum = false;
  std::uint32_t tcp_ip = 0;  // network byte order: UserTcp's address (ARP and TCP); 0 = none
};

struct PacketSourceStats {
  std::uint64_t datagrams = 0;   // delivered to the handler
  std::uint64_t bytes = 0;       // payload bytes delivered
  std::uint64_t bad_frames = 0;  // failed the checks of parse_udp_frame
  std::uint64_t unmatched = 0;   // UDP, but no subscription
  std::uint64_t to_sink = 0;     // frames given to the FrameSink
  std::uint64_t ring_drops = 0;  // frames the kernel dropped with the RX ring full (refresh_stats)
};

class PacketDatagramSource {
 public:
  PacketDatagramSource() = default;
  ~PacketDatagramSource() { close(); }
  PacketDatagramSource(const PacketDatagramSource&) = delete;
  PacketDatagramSource& operator=(const PacketDatagramSource&) = delete;
  PacketDatagramSource(PacketDatagramSource&&) = delete;
  PacketDatagramSource& operator=(PacketDatagramSource&&) = delete;

  // Returns 0 or -errno; error() explains.
  int open(const PacketSourceConfig& cfg);
  void close() noexcept;
  [[nodiscard]] const std::string& error() const noexcept { return error_; }
  // Unicast sockets the kernel refused (the datagrams then also draw ICMP port unreachable).
  [[nodiscard]] std::span<const std::string> warnings() const noexcept { return warnings_; }

  // Delivers up to `batch` frames; returns the datagrams delivered plus the frames given to the
  // FrameSink (so a drain loop keeps going while UserTcp traffic arrives).
  template <class H>
  std::size_t poll(H&& handler) noexcept {
    RxMeta meta{};
    bool stamped = false;
    std::size_t delivered = 0;
    std::size_t sunk = 0;
    ring_.poll(
        [&](std::span<const std::byte> frame, bool unverified, std::int64_t rx_ns) noexcept {
          if (!stamped) {
            meta.t0_cycles = rdtscp();
            meta.t0_wall_ns = wall_now().ns;
            stamped = true;
          }
          const UdpFrame f = parse_udp_frame(frame, verify_checksums_ && !unverified);
          if (FASTMM_UNLIKELY(f.status != FrameStatus::Ok)) {
            if ((f.status == FrameStatus::NotUdp || f.status == FrameStatus::NotIpv4) &&
                sink_.fn != nullptr) {
              sink_.fn(sink_.ctx, frame, unverified);
              ++sunk;
            } else {
              ++stats_.bad_frames;
            }
            return;
          }
          const Route* route = nullptr;
          for (const Route& r : routes_) {
            if (r.dst_ip == f.dst_ip && r.dst_port == f.dst_port) {
              route = &r;
              break;
            }
          }
          if (FASTMM_UNLIKELY(route == nullptr)) {
            ++stats_.unmatched;
            return;
          }
          meta.sw_ts_ns = rx_ns;
          meta.src_ip = f.src_ip;
          meta.dst_ip = f.dst_ip;
          meta.dst_port = f.dst_port;
          meta.line = route->line;
          handler(f.payload, static_cast<const RxMeta&>(meta));
          ++delivered;
          stats_.bytes += f.payload.size();
        },
        batch_);
    stats_.datagrams += delivered;
    stats_.to_sink += sunk;
    return delivered + sunk;
  }

  // The packet socket, readable when the RX ring has frames (adaptive mode waits on it).
  [[nodiscard]] int fd() const noexcept { return ring_.fd(); }

  // UserTcp on this ring (PacketSourceConfig::tcp_ip).
  void set_frame_sink(const FrameSink& sink) noexcept { sink_ = sink; }
  [[nodiscard]] FrameTx& frame_tx() noexcept { return ring_; }
  [[nodiscard]] const MacAddr& mac() const noexcept { return ring_.mac(); }
  [[nodiscard]] std::uint32_t mtu() const noexcept { return ring_.mtu(); }

  // Adds PACKET_STATISTICS drops to stats().ring_drops (a system call; not for the hot loop).
  void refresh_stats() noexcept { stats_.ring_drops += ring_.take_drops(); }
  [[nodiscard]] const PacketSourceStats& stats() const noexcept { return stats_; }
  [[nodiscard]] const PacketRingStats& ring_stats() const noexcept { return ring_.stats(); }

 private:
  struct Route {
    std::uint32_t dst_ip;    // network byte order
    std::uint16_t dst_port;  // host byte order
    std::uint8_t line;
  };
  int fail(int err, std::string msg);

  PacketRing ring_;
  std::vector<Route> routes_;
  std::vector<int> kernel_fds_;  // multicast joins and unicast sinks
  std::vector<std::string> warnings_;
  std::string error_;
  PacketSourceStats stats_{};
  FrameSink sink_{};
  std::uint32_t batch_ = 64;
  bool verify_checksums_ = false;
};

static_assert(DatagramSource<PacketDatagramSource>);

}  // namespace fastmm::net
