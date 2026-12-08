// PacketRing (see packet_ring.hpp).
#include "fastmm/net/packet_ring.hpp"

#include <arpa/inet.h>
#include <linux/filter.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

// manylinux's kernel headers predate this one (Linux 4.20).
#ifndef PACKET_IGNORE_OUTGOING
#define PACKET_IGNORE_OUTGOING 23  // NOLINT(cppcoreguidelines-macro-usage): <linux/if_packet.h>
#endif

#include <cerrno>
#include <cstring>
#include <vector>

namespace fastmm::net {

namespace {

constexpr std::uint32_t kBlockSize = 1U << 16;  // 32 frames of 2 KiB per block

int fail(std::string& err, const char* step) {
  const int e = errno;
  err = std::string(step) + ": " + std::strerror(e);
  return -e;
}

constexpr std::size_t kMaxUdpDsts = 64;

// The socket filter, untagged frames:
//   ARP                              -> accept (tcp)
//   IPv4 TCP to local_ip (0: any)    -> accept (tcp)
//   IPv4 UDP to one of udp_dsts      -> accept (all UDP above kMaxUdpDsts)
//   anything else                    -> drop
// Jumps are relative; the program is short enough for 8-bit offsets.
std::vector<sock_filter> build_filter(const PacketRingConfig& cfg) {
  std::vector<sock_filter> p;
  enum Target : std::uint8_t { Accept, Drop, Tcp, Udp };
  struct Fix {
    std::size_t at;
    Target jt;
    Target jf;
  };
  std::vector<Fix> fixes;
  constexpr auto kNext = static_cast<Target>(0xFF);
  const auto jeq = [&](std::uint32_t k, Target jt, Target jf) {
    fixes.push_back({p.size(), jt, jf});
    p.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, k, 0, 0));
  };
  const bool udp = !cfg.udp_dsts.empty();
  const bool udp_any = cfg.udp_dsts.size() > kMaxUdpDsts;
  p.push_back(BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12));  // EtherType
  if (cfg.tcp) jeq(ETHERTYPE_ARP, Accept, kNext);
  jeq(ETHERTYPE_IP, kNext, Drop);
  p.push_back(BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 23));  // IPv4 protocol
  if (cfg.tcp) jeq(IPPROTO_TCP, Tcp, kNext);
  jeq(IPPROTO_UDP, udp ? Udp : Drop, Drop);
  std::size_t tcp_at = p.size();
  if (cfg.tcp) {
    p.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 30));  // IPv4 destination
    if (cfg.local_ip != 0) {
      jeq(ntohl(cfg.local_ip), Accept, Drop);
    } else {
      fixes.push_back({p.size(), Accept, Accept});
      p.push_back(BPF_JUMP(BPF_JMP | BPF_JA, 0, 0, 0));
    }
  }
  const std::size_t udp_at = p.size();
  if (udp) {
    p.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 30));
    if (udp_any) {
      fixes.push_back({p.size(), Accept, Accept});
      p.push_back(BPF_JUMP(BPF_JMP | BPF_JA, 0, 0, 0));
    } else {
      for (std::size_t i = 0; i < cfg.udp_dsts.size(); ++i)
        jeq(ntohl(cfg.udp_dsts[i]), Accept, i + 1 == cfg.udp_dsts.size() ? Drop : kNext);
    }
  }
  const std::size_t accept_at = p.size();
  p.push_back(BPF_STMT(BPF_RET | BPF_K, 0x40000));
  const std::size_t drop_at = p.size();
  p.push_back(BPF_STMT(BPF_RET | BPF_K, 0));
  const auto where = [&](Target t, std::size_t from) -> std::uint8_t {
    std::size_t to = from + 1;
    switch (t) {
      case Accept:
        to = accept_at;
        break;
      case Drop:
        to = drop_at;
        break;
      case Tcp:
        to = tcp_at;
        break;
      case Udp:
        to = udp_at;
        break;
      default:
        break;
    }
    return static_cast<std::uint8_t>(to - from - 1);
  };
  for (const Fix& f : fixes) {
    sock_filter& insn = p[f.at];
    if (BPF_OP(insn.code) == BPF_JA) {
      insn.k = where(f.jt, f.at);
    } else {
      insn.jt = where(f.jt, f.at);
      insn.jf = where(f.jf, f.at);
    }
  }
  return p;
}

}  // namespace

int PacketRing::open(const PacketRingConfig& cfg, std::string& err) {
  close();
  const unsigned ifindex = ::if_nametoindex(cfg.interface.c_str());
  if (ifindex == 0) return fail(err, ("interface " + cfg.interface).c_str());
  // Protocol 0: nothing is received before bind(), so no frame skips the filter.
  const int fd = ::socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) return fail(err, "socket(AF_PACKET) (needs CAP_NET_RAW)");
  fd_ = fd;
  const int version = TPACKET_V2;
  if (::setsockopt(fd, SOL_PACKET, PACKET_VERSION, &version, sizeof version) != 0) {
    const int r = fail(err, "PACKET_VERSION");
    close();
    return r;
  }
  std::vector<sock_filter> prog = build_filter(cfg);
  sock_fprog fprog{static_cast<unsigned short>(prog.size()), prog.data()};
  if (::setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &fprog, sizeof fprog) != 0) {
    const int r = fail(err, "SO_ATTACH_FILTER");
    close();
    return r;
  }
  const std::uint32_t per_block = kBlockSize / kFrameSize;
  const std::uint32_t rx_blocks = (cfg.rx_frames + per_block - 1) / per_block;
  const std::uint32_t tx_blocks = (cfg.tx_frames + per_block - 1) / per_block;
  tpacket_req rx{kBlockSize, rx_blocks, kFrameSize, rx_blocks * per_block};
  tpacket_req tx{kBlockSize, tx_blocks, kFrameSize, tx_blocks * per_block};
  if (::setsockopt(fd, SOL_PACKET, PACKET_RX_RING, &rx, sizeof rx) != 0) {
    const int r = fail(err, "PACKET_RX_RING");
    close();
    return r;
  }
  if (::setsockopt(fd, SOL_PACKET, PACKET_TX_RING, &tx, sizeof tx) != 0) {
    const int r = fail(err, "PACKET_TX_RING");
    close();
    return r;
  }
  if (cfg.qdisc_bypass) {
    const int one = 1;
    static_cast<void>(::setsockopt(fd, SOL_PACKET, PACKET_QDISC_BYPASS, &one, sizeof one));
  }
  {
    const int one = 1;
    static_cast<void>(::setsockopt(fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one, sizeof one));
  }
  map_len_ = static_cast<std::size_t>(rx_blocks + tx_blocks) * kBlockSize;
  void* m = ::mmap(nullptr, map_len_, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0);
  if (m == MAP_FAILED) {
    map_len_ = 0;
    const int r = fail(err, "mmap");
    close();
    return r;
  }
  map_ = static_cast<std::byte*>(m);
  rx_ = map_;
  tx_ = map_ + static_cast<std::size_t>(rx_blocks) * kBlockSize;
  rx_count_ = rx_blocks * per_block;
  tx_count_ = tx_blocks * per_block;
  rx_idx_ = 0;
  tx_idx_ = 0;
  tx_pending_ = 0;
  sockaddr_ll sll{};
  sll.sll_family = AF_PACKET;
  sll.sll_protocol = htons(ETH_P_ALL);
  sll.sll_ifindex = static_cast<int>(ifindex);
  if (::bind(fd, reinterpret_cast<const sockaddr*>(&sll), sizeof sll) != 0) {
    const int r = fail(err, "bind");
    close();
    return r;
  }
  ifreq ifr{};
  std::strncpy(ifr.ifr_name, cfg.interface.c_str(), IFNAMSIZ - 1);
  if (::ioctl(fd, SIOCGIFHWADDR, &ifr) != 0) {
    const int r = fail(err, "SIOCGIFHWADDR");
    close();
    return r;
  }
  std::memcpy(mac_.data(), ifr.ifr_hwaddr.sa_data, 6);
  if (::ioctl(fd, SIOCGIFMTU, &ifr) == 0 && ifr.ifr_mtu > 0) {
    mtu_ = static_cast<std::uint32_t>(ifr.ifr_mtu);
  }
  ifindex_ = ifindex;
  return 0;
}

void PacketRing::close() noexcept {
  if (map_ != nullptr) ::munmap(map_, map_len_);
  map_ = nullptr;
  map_len_ = 0;
  rx_ = nullptr;
  tx_ = nullptr;
  rx_count_ = 0;
  tx_count_ = 0;
  if (fd_ >= 0) ::close(fd_);
  fd_ = -1;
}

bool PacketRing::send_frame(std::span<const std::byte> frame) noexcept {
  constexpr std::size_t kData =
      (sizeof(tpacket2_hdr) + TPACKET_ALIGNMENT - 1) & ~std::size_t{TPACKET_ALIGNMENT - 1};
  if (tx_ == nullptr || frame.size() > kFrameSize - kData) return false;
  auto* hdr = reinterpret_cast<tpacket2_hdr*>(tx_ + static_cast<std::size_t>(tx_idx_) * kFrameSize);
  std::atomic_ref<std::uint32_t> status(hdr->tp_status);
  const std::uint32_t st = status.load(std::memory_order_acquire);
  if (st != TP_STATUS_AVAILABLE && st != TP_STATUS_WRONG_FORMAT) {
    ++stats_.tx_ring_full;
    return false;
  }
  std::memcpy(reinterpret_cast<std::byte*>(hdr) + kData, frame.data(), frame.size());
  hdr->tp_len = static_cast<std::uint32_t>(frame.size());
  status.store(TP_STATUS_SEND_REQUEST, std::memory_order_release);
  tx_idx_ = tx_idx_ + 1 == tx_count_ ? 0 : tx_idx_ + 1;
  ++tx_pending_;
  return true;
}

void PacketRing::flush() noexcept {
  if (tx_pending_ == 0) return;
  stats_.tx_frames += tx_pending_;
  tx_pending_ = 0;
  if (::sendto(fd_, nullptr, 0, MSG_DONTWAIT, nullptr, 0) < 0 && errno != EAGAIN) {
    ++stats_.tx_errors;
    stats_.last_error = errno;
  }
}

std::uint64_t PacketRing::take_drops() noexcept {
  if (fd_ < 0) return 0;
  tpacket_stats st{};
  socklen_t len = sizeof st;
  if (::getsockopt(fd_, SOL_PACKET, PACKET_STATISTICS, &st, &len) != 0) return 0;
  return st.tp_drops;
}

}  // namespace fastmm::net
