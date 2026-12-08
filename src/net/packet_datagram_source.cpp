// PacketDatagramSource (see packet_datagram_source.hpp).
#include "fastmm/net/packet_datagram_source.hpp"

#include <arpa/inet.h>
#include <linux/filter.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace fastmm::net {

namespace {

std::string ip_text(std::uint32_t be) {
  char buf[INET_ADDRSTRLEN] = {};
  in_addr a{};
  a.s_addr = be;
  ::inet_ntop(AF_INET, &a, buf, sizeof buf);
  return buf;
}

// A UDP socket whose filter drops everything: the kernel's datagrams end in it unread.
int drop_socket() noexcept {
  const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) return -errno;
  sock_filter drop = BPF_STMT(BPF_RET | BPF_K, 0);
  sock_fprog prog{1, &drop};
  if (::setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof prog) != 0) {
    const int e = -errno;
    ::close(fd);
    return e;
  }
  return fd;
}

int join(unsigned ifindex, std::uint32_t group_be, std::uint32_t source_be) noexcept {
  const int fd = drop_socket();
  if (fd < 0) return fd;
  int r = 0;
  if (source_be == 0) {
    ip_mreqn m{};
    m.imr_multiaddr.s_addr = group_be;
    m.imr_ifindex = static_cast<int>(ifindex);
    r = ::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m);
  } else {
    group_source_req g{};
    g.gsr_interface = ifindex;
    auto* grp = reinterpret_cast<sockaddr_in*>(&g.gsr_group);
    grp->sin_family = AF_INET;
    grp->sin_addr.s_addr = group_be;
    auto* src = reinterpret_cast<sockaddr_in*>(&g.gsr_source);
    src->sin_family = AF_INET;
    src->sin_addr.s_addr = source_be;
    r = ::setsockopt(fd, IPPROTO_IP, MCAST_JOIN_SOURCE_GROUP, &g, sizeof g);
  }
  if (r != 0) {
    const int e = -errno;
    ::close(fd);
    return e;
  }
  return fd;
}

}  // namespace

int PacketDatagramSource::fail(int err, std::string msg) {
  close();
  error_ = std::move(msg);
  return err;
}

int PacketDatagramSource::open(const PacketSourceConfig& cfg) {
  close();
  if (cfg.subscriptions.empty()) return fail(-EINVAL, "af_packet: no subscriptions");
  if (cfg.subscriptions.size() > 256)
    return fail(-EINVAL, "af_packet: more than 256 subscriptions");
  if (cfg.interface.empty()) return fail(-EINVAL, "af_packet: needs an interface name");
  if (cfg.batch == 0 || cfg.batch > 4096) return fail(-EINVAL, "af_packet: batch must be 1..4096");
  const unsigned ifindex = ::if_nametoindex(cfg.interface.c_str());
  if (ifindex == 0) return fail(-ENODEV, "af_packet: no interface " + cfg.interface);
  PacketRingConfig rc;
  rc.interface = cfg.interface;
  rc.rx_frames = cfg.rx_frames;
  rc.tx_frames = cfg.tx_frames;
  rc.tcp = cfg.tcp_ip != 0;
  rc.local_ip = cfg.tcp_ip;
  for (std::size_t i = 0; i < cfg.subscriptions.size(); ++i) {
    const PacketSubscription& s = cfg.subscriptions[i];
    if (s.group == 0 || s.port == 0) return fail(-EINVAL, "af_packet: address or port 0");
    routes_.push_back({s.group, s.port, static_cast<std::uint8_t>(i)});
    if (std::find(rc.udp_dsts.begin(), rc.udp_dsts.end(), s.group) == rc.udp_dsts.end())
      rc.udp_dsts.push_back(s.group);
  }
  std::string err;
  if (const int r = ring_.open(rc, err); r != 0)
    return fail(r, "af_packet " + cfg.interface + ": " + err);
  for (const PacketSubscription& s : cfg.subscriptions) {
    if ((ntohl(s.group) >> 28U) == 0xE) {
      const int fd = join(ifindex, s.group, s.source);
      if (fd < 0)
        return fail(fd,
                    "af_packet " + cfg.interface + ": joining " + ip_text(s.group) + ": " +
                        std::strerror(-fd));
      kernel_fds_.push_back(fd);
      continue;
    }
    // Unicast to a local address: a bound socket keeps the kernel from answering with ICMP.
    const int fd = drop_socket();
    if (fd < 0) return fail(fd, std::string("af_packet: UDP socket: ") + std::strerror(-fd));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(s.port);
    a.sin_addr.s_addr = s.group;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
      warnings_.push_back("af_packet: cannot bind " + ip_text(s.group) + ":" +
                          std::to_string(s.port) + " (" + std::strerror(errno) +
                          "); the kernel answers its datagrams with ICMP port unreachable");
      ::close(fd);
      continue;
    }
    kernel_fds_.push_back(fd);
  }
  batch_ = cfg.batch;
  verify_checksums_ = cfg.verify_udp_checksum;
  return 0;
}

void PacketDatagramSource::close() noexcept {
  ring_.close();
  for (const int fd : kernel_fds_) ::close(fd);
  kernel_fds_.clear();
  routes_.clear();
  warnings_.clear();
  error_.clear();
  stats_ = {};
  sink_ = FrameSink{};
}

}  // namespace fastmm::net
