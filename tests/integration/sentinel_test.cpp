// The sentinel (live/sentinel.hpp): the lease's state machine, the datagrams, a session's client
// against a sentinel over loopback, and whole fastmm-live and fastmm-sentinel processes against the
// in-process simulator: a session that dies has its orders cancelled by the sentinel within the
// lease and the grace; a session that loses its sentinel cancels them itself and quotes again when
// the sentinel is back; a session that stops cleanly releases its lease and nothing is swept.
#include "fastmm/live/sentinel.hpp"

#include "process_util.hpp"

#include "fastmm/core/strong_id.hpp"
#include "fastmm/core/time.hpp"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace fastmm;
using namespace fastmm::live;
using namespace fastmm::integration;

namespace {

constexpr std::int64_t kMs = 1'000'000;

LeaseMsg renew(std::uint64_t holder, std::uint64_t seq, std::uint32_t lease_ms = 1000) {
  LeaseMsg m;
  m.op = LeaseOp::Renew;
  m.holder = holder;
  m.seq = seq;
  m.lease_ms = lease_ms;
  m.name = "mm";
  return m;
}

LeaseMsg release(std::uint64_t holder, std::uint64_t seq) {
  LeaseMsg m = renew(holder, seq);
  m.op = LeaseOp::Release;
  return m;
}

LeaseTiming timing(std::int64_t grace_ms, std::int64_t repeat_ms, std::int64_t repeat_for_ms) {
  LeaseTiming t;
  t.grace_ns = grace_ms * kMs;
  t.repeat_ns = repeat_ms * kMs;
  t.repeat_for_ns = repeat_for_ms * kMs;
  return t;
}

// A UDP port nobody holds at the moment.
std::uint16_t free_udp_port() {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  REQUIRE(fd >= 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
  socklen_t len = sizeof a;
  REQUIRE(::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) == 0);
  ::close(fd);
  return ntohs(a.sin_port);
}

// A SentinelServer on a thread of its own, counting its sweeps and when each started.
struct LoopbackSentinel {
  std::atomic<int> sweeps{0};
  std::atomic<std::int64_t> first_sweep{0};
  std::atomic<int> sweep_ms{0};  // how long each sweep takes
  std::unique_ptr<SentinelServer> server;
  std::atomic<bool> stop{false};
  std::thread thread;

  LoopbackSentinel(LeaseTiming t, const std::string& key, const std::string& address) {
    SentinelGuard g;
    g.name = "mm";
    g.key = key;
    g.sweep = [this] {
      std::int64_t zero = 0;
      first_sweep.compare_exchange_strong(zero, steady_now().ns);
      std::this_thread::sleep_for(std::chrono::milliseconds(sweep_ms.load()));
      sweeps.fetch_add(1);
      return true;
    };
    std::vector<SentinelGuard> guards;
    guards.push_back(std::move(g));
    server = std::make_unique<SentinelServer>(t, std::move(guards));
    const auto r = server->bind(address);
    REQUIRE_MESSAGE(r.has_value(), (r ? std::string() : r.error()));
    thread = std::thread([this] { server->run(stop); });
  }
  ~LoopbackSentinel() { halt(); }
  LoopbackSentinel(const LoopbackSentinel&) = delete;
  LoopbackSentinel& operator=(const LoopbackSentinel&) = delete;
  void halt() {
    stop.store(true);
    if (thread.joinable()) thread.join();
  }
  [[nodiscard]] std::string address() const {
    return "127.0.0.1:" + std::to_string(server->port());
  }
};

std::unique_ptr<SentinelClient> client(const std::string& address,
                                       std::uint32_t lease_ms,
                                       const std::string& key = {}) {
  SentinelClientConfig c;
  c.address = address;
  c.lease_ms = lease_ms;
  c.name = "mm";
  c.key = key;
  auto r = SentinelClient::open(std::move(c));
  REQUIRE_MESSAGE(r.has_value(), (r ? std::string() : r.error()));
  return std::move(*r);
}

}  // namespace

TEST_CASE("sentinel: a lease is granted, expires after the grace and is swept, then repeats") {
  LeaseBook b("mm", timing(500, 1000, 3000));
  CHECK(b.state() == LeaseBook::State::Idle);
  CHECK_FALSE(b.tick(0));  // nothing held, nothing to sweep
  CHECK(b.on_renew(renew(7, 1), 0) == LeaseOp::Grant);
  CHECK(b.state() == LeaseBook::State::Held);
  CHECK(b.next_deadline() == 1500 * kMs);  // lease + grace
  CHECK_FALSE(b.tick(1499 * kMs));
  CHECK(b.on_renew(renew(7, 2), 1000 * kMs) == LeaseOp::Grant);
  CHECK_FALSE(b.tick(2499 * kMs));
  CHECK(b.tick(2500 * kMs));  // expired: the first sweep at once
  CHECK(b.state() == LeaseBook::State::Expired);
  CHECK(b.expiries() == 1);
  CHECK_FALSE(b.tick(2600 * kMs));  // one at a time
  b.sweep_done(2700 * kMs);
  CHECK_FALSE(b.tick(3499 * kMs));
  CHECK(b.tick(3500 * kMs));  // repeat_ms after the start of the last
  b.sweep_done(3600 * kMs);
  CHECK(b.tick(4500 * kMs));
  b.sweep_done(4600 * kMs);
  CHECK_FALSE(b.tick(5500 * kMs));  // repeat_for_ms after the expiry: done
  CHECK(b.sweeps() == 3);
  CHECK(b.next_deadline() == std::numeric_limits<std::int64_t>::max());
  // A renewal after all that holds it again.
  CHECK(b.on_renew(renew(7, 3), 9000 * kMs) == LeaseOp::Grant);
  CHECK(b.state() == LeaseBook::State::Held);
}

TEST_CASE("sentinel: a renewal during a sweep is pending until the sweep is over") {
  LeaseBook b("mm", timing(0, 1000, 0));
  REQUIRE(b.on_renew(renew(7, 1, 100), 0) == LeaseOp::Grant);
  REQUIRE(b.tick(100 * kMs));
  CHECK(b.on_renew(renew(7, 2, 100), 150 * kMs) == LeaseOp::Pending);
  CHECK(b.on_renew(renew(7, 3, 100), 170 * kMs) == LeaseOp::Pending);
  CHECK_FALSE(b.tick(200 * kMs));
  b.sweep_done(210 * kMs);
  CHECK(b.state() == LeaseBook::State::Held);  // no further sweep: renewed since
  CHECK_FALSE(b.tick(260 * kMs));
  CHECK(b.on_renew(renew(7, 4, 100), 260 * kMs) == LeaseOp::Grant);

  // Renewed during a sweep and lapsed again before it ended: a new expiry, swept again.
  LeaseBook c("mm", timing(0, 1000, 0));
  REQUIRE(c.on_renew(renew(7, 1, 100), 0) == LeaseOp::Grant);
  REQUIRE(c.tick(100 * kMs));
  CHECK(c.on_renew(renew(7, 2, 100), 110 * kMs) == LeaseOp::Pending);
  c.sweep_done(400 * kMs);
  CHECK(c.state() == LeaseBook::State::Expired);
  CHECK(c.expiries() == 2);
  CHECK(c.tick(400 * kMs));
}

TEST_CASE("sentinel: replays, other holders' releases and odd leases are dropped") {
  LeaseBook b("mm", timing(500, 1000, 0));
  REQUIRE(b.on_renew(renew(7, 5), 0) == LeaseOp::Grant);
  CHECK_FALSE(b.on_renew(renew(7, 5), 10 * kMs).has_value());  // the same sequence again
  CHECK_FALSE(b.on_renew(renew(7, 4), 10 * kMs).has_value());
  CHECK_FALSE(b.on_renew(renew(7, 6, 10), 10 * kMs).has_value());       // under kMinLeaseMs
  CHECK_FALSE(b.on_renew(renew(7, 6, 100'000), 10 * kMs).has_value());  // over kMaxLeaseMs
  CHECK_FALSE(b.on_release(release(8, 99)).has_value());                // not the holder
  CHECK(b.state() == LeaseBook::State::Held);
  // A new process (a successor) renews the same name.
  CHECK(b.on_renew(renew(8, 1), 20 * kMs) == LeaseOp::Grant);
  CHECK(b.holder() == 8);
  CHECK_FALSE(b.on_release(release(7, 7)).has_value());  // the predecessor cannot end it
  CHECK(b.on_release(release(8, 2)) == LeaseOp::Released);
  CHECK(b.state() == LeaseBook::State::Idle);
  CHECK_FALSE(b.tick(60'000 * kMs));  // released: nothing is swept, however long
  CHECK(b.sweeps() == 0);
}

TEST_CASE("sentinel: datagrams round-trip and a wrong key is refused") {
  LeaseMsg m = renew(0x0123456789abcdefULL, 42, 750);
  m.wall_ns = -5;
  m.name = std::string(80, 'n');  // cut to 63
  LeasePacket p;
  encode_lease(m, "k1", p);
  LeaseMsg out;
  REQUIRE(decode_lease(p, "k1", out) == LeaseDecode::Ok);
  CHECK(out.op == LeaseOp::Renew);
  CHECK(out.holder == m.holder);
  CHECK(out.seq == 42);
  CHECK(out.lease_ms == 750);
  CHECK(out.wall_ns == -5);
  CHECK(out.name == std::string(63, 'n'));
  CHECK(decode_lease(p, "k2", out) == LeaseDecode::Mac);
  CHECK(decode_lease(p, "", out) == LeaseDecode::Mac);
  LeasePacket plain;
  encode_lease(m, "", plain);
  CHECK(decode_lease(plain, "", out) == LeaseDecode::Ok);
  CHECK(decode_lease(plain, "k1", out) == LeaseDecode::Mac);
  CHECK(decode_lease(std::span<const std::uint8_t>(p.data(), p.size() - 1), "k1", out) ==
        LeaseDecode::Size);
  p[0] = 'X';
  CHECK(decode_lease(p, "k1", out) == LeaseDecode::Magic);
  CHECK_FALSE(resolve_lease_address("nohostport", false).has_value());
  CHECK(resolve_lease_address("127.0.0.1:7400", false).has_value());
  CHECK(resolve_lease_address("[::1]:7400", false).has_value());
}

TEST_CASE("sentinel: over loopback the session's lease ends at least the grace before the sweep") {
  // The sentinel goes silent: the session's lease runs out within the lease of the last grant.
  {
    LoopbackSentinel s(timing(300, 1000, 0), "secret", "127.0.0.1:0");
    auto c = client(s.address(), 200, "secret");
    c->start();
    REQUIRE(wait_until([&] { return c->held(steady_now().ns); }, 5000));
    CHECK(s.server->state("mm") == LeaseBook::State::Held);
    // Renewed every quarter of the lease: held for as long as the sentinel answers.
    for (int i = 0; i < 10; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      CHECK(c->held(steady_now().ns));
    }
    CHECK(c->counters().granted >= 8);
    s.halt();
    const std::int64_t halted = steady_now().ns;
    REQUIRE(wait_until([&] { return !c->held(steady_now().ns); }, 2000));
    CHECK(steady_now().ns - halted <= 260 * kMs);
    c->stop(false);
  }
  // The session goes silent (it died): the sweep starts no sooner than the grace after the end of
  // the session's own lease, and not much later.
  LoopbackSentinel t(timing(300, 1000, 0), "secret", "127.0.0.1:0");
  auto d = client(t.address(), 200, "secret");
  d->start();
  REQUIRE(wait_until([&] { return d->held(steady_now().ns); }, 5000));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  const std::int64_t until = d->until();
  d->stop(false);  // no release
  REQUIRE(wait_until([&] { return t.sweeps.load() >= 1; }, 3000));
  CHECK(t.first_sweep.load() - until >= 300 * kMs);
  CHECK(t.first_sweep.load() - until <= 300 * kMs + 200 * kMs);
}

TEST_CASE("sentinel: a released lease is not swept, and a wrong key is never granted") {
  LoopbackSentinel s(timing(100, 1000, 0), "", "127.0.0.1:0");
  auto c = client(s.address(), 100);
  c->start();
  REQUIRE(wait_until([&] { return c->held(steady_now().ns); }, 5000));
  CHECK(c->stop(/*release=*/true));
  CHECK(s.server->state("mm") == LeaseBook::State::Idle);
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  CHECK(s.sweeps.load() == 0);

  LoopbackSentinel k(timing(100, 1000, 0), "right", "127.0.0.1:0");
  auto w = client(k.address(), 100, "wrong");
  w->start();
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  CHECK_FALSE(w->held(steady_now().ns));
  CHECK(w->counters().granted == 0);
  CHECK(k.server->counters().dropped > 0);
  CHECK(k.server->state("mm") == LeaseBook::State::Idle);
  w->stop(false);
}

TEST_CASE("sentinel: a session back during a sweep is granted only after it") {
  LoopbackSentinel s(timing(50, 1000, 0), "", "127.0.0.1:0");
  s.sweep_ms.store(600);
  auto c = client(s.address(), 100);
  c->start();
  REQUIRE(wait_until([&] { return c->held(steady_now().ns); }, 5000));
  c->stop(false);
  REQUIRE(wait_until([&] { return s.first_sweep.load() != 0; }, 3000));
  // Back while the sweep runs: pending, then granted once it is over.
  auto again = client(s.address(), 100);
  again->start();
  REQUIRE(wait_until([&] { return again->counters().pending > 0; }, 2000));
  CHECK_FALSE(again->held(steady_now().ns));
  REQUIRE(wait_until([&] { return again->held(steady_now().ns); }, 3000));
  CHECK(steady_now().ns - s.first_sweep.load() >= 550 * kMs);
  CHECK(s.sweeps.load() == 1);
  again->stop(true);
}

#if defined(FASTMM_LIVE_EXE) && defined(FASTMM_SENTINEL_EXE)

namespace {

// write_config's session with a sentinel at `port` and a short lease.
SessionFiles sentinel_config(const ServerFixture& fx, const std::string& stem, std::uint16_t port) {
  SessionFiles f = write_config(fx, stem, "exit", "1000");
  std::string text = fastmm::test::read_file(f.config);
  const std::string section = "[engine]\n";
  text.replace(
      text.find(section),
      section.size(),
      section + "sentinel = \"127.0.0.1:" + std::to_string(port) + "\"\nsentinel_lease_ms = 400\n");
  std::ofstream(f.config, std::ios::trunc) << text;
  remove_all_of({f.epoch, f.kill, f.journal_dir, f.config + ".log", f.config + ".sentinel.log"});
  return f;
}

pid_t start_sentinel(const SessionFiles& f, std::uint16_t port, const std::string& log) {
  return spawn_process(FASTMM_SENTINEL_EXE,
                       {"--config",
                        f.config,
                        "--listen",
                        "127.0.0.1:" + std::to_string(port),
                        "--grace-ms",
                        "300",
                        "--repeat-ms",
                        "500",
                        "--repeat-for-s",
                        "3",
                        "--log",
                        log});
}

std::uint64_t open_orders(const ServerFixture& fx) {
  return fx.server.stats().open_orders;
}

}  // namespace

TEST_CASE("sentinel: a killed session's orders are cancelled by the sentinel on its own") {
  ServerFixture fx;
  const std::uint16_t port = free_udp_port();
  const SessionFiles f = sentinel_config(fx, "sentinel-kill", port);
  const std::string slog = f.config + ".sentinel.log";
  const pid_t sentinel = start_sentinel(f, port, slog);
  const pid_t live = spawn_live(f, 120);
  REQUIRE_MESSAGE(wait_until([&] { return open_orders(fx) > 0; }, 60000),
                  "the session never quoted: " << fastmm::test::read_file(f.config + ".log")
                                               << fastmm::test::read_file(slog));
  const std::uint64_t cancel_alls = fx.server.stats().cancel_all_requests;
  // The host dies: no kill switch, no cancel, no release.
  REQUIRE(::kill(live, SIGKILL) == 0);
  CHECK(reap(live) == -1);
  const auto killed = std::chrono::steady_clock::now();
  // The sweep: the sentinel's own cancel-all, lease 400 ms + grace 300 ms after the last renewal.
  REQUIRE_MESSAGE(
      wait_until([&] { return fx.server.stats().cancel_all_requests > cancel_alls; }, 5000),
      "no sweep: " << fastmm::test::read_file(slog));
  const auto took = std::chrono::steady_clock::now() - killed;
  CHECK(took >= std::chrono::milliseconds(550));
  CHECK(took < std::chrono::milliseconds(2500));
  CHECK(wait_until([&] { return open_orders(fx) == 0; }, 2000));
  REQUIRE(::kill(sentinel, SIGTERM) == 0);
  CHECK(reap(sentinel) == 0);
  CHECK(fastmm::test::read_file(slog).find("lease expired") != std::string::npos);
}

TEST_CASE("sentinel: without its sentinel a session does not quote, and stops when it goes") {
  ServerFixture fx;
  const std::uint16_t port = free_udp_port();
  const SessionFiles f = sentinel_config(fx, "sentinel-lost", port);
  const std::string slog = f.config + ".sentinel.log";
  const pid_t live = spawn_live(f, 120);
  // No sentinel: market data flows, no order goes out.
  std::this_thread::sleep_for(std::chrono::seconds(4));
  CHECK(fx.server.stats().orders_accepted == 0);
  pid_t sentinel = start_sentinel(f, port, slog);
  REQUIRE_MESSAGE(wait_until([&] { return open_orders(fx) > 0; }, 30000),
                  "the session never quoted: " << fastmm::test::read_file(f.config + ".log"));
  // The sentinel goes away: the session pulls its own quotes and keeps running. Its open orders
  // count once the engine has seen the lease lost; before, a requote can leave none for a moment.
  const auto lost_count = [&] {
    const std::string text = fastmm::test::read_file(f.config + ".log");
    std::size_t n = 0;
    for (std::size_t at = text.find("sentinel lease lost"); at != std::string::npos;
         at = text.find("sentinel lease lost", at + 1))
      ++n;
    return n;
  };
  const std::size_t lost_before = lost_count();
  REQUIRE(::kill(sentinel, SIGKILL) == 0);
  CHECK(reap(sentinel) == -1);
  const std::uint64_t cancel_alls = fx.server.stats().cancel_all_requests;
  REQUIRE_MESSAGE(
      wait_until([&] { return lost_count() > lost_before; }, 5000),
      "the session never lost its lease: " << fastmm::test::read_file(f.config + ".log"));
  REQUIRE_MESSAGE(wait_until([&] { return open_orders(fx) == 0; }, 5000),
                  "the session kept its orders: " << fastmm::test::read_file(f.config + ".log"));
  CHECK(fx.server.stats().cancel_all_requests == cancel_alls);  // its own cancels, not a sweep
  CHECK(::waitpid(live, nullptr, WNOHANG) == 0);
  const std::uint64_t accepted = fx.server.stats().orders_accepted;
  std::this_thread::sleep_for(std::chrono::seconds(1));
  CHECK(fx.server.stats().orders_accepted == accepted);
  // Back: the session quotes again.
  sentinel = start_sentinel(f, port, slog);
  REQUIRE_MESSAGE(
      wait_until([&] { return open_orders(fx) > 0; }, 30000),
      "the session did not quote again: " << fastmm::test::read_file(f.config + ".log"));
  // A clean stop releases the lease: nothing to sweep afterwards.
  const std::uint64_t before_stop = fx.server.stats().cancel_all_requests;
  REQUIRE(::kill(live, SIGTERM) == 0);
  CHECK(reap(live) == 0);
  const std::uint64_t after_stop = fx.server.stats().cancel_all_requests;
  CHECK(after_stop > before_stop);  // the session's own cancel_all on the way out
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  CHECK(fx.server.stats().cancel_all_requests == after_stop);
  REQUIRE(::kill(sentinel, SIGTERM) == 0);
  CHECK(reap(sentinel) == 0);
  const std::string sl = fastmm::test::read_file(slog);
  CHECK(sl.find("released") != std::string::npos);
  CHECK(fastmm::test::read_file(f.config + ".log").find("lease released") != std::string::npos);
}

#endif
