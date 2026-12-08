// PacketDatagramSource (rx_backend = "af_packet") on a veth pair in a user + network namespace:
// frames injected on one end through a second PacketRing, read on the other.
#include "../xdp/xdp_test_util.hpp"
#include "netns_test_util.hpp"

#include "fastmm/net/packet_datagram_source.hpp"
#include "fastmm/net/reactor.hpp"

#include <doctest/doctest.h>

#include <cerrno>
#include <cstdlib>
#include <string>
#include <vector>

using namespace fastmm;
using namespace fastmm::net;
using namespace fastmm::net::test;

namespace {

bool sh(const std::string& cmd) {
  return std::system((cmd + " >/dev/null 2>&1").c_str()) == 0;
}

struct Got {
  std::string payload;
  std::uint8_t line;
  std::int64_t sw_ts_ns;
};

}  // namespace

TEST_CASE("PacketDatagramSource: open refuses bad configurations") {
  PacketDatagramSource src;
  PacketSourceConfig cfg;
  cfg.interface = "lo";
  CHECK(src.open(cfg) == -EINVAL);
  cfg.subscriptions.push_back({ip("239.9.9.1"), 4000, 0});
  cfg.interface = "no-such-if0";
  CHECK(src.open(cfg) == -ENODEV);
  CHECK(src.error().find("no-such-if0") != std::string::npos);
  cfg.interface = "lo";
  cfg.batch = 0;
  CHECK(src.open(cfg) == -EINVAL);
}

TEST_CASE(
    "PacketDatagramSource veth: lines are delivered and the rest goes to the sink or nowhere") {
  if (!in_multicast_netns()) return;
  REQUIRE(sh("ip link add pkt0 type veth peer name pkt1"));
  REQUIRE(sh("ip addr add 10.78.0.2/24 dev pkt0"));
  REQUIRE(sh("ip link set pkt0 up multicast on"));
  REQUIRE(sh("ip link set pkt1 up multicast on"));

  PacketDatagramSource src;
  PacketSourceConfig cfg;
  cfg.interface = "pkt0";
  cfg.subscriptions.push_back({ip("239.9.9.1"), 4000, 0});  // line 0: multicast
  cfg.subscriptions.push_back({ip("10.78.0.2"), 4001, 0});  // line 1: unicast to the host
  cfg.tcp_ip = ip("10.78.0.9");
  REQUIRE_MESSAGE(src.open(cfg) == 0, src.error());
  CHECK(src.warnings().empty());
  std::vector<std::vector<std::byte>> sunk;
  FrameSink sink;
  sink.ctx = &sunk;
  sink.fn = [](void* p, std::span<const std::byte> f, bool) noexcept {
    static_cast<std::vector<std::vector<std::byte>>*>(p)->emplace_back(f.begin(), f.end());
  };
  sink.ip = cfg.tcp_ip;
  src.set_frame_sink(sink);

  PacketRing out;
  PacketRingConfig oc;
  oc.interface = "pkt1";
  oc.tcp = false;
  std::string err;
  REQUIRE_MESSAGE(out.open(oc, err) == 0, err);
  const auto send = [&](FrameSpec s, bool to_host) {
    std::vector<std::byte> f = build_frame(s);
    if (to_host)
      for (std::size_t k = 0; k < 6; ++k) f[k] = static_cast<std::byte>(src.mac()[k]);
    REQUIRE(out.send_frame(f));
  };
  FrameSpec a;
  a.dst_ip = ip("239.9.9.1");
  a.dst_port = 4000;
  a.payload = "line-a";
  send(a, false);
  FrameSpec b;
  b.dst_ip = ip("10.78.0.2");
  b.dst_port = 4001;
  b.payload = "line-b";
  send(b, true);
  FrameSpec other_port = a;
  other_port.dst_port = 4002;  // the ring keeps it (the group matches); no subscription
  send(other_port, false);
  FrameSpec other_group = a;
  other_group.dst_ip = ip("239.9.9.2");  // the socket filter drops it
  send(other_group, false);
  FrameSpec tcp = b;
  tcp.proto = 6;
  tcp.dst_ip = ip("10.78.0.9");
  send(tcp, true);
  FrameSpec tcp_host = tcp;
  tcp_host.dst_ip = ip("10.78.0.2");  // TCP to another address: filtered
  send(tcp_host, true);
  FrameSpec arp;
  arp.ethertype = 0x0806;
  send(arp, false);
  out.flush();

  std::vector<Got> got;
  const std::int64_t deadline = Reactor::now_ns() + 5'000'000'000;
  while (Reactor::now_ns() < deadline &&
         (got.size() < 2 || sunk.size() < 2 || src.stats().unmatched < 1)) {
    src.poll([&](std::span<const std::byte> p, const RxMeta& m) noexcept {
      got.push_back(
          {std::string(reinterpret_cast<const char*>(p.data()), p.size()), m.line, m.sw_ts_ns});
    });
  }
  REQUIRE(got.size() == 2);
  CHECK(got[0].payload == "line-a");
  CHECK(got[0].line == 0);
  CHECK(got[1].payload == "line-b");
  CHECK(got[1].line == 1);
  CHECK(got[0].sw_ts_ns > 0);
  CHECK(sunk.size() == 2);
  CHECK(src.stats().unmatched == 1);
  CHECK(src.stats().datagrams == 2);
  CHECK(src.stats().to_sink == 2);
  CHECK(src.stats().bad_frames == 0);
  // Nothing else arrives: the other group and the TCP to the host were filtered in the kernel.
  const std::int64_t quiet = Reactor::now_ns() + 50'000'000;
  std::size_t more = 0;
  while (Reactor::now_ns() < quiet)
    more += src.poll([](std::span<const std::byte>, const RxMeta&) noexcept {});
  CHECK(more == 0);
  CHECK(src.stats().unmatched == 1);
  src.refresh_stats();
  CHECK(src.stats().ring_drops == 0);
}
