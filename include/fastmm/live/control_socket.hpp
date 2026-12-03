#pragma once
// The control socket of a running session: an AF_UNIX SOCK_SEQPACKET listener at
// <journal_dir>/<engine name>.ctl, owned by fastmm-live's control thread (src/live/session.cpp).
//
//   $ fastmm-ctl --name mm pull --instrument BTCUSDT
//   ok pull queued (instrument BTCUSDT)
//
// One datagram is one command line, one datagram back is the reply, so any client that speaks
// SOCK_SEQPACKET works during an incident (socktype=5 is SOCK_SEQPACKET):
//
//   $ echo status | socat - UNIX-CONNECT:runs/mm.ctl,socktype=5
//
// Authorisation is the file system: the socket is created with mode 0600, so whoever can write to
// it can already send the process a signal. It carries no secrets and answers no queries beyond
// what the status file already publishes.
//
// Everything but `param`, `ab`, `status`, `stop`, `handoff`, `succession` and `journal` becomes a
// message on the engine's control ring, so the journal records it and a replay reproduces it
// (docs/explanation/determinism.md). `param` is validated by ParamPublisher on this thread and
// reaches the engine as a ParamUpdate, which the journal records too; so do the updates of `ab
// stop` and `ab promote`. `stop` is exactly what SIGTERM does; `handoff` is `stop` for a successor
// waiting on the instance lock.
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/risk_limits.hpp"
#include "fastmm/core/strong_id.hpp"

#include <poll.h>

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fastmm::live {

// What a command may do to the session. src/live/session.cpp fills this in; every call runs on the
// control thread, none of them on the engine thread.
struct ControlPlane {
  using ParamValues = std::vector<std::pair<std::string, std::string>>;

  // Puts one message (hdr.len bytes) on the engine's control ring. False: the ring is full.
  std::function<bool(const EventHeader&)> submit;
  // `param`: the values, the instrument (invalid: every instrument) or group of [strategy.groups]
  // (`--group`), and who asked for it (`--source`, at most ParamUpdateMsg::kSourceLen - 1 bytes;
  // empty when not given). `reset` (`--reset`) names parameters that go back to the shared value
  // instead; a request has values or resets.
  struct ParamRequest {
    ParamValues values;
    InstrumentId instrument{};
    std::string group;
    std::vector<std::string> reset;
    std::string source;
  };
  // The error message (empty on success) and the update's publish_seq, which the engine reports
  // once it has applied it (`params`); 0 when the strategy's publisher gives none.
  struct ParamResult {
    std::string error;
    std::uint64_t seq = 0;
  };
  // Validates the values against the strategy's schema and publishes them. Unset when the session
  // takes no parameter updates.
  std::function<ParamResult(const ParamRequest&)> params;
  // `params`: the control socket's published and applied sequence numbers, then the values the
  // strategy's parameters have once those are equal (of one instrument, or the shared set), one
  // `name=value` per line. Unset: `params` is refused.
  std::function<std::string(InstrumentId)> describe_params;
  // `ab`, `ab stop`, `ab promote <arm>`: the session's [ab] test (strategies/ab_test.hpp). The
  // reply, starting with ok or error. Unset: the session runs no test.
  struct AbRequest {
    enum class Kind : std::uint8_t { Status, Stop, Promote };
    Kind kind = Kind::Status;
    std::string arm;  // Promote
  };
  std::function<std::string(const AbRequest&)> ab;
  // The answer to `status`, one topic per line.
  std::function<std::string()> status;
  // Runs the shutdown SIGTERM runs (kill switch, cancel-all on every venue, stop).
  std::function<void()> request_stop;
  // `handoff`: the same shutdown, for a successor waiting on the instance lock, which this session
  // releases once it is done (live/instance_lock.hpp). `handoff keep` ([engine] succession =
  // "adopt" in the successor): the orders on the venues that can keep them stay for the successor
  // to adopt. The reason it cannot (empty when accepted), and the venues whose orders stay (bit per
  // venue id; 0: every order is cancelled as for `stop`).
  struct Handoff {
    std::string error;
    std::uint32_t kept = 0;
  };
  std::function<Handoff(bool keep)> handoff;
  // `succession`: "ok settled adopted=<n>" once every venue's first reconciliation of this session
  // has ended (the orders an earlier session left were adopted or cancelled by then), "ok waiting"
  // before. A session that handed its orders over asks its successor this.
  std::function<std::string()> succession;
  // `journal`: the absolute path of the first part of the journal the session writes (empty: it
  // writes none). A warm standby follows it ([engine] standby_follow).
  std::function<std::string()> journal;
  // Clears the kill switch and the latched kill state, as SIGHUP does. False: the ring was full.
  std::function<bool()> clear_kill;
  // Venue name -> id, false when no venue has that name.
  std::function<bool(std::string_view, VenueId&)> venue;
  // `pool home`: why `account` cannot be the instrument's home (empty: it can). Unset: the
  // engine alone decides.
  std::function<std::string(InstrumentId, VenueId)> home_refusal;
  // `universe add`: why the venue cannot list a symbol now (empty: it can). Unset: the session
  // lists nothing while it runs (attached to fastmm-gateway, whose table it shares).
  std::function<std::string(VenueId)> listing;
  const InstrumentTable* instruments = nullptr;
  const std::vector<std::string>* venue_names = nullptr;  // by VenueId (`universe list`)
  // The limits the session runs with. `limits` edits this copy and sends the whole struct, so the
  // keys a command does not name keep the values the session started with.
  RiskLimits limits;
  bool check_balance = true;  // [risk] check_balance, edited the same way
  // The PnL totals are in one currency: one settlement currency, or [accounting] converts. False:
  // `limits` refuses to turn on max_loss or an exposure cap that the session started without.
  bool totals_one_currency = true;
  // [risk.underlying]: each underlying of the session's plan, in its order, with the max_net it
  // runs with (`limits underlying.<BASE>.max_net=...` edits it the same way).
  std::vector<std::pair<std::string, Qty>> underlyings;
};

// What `fastmm-ctl help` and the socket's `help` answer.
[[nodiscard]] std::string_view control_usage() noexcept;

// Runs one request line and returns the reply. The first word of a reply is `ok` or `error`,
// except for `status` and `help`, which answer with their text.
[[nodiscard]] std::string control_command(std::string_view request, ControlPlane& plane);

// Binds an AF_UNIX SOCK_SEQPACKET listener (non-blocking, close-on-exec) at `path` with mode 0600,
// replacing a socket left behind by a crashed process; a path that is not a socket is never
// removed. The descriptor, or -1 with the reason in `error`. The gateway's socket is made the same
// way (live/gateway.hpp).
[[nodiscard]] int listen_seqpacket(const std::string& path, std::string* error);

// The client side, what fastmm-ctl does: connect to `path`, send `request` as one datagram and
// wait up to `timeout_ms` for the reply datagram. An empty request only connects (is a session
// listening there?). Unreachable and NoReply leave the reason in `reply`.
enum class ControlReply : std::uint8_t { Answered, Unreachable, NoReply };
[[nodiscard]] ControlReply control_request(const std::string& path,
                                           std::string_view request,
                                           int timeout_ms,
                                           std::string& reply);

// The listener. open() creates the socket, poll() answers whatever has arrived since the last
// call without ever blocking, and close() removes it.
class ControlSocket {
 public:
  ControlSocket() noexcept = default;
  ControlSocket(const ControlSocket&) = delete;
  ControlSocket& operator=(const ControlSocket&) = delete;
  ~ControlSocket();

  // Binds `path` with mode 0600, replacing a socket left behind by a crashed session. False with
  // the reason in `error` (a path that is not a socket is never removed).
  [[nodiscard]] bool open(const std::string& path, std::string* error);
  // Appends the descriptors poll() reads (the listener and every open connection) for the caller's
  // ::poll(2), so that a command is answered as soon as it arrives rather than on the caller's next
  // period. Nothing when the socket is closed.
  void add_poll_fds(std::vector<pollfd>& fds) const;
  // Accepts what is waiting, answers every complete request and drops connections that went quiet.
  // Bounded work per call; never blocks.
  void poll(ControlPlane& plane);
  // The same with another command set (fastmm-gateway's): `handle` turns a request into its reply.
  using Handler = std::function<std::string(std::string_view request)>;
  void poll(const Handler& handle);
  void close() noexcept;
  [[nodiscard]] bool is_open() const noexcept { return listen_fd_ >= 0; }
  [[nodiscard]] const std::string& path() const noexcept { return path_; }
  [[nodiscard]] std::uint64_t requests() const noexcept { return requests_; }

  // A connection that sends nothing is dropped after this long, so a stuck client cannot hold a
  // slot for the whole session.
  static constexpr std::int64_t kIdleTimeoutNs = 2'000'000'000;
  static constexpr std::size_t kMaxConnections = 8;
  static constexpr std::size_t kMaxRequestBytes = 4096;

 private:
  struct Conn {
    int fd = -1;
    std::int64_t deadline_ns = 0;
  };
  void drop(std::size_t i) noexcept;

  int listen_fd_ = -1;
  std::string path_;
  std::vector<Conn> conns_;
  std::uint64_t requests_ = 0;
};

}  // namespace fastmm::live
