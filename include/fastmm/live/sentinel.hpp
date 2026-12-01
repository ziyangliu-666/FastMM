#pragma once
// The sentinel: a process on another host that cancels a session's orders when the session stops
// answering. For venues with no venue-side cancel-on-disconnect or dead man's switch (Binance Spot,
// Coinbase, Alpaca), the orders of a session whose host died, hung or lost its network would
// otherwise rest with nobody to move them.
//
// The session holds a lease from the sentinel ([engine] sentinel, sentinel_lease_ms). A thread of
// fastmm-live (SentinelClient) sends a Renew every lease/4 over UDP; the sentinel answers each with
// a Grant. The session holds the lease until the send time of its last granted Renew plus the
// lease; the sentinel keeps it until the arrival of the last Renew plus the lease plus its grace.
// A Renew arrives after it was sent, so the session's lease always ends at least `grace` before
// the sentinel's:
//
//   session   lease lost: quotes pulled, every working order cancelled, nothing quoted again
//             until a Renew is granted (ControlCommand::Lease, journaled)
//   sentinel  lease expired: cancel_all on every account of the session, again every repeat_ms
//             for repeat_for_ms or until a Renew comes back
//
// A session that only lost the sentinel stops itself before the sentinel cancels, so the two never
// fight over the book; a session that is gone has its orders cancelled within lease + grace. A
// false alarm takes the session out of the market, the safe direction.
//
// A Renew that reaches a sentinel still sweeping is answered Pending: the session quotes again only
// once the sweeps are over, so a sweep never cancels a quote placed after the lease came back. A
// session that stops cleanly and has cancelled its orders sends Release: the sentinel goes idle
// without a sweep (a successor taking the instance lock renews the same name).
//
// Datagrams are fixed size (kLeasePacketSize) and, with a key ([engine] sentinel_key), carry an
// HMAC-SHA256 of the rest, which both sides check; the sentinel also drops a Renew whose wall-clock
// time is more than kLeaseFreshnessNs away from its own, and one that does not advance its
// holder's sequence. Without a key, run it on a private network only.
#include "fastmm/core/result.hpp"

#include <sys/socket.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fastmm::live {

// ---- wire format ---------------------------------------------------------------------------

enum class LeaseOp : std::uint8_t {
  Renew = 1,     // session -> sentinel: hold the lease for lease_ms from now
  Release = 2,   // session -> sentinel: stopped cleanly, orders cancelled; go idle without a sweep
  Grant = 3,     // sentinel -> session: the Renew `seq` is granted
  Pending = 4,   // sentinel -> session: renewed, but a sweep is still running; not granted yet
  Released = 5,  // sentinel -> session: the Release `seq` is taken
};
[[nodiscard]] std::string_view to_string(LeaseOp op) noexcept;

inline constexpr std::size_t kLeaseNameLen = 64;  // an [engine] name is at most 63 bytes
inline constexpr std::size_t kLeaseMacLen = 32;
// magic 4, version 1, op 1, reserved 2, lease_ms 4, reserved 4, holder 8, seq 8, wall_ns 8,
// name 64, mac 32; integers little-endian.
inline constexpr std::size_t kLeasePacketSize = 136;
inline constexpr std::uint8_t kLeaseVersion = 1;
// The sentinel drops a Renew or Release whose wall_ns is further than this from its own clock.
inline constexpr std::int64_t kLeaseFreshnessNs = 5'000'000'000;
// The lease a Renew may ask for.
inline constexpr std::uint32_t kMinLeaseMs = 50;
inline constexpr std::uint32_t kMaxLeaseMs = 60'000;

struct LeaseMsg {
  LeaseOp op = LeaseOp::Renew;
  std::uint32_t lease_ms = 0;
  std::uint64_t holder = 0;  // the session process: random per process
  std::uint64_t seq = 0;     // per holder, increasing; a reply echoes the request's
  std::int64_t wall_ns = 0;  // sender's wall clock
  std::string name;          // [engine] name
};

enum class LeaseDecode : std::uint8_t { Ok, Size, Magic, Version, Op, Mac };
[[nodiscard]] std::string_view to_string(LeaseDecode d) noexcept;

using LeasePacket = std::array<std::uint8_t, kLeasePacketSize>;
// `key` empty: no MAC (zeros). A name longer than kLeaseNameLen - 1 is cut.
void encode_lease(const LeaseMsg& m, std::string_view key, LeasePacket& out) noexcept;
[[nodiscard]] LeaseDecode decode_lease(std::span<const std::uint8_t> in,
                                       std::string_view key,
                                       LeaseMsg& out);

// "host:port" or "[v6]:port" to a socket address (numeric or resolved once).
struct LeaseAddress {
  sockaddr_storage addr{};
  socklen_t len = 0;
};
[[nodiscard]] Result<LeaseAddress, std::string> resolve_lease_address(std::string_view hostport,
                                                                      bool passive);
[[nodiscard]] std::string to_string(const LeaseAddress& a);

// ---- the sentinel's side: one guarded session ------------------------------------------------

struct LeaseTiming {
  std::int64_t grace_ns = 500'000'000;          // after the lease, before the first sweep
  std::int64_t repeat_ns = 1'000'000'000;       // between the starts of two sweeps
  std::int64_t repeat_for_ns = 30'000'000'000;  // sweeps go on this long; 0: until renewed
};

// The lease of one session name and its sweeps, on the sentinel's steady clock. No I/O: the
// SentinelServer feeds it datagrams and time, and runs the sweeps it asks for.
class LeaseBook {
 public:
  enum class State : std::uint8_t {
    Idle,     // never renewed, or released
    Held,     // renewed within lease + grace
    Expired,  // lapsed: sweeping (every repeat_ns for repeat_for_ns), or done sweeping
  };
  LeaseBook(std::string name, LeaseTiming timing) : name_(std::move(name)), timing_(timing) {}

  // A Renew (authenticated and fresh): Grant or Pending, nothing when it is dropped (an old
  // sequence of the current holder, a lease outside kMinLeaseMs..kMaxLeaseMs).
  [[nodiscard]] std::optional<LeaseOp> on_renew(const LeaseMsg& m, std::int64_t now) noexcept;
  // A Release: Released, nothing when it is dropped (another holder, an old sequence).
  [[nodiscard]] std::optional<LeaseOp> on_release(const LeaseMsg& m) noexcept;
  // Moves the clock: true when a sweep is to start now (the caller runs it and reports
  // sweep_done when it has finished; none starts while one runs).
  [[nodiscard]] bool tick(std::int64_t now) noexcept;
  void sweep_done(std::int64_t now) noexcept;
  // When tick() next has something to do (INT64_MAX: nothing until a datagram).
  [[nodiscard]] std::int64_t next_deadline() const noexcept;

  [[nodiscard]] State state() const noexcept { return state_; }
  [[nodiscard]] const std::string& name() const noexcept { return name_; }
  [[nodiscard]] std::uint64_t holder() const noexcept { return holder_; }
  [[nodiscard]] std::int64_t expires() const noexcept { return expires_; }
  [[nodiscard]] bool sweeping() const noexcept { return sweeping_; }
  [[nodiscard]] std::uint64_t sweeps() const noexcept { return sweeps_; }
  [[nodiscard]] std::uint64_t expiries() const noexcept { return expiries_; }

 private:
  [[nodiscard]] bool accept(const LeaseMsg& m) noexcept;

  std::string name_;
  LeaseTiming timing_;
  State state_ = State::Idle;
  std::uint64_t holder_ = 0;
  std::uint64_t last_seq_ = 0;
  std::int64_t expires_ = 0;     // Held: the lease ends (lease + grace after the last Renew)
  std::int64_t next_sweep_ = 0;  // Expired: the next sweep may start
  std::int64_t sweeps_end_ = 0;  // Expired: no sweep starts at or after this (0: none ends)
  bool sweeping_ = false;
  bool renewed_ = false;  // Expired: a Renew came in while sweeping; Held once the sweep is over
  std::uint64_t sweeps_ = 0;
  std::uint64_t expiries_ = 0;
};

// The sentinel's loop: a UDP socket, the LeaseBook of each guarded session and their sweeps, each
// on a thread of its own. `sweep(name)` cancels every order of the session's accounts and returns
// whether every cancel succeeded; it runs off the loop's thread.
struct SentinelGuard {
  std::string name;  // [engine] name of the session
  std::string key;   // [engine] sentinel_key resolved; empty: no MAC
  std::function<bool()> sweep;
};

class SentinelServer {
 public:
  SentinelServer(LeaseTiming timing, std::vector<SentinelGuard> guards);
  ~SentinelServer();
  SentinelServer(const SentinelServer&) = delete;
  SentinelServer& operator=(const SentinelServer&) = delete;

  // Binds the UDP socket ("host:port"; port 0 picks one).
  [[nodiscard]] Result<void, std::string> bind(std::string_view hostport);
  [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
  // Runs until `stop` is set (checked at least every 100 ms). Waits for running sweeps on return.
  void run(const std::atomic<bool>& stop);

  struct Counters {
    std::uint64_t datagrams = 0;
    std::uint64_t dropped = 0;  // malformed, bad MAC, unknown name, stale, replayed
    std::uint64_t sweeps = 0;
    std::uint64_t sweeps_failed = 0;
  };
  [[nodiscard]] Counters counters() const;
  // The state of guard `name` (Idle when unknown).
  [[nodiscard]] LeaseBook::State state(std::string_view name) const;

 private:
  struct Guarded;
  void on_datagram(std::span<const std::uint8_t> in, const sockaddr_storage& from, socklen_t len);
  void service(std::int64_t now);

  LeaseTiming timing_;
  std::vector<std::unique_ptr<Guarded>> guarded_;
  int fd_ = -1;
  std::uint16_t port_ = 0;
  mutable std::mutex mu_;  // guarded_ books and counters_, for the readers above
  Counters counters_;
  std::vector<std::string> warned_;  // unknown names already logged
};

// ---- the session's side ----------------------------------------------------------------------

struct SentinelClientConfig {
  std::string address;  // [engine] sentinel, "host:port"
  std::uint32_t lease_ms = 1000;
  std::string key;   // [engine] sentinel_key resolved; empty: no MAC
  std::string name;  // [engine] name
};

// The renewing thread (fm-lease) of a session. held() is what the main loop turns into
// ControlCommand::Lease for the engine.
class SentinelClient {
 public:
  [[nodiscard]] static Result<std::unique_ptr<SentinelClient>, std::string> open(
      SentinelClientConfig cfg);
  ~SentinelClient();
  SentinelClient(const SentinelClient&) = delete;
  SentinelClient& operator=(const SentinelClient&) = delete;

  void start();
  // Stops renewing. With `release`, sends Release and waits up to `release_wait_ms` for the
  // sentinel's Released (true when it came).
  bool stop(bool release, int release_wait_ms = 300);

  // The lease is held at steady time `now_ns`.
  [[nodiscard]] bool held(std::int64_t now_ns) const noexcept {
    return now_ns < until_.load(std::memory_order_acquire);
  }
  // The end of the lease on the steady clock (0: never granted).
  [[nodiscard]] std::int64_t until() const noexcept {
    return until_.load(std::memory_order_acquire);
  }
  [[nodiscard]] const SentinelClientConfig& config() const noexcept { return cfg_; }
  [[nodiscard]] std::uint64_t holder() const noexcept { return holder_; }
  struct Counters {
    std::uint64_t sent = 0;
    std::uint64_t granted = 0;
    std::uint64_t pending = 0;
    std::uint64_t dropped = 0;  // replies that failed the checks
    std::int64_t last_rtt_ns = 0;
  };
  [[nodiscard]] Counters counters() const noexcept;

 private:
  explicit SentinelClient(SentinelClientConfig cfg) : cfg_(std::move(cfg)) {}
  void run();
  bool send(LeaseOp op, std::uint64_t seq);
  void receive(std::int64_t now);

  SentinelClientConfig cfg_;
  int fd_ = -1;
  std::uint64_t holder_ = 0;
  std::uint64_t seq_ = 0;
  // The send time of the last kSent Renews by seq % kSent (seq 0: free).
  static constexpr std::size_t kSent = 64;
  std::array<std::uint64_t, kSent> sent_seq_{};
  std::array<std::int64_t, kSent> sent_at_{};
  std::atomic<std::int64_t> until_{0};
  std::atomic<bool> stop_{false};
  std::uint64_t release_seq_ = 0;
  std::atomic<bool> released_{false};
  std::thread thread_;
  std::atomic<std::uint64_t> sent_{0};
  std::atomic<std::uint64_t> granted_{0};
  std::atomic<std::uint64_t> pending_{0};
  std::atomic<std::uint64_t> dropped_{0};
  std::atomic<std::int64_t> rtt_{0};
};

}  // namespace fastmm::live
