#include "fastmm/live/sentinel.hpp"

#include "fastmm/core/log.hpp"
#include "fastmm/core/thread_utils.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/net/crypto.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <random>

namespace fastmm::live {

namespace {

constexpr std::array<char, 4> kMagic{'F', 'M', 'L', 'S'};
constexpr std::size_t kNameOffset = 40;
constexpr std::size_t kMacOffset = kNameOffset + kLeaseNameLen;
static_assert(kMacOffset + kLeaseMacLen == kLeasePacketSize);

template <class T>
void put(LeasePacket& p, std::size_t at, T v) noexcept {
  for (std::size_t i = 0; i < sizeof(T); ++i)
    p[at + i] = static_cast<std::uint8_t>(static_cast<std::uint64_t>(v) >> (8 * i));
}
template <class T>
T get(std::span<const std::uint8_t> p, std::size_t at) noexcept {
  std::uint64_t v = 0;
  for (std::size_t i = 0; i < sizeof(T); ++i) v |= std::uint64_t{p[at + i]} << (8 * i);
  return static_cast<T>(v);
}

void mac_of(std::span<const std::uint8_t> p,
            std::string_view key,
            std::span<std::uint8_t, kLeaseMacLen> out) noexcept {
  const std::string_view body(reinterpret_cast<const char*>(p.data()), kMacOffset);
  if (!net::hmac_sha256(key, body, out)) std::fill(out.begin(), out.end(), std::uint8_t{0});
}

bool valid_op(std::uint8_t op) noexcept {
  return op >= 1 && op <= 5;
}

std::int64_t ms_to_ns(std::int64_t ms) noexcept {
  return ms * 1'000'000;
}

}  // namespace

std::string_view to_string(LeaseOp op) noexcept {
  switch (op) {
    case LeaseOp::Renew:
      return "Renew";
    case LeaseOp::Release:
      return "Release";
    case LeaseOp::Grant:
      return "Grant";
    case LeaseOp::Pending:
      return "Pending";
    case LeaseOp::Released:
      return "Released";
  }
  return "?";
}

std::string_view to_string(LeaseDecode d) noexcept {
  switch (d) {
    case LeaseDecode::Ok:
      return "ok";
    case LeaseDecode::Size:
      return "wrong size";
    case LeaseDecode::Magic:
      return "not a lease datagram";
    case LeaseDecode::Version:
      return "unknown version";
    case LeaseDecode::Op:
      return "unknown operation";
    case LeaseDecode::Mac:
      return "bad MAC (a different sentinel_key, or none on one side)";
  }
  return "?";
}

void encode_lease(const LeaseMsg& m, std::string_view key, LeasePacket& out) noexcept {
  out.fill(0);
  std::memcpy(out.data(), kMagic.data(), kMagic.size());
  out[4] = kLeaseVersion;
  out[5] = static_cast<std::uint8_t>(m.op);
  put<std::uint32_t>(out, 8, m.lease_ms);
  put<std::uint64_t>(out, 16, m.holder);
  put<std::uint64_t>(out, 24, m.seq);
  put<std::int64_t>(out, 32, m.wall_ns);
  const std::size_t n = std::min(m.name.size(), kLeaseNameLen - 1);
  std::memcpy(out.data() + kNameOffset, m.name.data(), n);
  if (!key.empty())
    mac_of(out, key, std::span<std::uint8_t, kLeaseMacLen>(out.data() + kMacOffset, kLeaseMacLen));
}

LeaseDecode decode_lease(std::span<const std::uint8_t> in, std::string_view key, LeaseMsg& out) {
  if (in.size() != kLeasePacketSize) return LeaseDecode::Size;
  if (std::memcmp(in.data(), kMagic.data(), kMagic.size()) != 0) return LeaseDecode::Magic;
  if (in[4] != kLeaseVersion) return LeaseDecode::Version;
  if (!valid_op(in[5])) return LeaseDecode::Op;
  std::array<std::uint8_t, kLeaseMacLen> mac{};
  if (!key.empty()) mac_of(in, key, mac);
  // Constant time, whatever the key: a missing key compares against zeros.
  std::uint8_t diff = 0;
  for (std::size_t i = 0; i < kLeaseMacLen; ++i)
    diff = static_cast<std::uint8_t>(diff | (mac[i] ^ in[kMacOffset + i]));
  if (diff != 0) return LeaseDecode::Mac;
  out.op = static_cast<LeaseOp>(in[5]);
  out.lease_ms = get<std::uint32_t>(in, 8);
  out.holder = get<std::uint64_t>(in, 16);
  out.seq = get<std::uint64_t>(in, 24);
  out.wall_ns = get<std::int64_t>(in, 32);
  const auto* name = reinterpret_cast<const char*>(in.data() + kNameOffset);
  out.name.assign(name, strnlen(name, kLeaseNameLen));
  return LeaseDecode::Ok;
}

Result<LeaseAddress, std::string> resolve_lease_address(std::string_view hostport, bool passive) {
  std::string host;
  std::string port;
  if (!hostport.empty() && hostport.front() == '[') {
    const std::size_t close = hostport.find(']');
    if (close == std::string_view::npos || close + 1 >= hostport.size() ||
        hostport[close + 1] != ':')
      return fail("'" + std::string(hostport) + "': expected [address]:port");
    host = std::string(hostport.substr(1, close - 1));
    port = std::string(hostport.substr(close + 2));
  } else {
    const std::size_t colon = hostport.rfind(':');
    if (colon == std::string_view::npos || colon + 1 >= hostport.size())
      return fail("'" + std::string(hostport) + "': expected host:port");
    host = std::string(hostport.substr(0, colon));
    port = std::string(hostport.substr(colon + 1));
  }
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_flags = passive ? AI_PASSIVE : 0;
  addrinfo* list = nullptr;
  const int rc = ::getaddrinfo(host.empty() ? nullptr : host.c_str(), port.c_str(), &hints, &list);
  if (rc != 0 || list == nullptr)
    return fail("'" + std::string(hostport) + "': " + ::gai_strerror(rc));
  LeaseAddress a;
  std::memcpy(&a.addr, list->ai_addr, list->ai_addrlen);
  a.len = list->ai_addrlen;
  ::freeaddrinfo(list);
  return a;
}

std::string to_string(const LeaseAddress& a) {
  char host[INET6_ADDRSTRLEN] = {};
  std::uint16_t port = 0;
  if (a.addr.ss_family == AF_INET) {
    const auto* v4 = reinterpret_cast<const sockaddr_in*>(&a.addr);
    ::inet_ntop(AF_INET, &v4->sin_addr, host, sizeof host);
    port = ntohs(v4->sin_port);
    return std::string(host) + ":" + std::to_string(port);
  }
  if (a.addr.ss_family == AF_INET6) {
    const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&a.addr);
    ::inet_ntop(AF_INET6, &v6->sin6_addr, host, sizeof host);
    port = ntohs(v6->sin6_port);
    return "[" + std::string(host) + "]:" + std::to_string(port);
  }
  return "?";
}

// ---- LeaseBook -------------------------------------------------------------------------------

bool LeaseBook::accept(const LeaseMsg& m) noexcept {
  if (m.holder == holder_ && m.seq <= last_seq_) return false;
  holder_ = m.holder;
  last_seq_ = m.seq;
  return true;
}

std::optional<LeaseOp> LeaseBook::on_renew(const LeaseMsg& m, std::int64_t now) noexcept {
  if (m.lease_ms < kMinLeaseMs || m.lease_ms > kMaxLeaseMs) return std::nullopt;
  if (!accept(m)) return std::nullopt;
  expires_ = now + ms_to_ns(m.lease_ms) + timing_.grace_ns;
  // A sweep under way may still cancel what the session would place now: it waits for the end.
  if (sweeping_) {
    state_ = State::Expired;
    renewed_ = true;
    return LeaseOp::Pending;
  }
  state_ = State::Held;
  renewed_ = false;
  return LeaseOp::Grant;
}

std::optional<LeaseOp> LeaseBook::on_release(const LeaseMsg& m) noexcept {
  // Only the holder releases: a session that was replaced does not end its successor's lease.
  if (state_ != State::Idle && m.holder != holder_) return std::nullopt;
  if (!accept(m)) return std::nullopt;
  state_ = State::Idle;
  renewed_ = false;
  return LeaseOp::Released;
}

bool LeaseBook::tick(std::int64_t now) noexcept {
  if (state_ == State::Held && now >= expires_) {
    state_ = State::Expired;
    ++expiries_;
    next_sweep_ = now;
    sweeps_end_ = timing_.repeat_for_ns > 0 ? now + timing_.repeat_for_ns : 0;
  }
  if (state_ != State::Expired || sweeping_ || renewed_ || now < next_sweep_) return false;
  if (sweeps_end_ != 0 && now >= sweeps_end_) return false;
  sweeping_ = true;
  ++sweeps_;
  next_sweep_ = now + timing_.repeat_ns;
  return true;
}

void LeaseBook::sweep_done(std::int64_t now) noexcept {
  sweeping_ = false;
  if (!renewed_) return;
  renewed_ = false;
  if (state_ != State::Expired) return;
  if (now < expires_) {
    state_ = State::Held;
    return;
  }
  // Renewed during the sweep, and lapsed again since: a new expiry.
  ++expiries_;
  next_sweep_ = now;
  sweeps_end_ = timing_.repeat_for_ns > 0 ? now + timing_.repeat_for_ns : 0;
}

std::int64_t LeaseBook::next_deadline() const noexcept {
  constexpr std::int64_t kNever = std::numeric_limits<std::int64_t>::max();
  if (state_ == State::Held) return expires_;
  if (state_ != State::Expired || sweeping_ || renewed_) return kNever;
  if (sweeps_end_ != 0 && next_sweep_ >= sweeps_end_) return kNever;
  return next_sweep_;
}

// ---- SentinelServer --------------------------------------------------------------------------

struct SentinelServer::Guarded {
  SentinelGuard guard;
  LeaseBook book;
  std::thread sweeper;
  std::atomic<bool> done{false};
  bool ok = true;
  std::int64_t sweep_start = 0;
  std::string from;  // where the last Renew came from

  Guarded(SentinelGuard g, LeaseTiming t) : guard(std::move(g)), book(guard.name, t) {}
};

SentinelServer::SentinelServer(LeaseTiming timing, std::vector<SentinelGuard> guards)
    : timing_(timing) {
  for (SentinelGuard& g : guards)
    guarded_.push_back(std::make_unique<Guarded>(std::move(g), timing));
}

SentinelServer::~SentinelServer() {
  for (auto& g : guarded_) {
    if (g->sweeper.joinable()) g->sweeper.join();
  }
  if (fd_ >= 0) ::close(fd_);
}

Result<void, std::string> SentinelServer::bind(std::string_view hostport) {
  auto addr = resolve_lease_address(hostport, /*passive=*/true);
  if (!addr) return fail(addr.error());
  fd_ = ::socket(addr->addr.ss_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd_ < 0) return fail(std::string("socket: ") + std::strerror(errno));
  if (::bind(fd_, reinterpret_cast<const sockaddr*>(&addr->addr), addr->len) != 0)
    return fail("bind " + std::string(hostport) + ": " + std::strerror(errno));
  LeaseAddress bound;
  bound.len = sizeof bound.addr;
  if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&bound.addr), &bound.len) == 0) {
    if (bound.addr.ss_family == AF_INET)
      port_ = ntohs(reinterpret_cast<const sockaddr_in*>(&bound.addr)->sin_port);
    else if (bound.addr.ss_family == AF_INET6)
      port_ = ntohs(reinterpret_cast<const sockaddr_in6*>(&bound.addr)->sin6_port);
  }
  return {};
}

void SentinelServer::on_datagram(std::span<const std::uint8_t> in,
                                 const sockaddr_storage& from,
                                 socklen_t len) {
  const std::lock_guard lock(mu_);
  ++counters_.datagrams;
  // The name picks the guard and with it the key the MAC is checked with.
  std::string_view name;
  if (in.size() == kLeasePacketSize) {
    const auto* p = reinterpret_cast<const char*>(in.data() + kNameOffset);
    name = std::string_view(p, strnlen(p, kLeaseNameLen));
  }
  Guarded* g = nullptr;
  for (auto& x : guarded_) {
    if (x->guard.name == name) g = x.get();
  }
  LeaseAddress peer;
  std::memcpy(&peer.addr, &from, len);
  peer.len = len;
  if (g == nullptr) {
    ++counters_.dropped;
    const std::string who = std::string(name) + "@" + to_string(peer);
    if (std::find(warned_.begin(), warned_.end(), who) == warned_.end() && warned_.size() < 64) {
      warned_.push_back(who);
      FASTMM_LOG_WARN("sentinel: datagram from {} for '{}', which this sentinel does not guard",
                      to_string(peer),
                      name);
    }
    return;
  }
  LeaseMsg m;
  if (const LeaseDecode d = decode_lease(in, g->guard.key, m); d != LeaseDecode::Ok) {
    ++counters_.dropped;
    FASTMM_LOG_WARN("sentinel: {}: datagram from {} dropped: {}", name, to_string(peer), d);
    return;
  }
  if (!g->guard.key.empty()) {
    const std::int64_t skew = wall_now().ns - m.wall_ns;
    if (skew > kLeaseFreshnessNs || skew < -kLeaseFreshnessNs) {
      ++counters_.dropped;
      FASTMM_LOG_WARN(
          "sentinel: {}: {} from {} dropped: its clock is {} ms from ours (at most {} ms)",
          name,
          m.op,
          to_string(peer),
          skew / 1'000'000,
          kLeaseFreshnessNs / 1'000'000);
      return;
    }
  }
  const std::int64_t now = steady_now().ns;
  const LeaseBook::State before = g->book.state();
  const std::uint64_t holder_before = g->book.holder();
  std::optional<LeaseOp> reply;
  if (m.op == LeaseOp::Renew) {
    reply = g->book.on_renew(m, now);
  } else if (m.op == LeaseOp::Release) {
    reply = g->book.on_release(m);
  }
  if (!reply) {
    ++counters_.dropped;
    return;
  }
  const std::string peer_s = to_string(peer);
  if (m.op == LeaseOp::Renew) {
    if (before != LeaseBook::State::Held && g->book.state() == LeaseBook::State::Held) {
      FASTMM_LOG_WARN("sentinel: {}: lease held by {} ({} ms){}",
                      name,
                      peer_s,
                      m.lease_ms,
                      before == LeaseBook::State::Expired ? " again: sweeps stopped" : "");
    } else if (holder_before != 0 && holder_before != m.holder) {
      FASTMM_LOG_WARN("sentinel: {}: lease renewed by another process, {}", name, peer_s);
    } else if (*reply == LeaseOp::Pending && before != LeaseBook::State::Expired) {
      FASTMM_LOG_WARN(
          "sentinel: {}: renewed by {} while a sweep runs: granted once it is over", name, peer_s);
    }
    g->from = peer_s;
  } else {
    FASTMM_LOG_WARN("sentinel: {}: lease released by {}: idle, no sweep", name, peer_s);
  }
  LeaseMsg r = m;
  r.op = *reply;
  r.wall_ns = wall_now().ns;
  LeasePacket out;
  encode_lease(r, g->guard.key, out);
  static_cast<void>(::sendto(
      fd_, out.data(), out.size(), MSG_NOSIGNAL, reinterpret_cast<const sockaddr*>(&from), len));
}

void SentinelServer::service(std::int64_t now) {
  const std::lock_guard lock(mu_);
  for (auto& gp : guarded_) {
    Guarded& g = *gp;
    if (g.sweeper.joinable() && g.done.load(std::memory_order_acquire)) {
      g.sweeper.join();
      const std::int64_t t = steady_now().ns;
      if (!g.ok) ++counters_.sweeps_failed;
      FASTMM_LOG_WARN("sentinel: {}: sweep {} {} in {} ms",
                      g.guard.name,
                      g.book.sweeps(),
                      g.ok ? "done" : "FAILED (a cancel_all failed)",
                      (t - g.sweep_start) / 1'000'000);
      g.book.sweep_done(t);
      if (g.book.state() == LeaseBook::State::Held)
        FASTMM_LOG_WARN(
            "sentinel: {}: lease held by {} again: sweeps stopped", g.guard.name, g.from);
    }
    const LeaseBook::State before = g.book.state();
    if (!g.book.tick(now)) continue;
    if (before == LeaseBook::State::Held)
      FASTMM_LOG_ERROR(
          "sentinel: {}: lease expired (last renewed from {}): cancelling every order of its "
          "accounts",
          g.guard.name,
          g.from);
    ++counters_.sweeps;
    g.done.store(false, std::memory_order_relaxed);
    g.sweep_start = now;
    g.sweeper = std::thread([&g] {
      set_thread_name("fm-sweep");
      bool ok = false;
      try {
        ok = g.guard.sweep ? g.guard.sweep() : true;
      } catch (const std::exception& e) {
        FASTMM_LOG_ERROR("sentinel: {}: sweep: {}", g.guard.name, std::string_view(e.what()));
      }
      g.ok = ok;
      g.done.store(true, std::memory_order_release);
    });
  }
}

void SentinelServer::run(const std::atomic<bool>& stop) {
  std::array<std::uint8_t, kLeasePacketSize + 1> buf{};  // one more: a longer datagram is refused
  while (!stop.load(std::memory_order_relaxed)) {
    const std::int64_t now = steady_now().ns;
    std::int64_t next = now + 100'000'000;
    {
      const std::lock_guard lock(mu_);
      for (auto& g : guarded_) {
        next = std::min(next, g->book.next_deadline());
        if (g->sweeper.joinable()) next = std::min(next, now + 5'000'000);  // look for its end
      }
    }
    const int timeout_ms =
        static_cast<int>(std::clamp<std::int64_t>((next - now + 999'999) / 1'000'000, 0, 100));
    pollfd p{fd_, POLLIN, 0};
    if (::poll(&p, 1, timeout_ms) > 0 && (p.revents & POLLIN) != 0) {
      for (;;) {
        sockaddr_storage from{};
        socklen_t len = sizeof from;
        const ssize_t n =
            ::recvfrom(fd_, buf.data(), buf.size(), 0, reinterpret_cast<sockaddr*>(&from), &len);
        if (n < 0) break;
        on_datagram(
            std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)), from, len);
      }
    }
    service(steady_now().ns);
  }
  for (auto& g : guarded_) {
    if (g->sweeper.joinable()) g->sweeper.join();
  }
}

SentinelServer::Counters SentinelServer::counters() const {
  const std::lock_guard lock(mu_);
  return counters_;
}

LeaseBook::State SentinelServer::state(std::string_view name) const {
  const std::lock_guard lock(mu_);
  for (const auto& g : guarded_) {
    if (g->guard.name == name) return g->book.state();
  }
  return LeaseBook::State::Idle;
}

// ---- SentinelClient --------------------------------------------------------------------------

Result<std::unique_ptr<SentinelClient>, std::string> SentinelClient::open(
    SentinelClientConfig cfg) {
  if (cfg.lease_ms < kMinLeaseMs || cfg.lease_ms > kMaxLeaseMs)
    return fail("sentinel_lease_ms must be " + std::to_string(kMinLeaseMs) + " to " +
                std::to_string(kMaxLeaseMs));
  auto addr = resolve_lease_address(cfg.address, /*passive=*/false);
  if (!addr) return fail("[engine] sentinel " + addr.error());
  std::unique_ptr<SentinelClient> c(new SentinelClient(std::move(cfg)));
  c->fd_ = ::socket(addr->addr.ss_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (c->fd_ < 0) return fail(std::string("sentinel socket: ") + std::strerror(errno));
  // Connected: only the sentinel's datagrams arrive, and a send needs no address.
  if (::connect(c->fd_, reinterpret_cast<const sockaddr*>(&addr->addr), addr->len) != 0)
    return fail("sentinel " + c->cfg_.address + ": " + std::strerror(errno));
  std::random_device rd;
  c->holder_ = (std::uint64_t{rd()} << 32) ^ rd() ^ static_cast<std::uint64_t>(::getpid()) ^
               static_cast<std::uint64_t>(wall_now().ns);
  if (c->holder_ == 0) c->holder_ = 1;
  return c;
}

SentinelClient::~SentinelClient() {
  stop_.store(true);
  if (thread_.joinable()) thread_.join();
  if (fd_ >= 0) ::close(fd_);
}

bool SentinelClient::send(LeaseOp op, std::uint64_t seq) {
  LeaseMsg m;
  m.op = op;
  m.lease_ms = cfg_.lease_ms;
  m.holder = holder_;
  m.seq = seq;
  m.wall_ns = wall_now().ns;
  m.name = cfg_.name;
  LeasePacket out;
  encode_lease(m, cfg_.key, out);
  // A refused send (ECONNREFUSED after an ICMP unreachable) is a sentinel not there yet: the
  // lease runs out on its own.
  return ::send(fd_, out.data(), out.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(out.size());
}

void SentinelClient::receive(std::int64_t now) {
  LeasePacket buf;
  for (;;) {
    const ssize_t n = ::recv(fd_, buf.data(), buf.size(), MSG_TRUNC);
    if (n < 0) {
      if (errno == EINTR || errno == ECONNREFUSED) continue;
      return;
    }
    LeaseMsg m;
    if (static_cast<std::size_t>(n) != buf.size() ||
        decode_lease(buf, cfg_.key, m) != LeaseDecode::Ok || m.holder != holder_ ||
        m.name != cfg_.name) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    if (m.op == LeaseOp::Released) {
      if (release_seq_ != 0 && m.seq >= release_seq_)
        released_.store(true, std::memory_order_release);
      continue;
    }
    if (m.op == LeaseOp::Pending) {
      pending_.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    if (m.op != LeaseOp::Grant) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    const std::size_t slot = m.seq % kSent;
    if (m.seq == 0 || sent_seq_[slot] != m.seq) {
      dropped_.fetch_add(1, std::memory_order_relaxed);  // not one of ours, or too old
      continue;
    }
    // From the send, not the arrival: the sentinel's lease began after this point.
    const std::int64_t until = sent_at_[slot] + ms_to_ns(cfg_.lease_ms);
    if (until > until_.load(std::memory_order_relaxed))
      until_.store(until, std::memory_order_release);
    granted_.fetch_add(1, std::memory_order_relaxed);
    rtt_.store(now - sent_at_[slot], std::memory_order_relaxed);
  }
}

void SentinelClient::run() {
  set_thread_name("fm-lease");
  const std::int64_t interval = std::max<std::int64_t>(ms_to_ns(cfg_.lease_ms) / 4, 10'000'000);
  std::int64_t next_send = steady_now().ns;
  while (!stop_.load(std::memory_order_relaxed)) {
    std::int64_t now = steady_now().ns;
    if (now >= next_send) {
      const std::uint64_t seq = ++seq_;
      sent_seq_[seq % kSent] = seq;
      sent_at_[seq % kSent] = now;
      if (send(LeaseOp::Renew, seq)) sent_.fetch_add(1, std::memory_order_relaxed);
      next_send += interval;
      if (next_send <= now) next_send = now + interval;
    }
    const int timeout_ms =
        static_cast<int>(std::clamp<std::int64_t>((next_send - now + 999'999) / 1'000'000, 1, 50));
    pollfd p{fd_, POLLIN, 0};
    if (::poll(&p, 1, timeout_ms) > 0 && (p.revents & POLLIN) != 0) {
      now = steady_now().ns;
      receive(now);
    }
  }
}

void SentinelClient::start() {
  if (thread_.joinable()) return;
  stop_.store(false);
  thread_ = std::thread([this] { run(); });
}

bool SentinelClient::stop(bool release, int release_wait_ms) {
  stop_.store(true);
  if (thread_.joinable()) thread_.join();
  until_.store(0, std::memory_order_release);
  if (!release) return false;
  const std::int64_t deadline = steady_now().ns + ms_to_ns(release_wait_ms);
  std::int64_t next_send = 0;
  while (!released_.load(std::memory_order_acquire)) {
    const std::int64_t now = steady_now().ns;
    if (now >= deadline) break;
    if (now >= next_send) {
      const std::uint64_t seq = ++seq_;
      if (release_seq_ == 0) release_seq_ = seq;  // a Released for any of the retries will do
      static_cast<void>(send(LeaseOp::Release, seq));
      next_send = now + 100'000'000;
    }
    pollfd p{fd_, POLLIN, 0};
    const int timeout_ms = static_cast<int>(
        std::clamp<std::int64_t>((std::min(next_send, deadline) - now) / 1'000'000, 1, 100));
    if (::poll(&p, 1, timeout_ms) > 0 && (p.revents & POLLIN) != 0) receive(steady_now().ns);
  }
  return released_.load(std::memory_order_acquire);
}

SentinelClient::Counters SentinelClient::counters() const noexcept {
  Counters c;
  c.sent = sent_.load(std::memory_order_relaxed);
  c.granted = granted_.load(std::memory_order_relaxed);
  c.pending = pending_.load(std::memory_order_relaxed);
  c.dropped = dropped_.load(std::memory_order_relaxed);
  c.last_rtt_ns = rtt_.load(std::memory_order_relaxed);
  return c;
}

}  // namespace fastmm::live
