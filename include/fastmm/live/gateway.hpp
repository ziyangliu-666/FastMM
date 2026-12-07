#pragma once
// fastmm-gateway: the venue connections in a process of their own, and the strategy processes
// that attach to it (fastmm-live --gateway <socket>), several at once.
//
//   gateway                                   strategy (fastmm-live --gateway), one per attachment
//   fm-net-<i>: connector, reactor, router    fm-engine: Engine<..., LiveTransport, RingFeed>
//     md, to every attachment ── ShmRing <attach>-<v>.md ──►  RingFeed
//     order events, by epoch ─── ShmRing <attach>-<v>.ord ─►  RingFeed
//     venue ◄─ account guards ◄─ ShmRing <attach>-<v>.out ──  LiveTransport
//   main: AF_UNIX SOCK_SEQPACKET listener  ◄──── each attachment: one connection for its lifetime
//
// Attach: the strategy connects and sends an AttachRequest naming the instruments it trades; the
// gateway refuses it when a live attachment trades one of them that [gateway.shared] does not name,
// or has its [engine] name. Otherwise it gives it a session
// epoch from its own epoch file (the high 16 bits of every client order id, so epochs are unique
// across attachments and across gateway restarts), creates three ShmRings per venue under
// /dev/shm, adds the attachment to every venue's router on the venue's network thread, puts a
// snapshot of each book it holds (its own copy, the account's marks) in the attachment's md ring,
// starts a reconciliation (executions, then open orders) and answers
// with an AttachReply: the epoch, the instrument table (the reference data it loaded) and, per
// venue, the id, the name, whether it trades with cancel-replace and the three ring paths.
//
// Routing, on each venue's network thread. The connector's sinks write into local rings whose
// drain hook runs on every commit and copies each event out:
//   * market data to every attachment. A full md ring drops for that attachment only (counted);
//     it then gets a Resyncing state of its own and snapshots of the gateway's books again.
//   * an order event to the attachment whose epoch its client order id carries. A fill of an
//     epoch no attachment holds (a dead session's, or an execution naming no order) goes to the
//     owner of the instrument, and so does an account-level Position record. On a shared
//     instrument ([gateway.shared]) there is no owner: such a fill goes to the live attachment of
//     the strategy whose earlier session the epoch was (by [engine] name: the epochs this gateway
//     gave it and those its store lists), one naming no order and funding to the primary, a
//     Position record to nobody; the account counts each execution towards that strategy or
//     towards nobody (Account::share, unattributed).
//   * a reconciliation (Begin, rows, End) to the attachments that asked for one (their attach,
//     their engine's Reconcile), or to all when the connector started it itself. Each gets its own
//     rows only, under a Begin whose sent watermark is its own last order the venue had taken. A
//     row of an epoch no attachment holds is a dead session's order, which the gateway cancels.
// Outbound, the network thread moves each attachment's orders into the venue's own ring after the
// account guards ([gateway]: the sender trades the instrument, the account's kill switch, on a
// shared instrument no trade with another attachment's resting order (core/self_trade.hpp), the
// notional working at the venue, the account's gross and net exposure, the order rate per venue);
// a refused order goes back to its sender as an OrderReject.
//
// The account (core/account_book.hpp): each network thread books every execution of its venue once
// and marks the positions at the mids of its own books; an instrument's position starts with what
// its first owner restored from its store (gw::PositionSeed) and outlives its detach. [gateway]
// max_loss over the net PnL of every venue, carried in the gateway's kill file, trips the account:
// orders refused, TripVenueKill to every attachment, every order at every venue cancelled, attaches
// refused, the trip latched until --clear-kill.
//
// The instrument table while the gateway runs: a venue lists an instrument (an operator's `universe
// add` on the control socket, a [[universe]] rule). The main thread gives it the table's next id,
// tells the venue and sends every attachment an InstrumentListMsg naming that id, the instrument
// not enabled: its engine lists it at the same id. A strategy claims an instrument it wants to
// trade (ControlCommand::Claim on its outbound ring, from ctx.admit to quoted or a listing at
// quoted); the main thread grants it unless another attachment trades it ([gateway.shared] aside)
// and answers with the same command on the order ring (arg 1: granted), after which the account
// guards take the strategy's orders for it.
//
// Detach is the connection closing, which the kernel does when the strategy process dies, kill -9
// included: no heartbeat, no timeout. The gateway takes the attachment out of the routers, cancels
// the orders of its epoch one by one (the connectors' venue-wide cancel_all would take every other
// strategy's quotes too), asks the venue for its open orders so that one it missed is swept too,
// frees its instruments and removes its rings. The venue connections stay up throughout.
//
// Wake-ups cross the process boundary the way they cross threads in fastmm-live. The attach reply
// carries descriptors (SCM_RIGHTS): the attachment's memfd page, the gateway's memfd page and each
// venue's reactor eventfd.
//   gateway -> engine: the engine's feed Waker lives in its attachment's page (a shared futex). A
//     network thread notifies it after it routed events there, which costs a futex wake-up only
//     while the engine sleeps. Only when the strategy said it blocks (kStrategyBlocks).
//   engine -> gateway: an adaptive network thread sets its flag in the gateway's page before it
//     blocks in the reactor and rechecks every outbound ring; an engine takes the flag after it
//     pushed and writes the eventfd only if it was set. Only when the gateway said it blocks
//     (kGatewayBlocks).
// With spin_mode = "busy" on both sides neither side touches the pages.
//
// Wire format: little-endian structs of fixed size, one per datagram, each starting with a Header.
// A reply carries the request's version; a version or size the gateway does not know is refused
// with an error reply.
#include "fastmm/config/config.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/instrument.hpp"
#include "fastmm/core/shm_ring.hpp"
#include "fastmm/core/strong_id.hpp"
#include "fastmm/core/thread_utils.hpp"

#include <sys/types.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace fastmm::live {

namespace gw {

static_assert(std::endian::native == std::endian::little);

inline constexpr std::uint32_t kMagic = 0x57474d46;  // "FMGW"
inline constexpr std::uint16_t kVersion = 9;

enum class MsgType : std::uint16_t {
  AttachRequest = 1,
  AttachReply = 2,
};

struct Header {
  std::uint32_t magic;
  std::uint16_t version;
  MsgType type;
  std::uint32_t bytes;  // the whole datagram
  std::uint32_t reserved;
};
static_assert(sizeof(Header) == 16);

// A venue trade id the strategy's store already holds (its execution replay skips it).
struct ExecId {
  char id[64];
};

// An instrument the strategy trades: the gateway's venue name and the symbol.
struct InstrumentClaim {
  char venue[32];
  char symbol[32];
};
static_assert(sizeof(InstrumentClaim) == 64);

// A position the strategy restored from its store, for the gateway's account: it seeds the
// account's position of an instrument the first time a strategy that owns it attaches.
struct PositionSeed {
  char venue[32];
  char symbol[32];
  std::int64_t qty;     // raw Qty, signed
  std::int64_t avg_px;  // raw Price
};
static_assert(sizeof(PositionSeed) == 80);

// Where one venue's execution replay starts for the strategy: the venue's time of its last stored
// fill less the overlap (store::Recovery::venue_resume), and the trade ids its store holds from
// there on, `known_count` of the request's ExecIds from index `first_known`.
struct VenueResume {
  char venue[32];
  std::int64_t since_ms;  // venue time, inclusive
  std::uint32_t first_known;
  std::uint32_t known_count;
  std::uint8_t reserved[16];
};
static_assert(sizeof(VenueResume) == 64);

// The strategy restores a position from its store: the VenueResume entries say where each venue's
// execution replay starts. A venue without one starts at the attach, in the venue's time.
inline constexpr std::uint32_t kResumeExecutions = 1U << 0;
// The strategy's engine blocks when idle (spin_mode = "adaptive"): the gateway wakes it.
inline constexpr std::uint32_t kStrategyBlocks = 1U << 1;
// Over all venues: store::Recovery::kMaxKnownExecIds for each of kMaxVenues, so a strategy's store
// always fits (gateway_client.cpp checks). A request carrying more is refused, never truncated.
inline constexpr std::uint32_t kMaxKnownExecIds = 8192;

// The session epochs of the strategy's earlier sessions (store::Recovery::session_epochs): the
// executions of their orders are its own.
inline constexpr std::uint32_t kMaxPastEpochs = 64;

// An order of an earlier session that was not terminal at its last record, with the venue's id of
// it (store::Recovery::past_orders). A venue's trade history can name an execution by the venue's
// order id alone (Binance); after a gateway restart only the strategy's store can say whose it is.
struct PastOrder {
  char venue[32];
  char symbol[32];
  char venue_order_id[48];
  std::uint64_t cl_ord_id;  // ClientOrderId::value
  std::uint8_t reserved[8];
};
static_assert(sizeof(PastOrder) == 128);
inline constexpr std::uint32_t kMaxPastOrders = 256;

// Followed by known_count ExecId, claim_count InstrumentClaim, position_count PositionSeed,
// resume_count VenueResume, epoch_count std::uint16_t (past epochs), then order_count PastOrder.
struct AttachRequest {
  Header hdr;
  char engine[64];  // [engine] name of the strategy: its store's, and its share of the account's
  std::uint32_t pid;
  std::uint32_t flags;
  std::uint32_t resume_count;
  std::uint32_t epoch_count;
  std::uint32_t known_count;
  std::uint32_t claim_count;
  std::uint32_t position_count;
  std::uint32_t order_count;
};
static_assert(sizeof(AttachRequest) == 112);

inline constexpr std::uint8_t kVenueReplace = 1U << 0;     // trades with cancel-replace
inline constexpr std::uint8_t kVenueExecutions = 1U << 1;  // can replay executions

struct VenueInfo {
  std::uint8_t id;
  std::uint8_t flags;
  std::uint8_t reserved[6];
  char name[32];
  char md_path[128];
  char order_path[128];
  char outbound_path[128];
};
static_assert(sizeof(VenueInfo) == 424);

// The gateway's network threads block when idle (spin_mode = "adaptive"): the engine wakes them.
inline constexpr std::uint32_t kGatewayBlocks = 1U << 0;

// Followed by venue_count VenueInfo, then instrument_count Instrument (instrument_bytes each).
// An attached reply carries 2 + venue_count descriptors: the attachment's WakePage memfd, the
// gateway's WakePage memfd, then the reactor eventfd of each venue in id order.
struct AttachReply {
  Header hdr;
  std::int32_t status;  // 0: attached; otherwise `error` says why
  std::uint32_t attach_id;
  std::uint32_t venue_count;
  std::uint32_t instrument_count;
  std::uint32_t instrument_bytes;  // sizeof(Instrument) of the gateway's build
  std::uint32_t gateway_pid;
  std::uint32_t flags;
  std::uint16_t session_epoch;  // the epoch of this attachment's client order ids
  std::uint16_t reserved;
  // The most instruments the gateway's table holds ([engine] max_instruments): the strategy's has
  // room for as many, the instruments the gateway lists while it runs taking the same ids there.
  std::uint32_t instrument_room;
  char error[476];
};
static_assert(sizeof(AttachReply) == 528);

// Sleeping flags in a memfd page both processes map, each flag on its own cache line. Each
// attachment has a page for its engine's flag, which goes away with it; the gateway has one page
// for its network threads' flags, which every attachment maps.
struct WakePage {
  struct alignas(64) Line {
    SleepFlag flag;
  };
  Line engine;                 // the strategy's feed Waker (a shared futex)
  Line net[kMaxVenuesConfig];  // venue i's network thread is blocked in its reactor
};
inline constexpr std::size_t kWakePageBytes = 4096;
static_assert(sizeof(WakePage) <= kWakePageBytes);

// A zeroed WakePage in a new memfd (close-on-exec): the descriptor, or -1 with errno set.
[[nodiscard]] int create_wake_page() noexcept;
// Maps the page behind `fd` (MAP_SHARED); nullptr on failure. unmap_wake_page() undoes it.
[[nodiscard]] WakePage* map_wake_page(int fd) noexcept;
void unmap_wake_page(WakePage* page) noexcept;

// The producer's side of a blocked reactor: after publishing, take the consumer's flag and, if it
// was set, write 1 to its eventfd.
void wake_if_blocked(SleepFlag& flag, int eventfd) noexcept;

// One datagram with descriptors attached (SCM_RIGHTS). The bytes sent, or -1 with errno set.
ssize_t send_with_fds(int sock, const void* data, std::size_t len, std::span<const int> fds);
// One datagram and up to `max_fds` descriptors (close-on-exec); `*nfds` receives their count.
// The kernel closes descriptors beyond max_fds (MSG_CTRUNC).
ssize_t recv_with_fds(
    int sock, void* data, std::size_t len, int* fds, std::size_t max_fds, std::size_t* nfds);

// The largest attach reply and request, for the process's instrument capacity
// (core/capacity.hpp).
[[nodiscard]] inline std::size_t max_datagram() noexcept {
  return sizeof(AttachReply) + kMaxVenuesConfig * sizeof(VenueInfo) +
         max_instruments() * sizeof(Instrument);
}
[[nodiscard]] inline std::size_t max_request() noexcept {
  return sizeof(AttachRequest) + kMaxKnownExecIds * sizeof(ExecId) +
         max_instruments() * sizeof(InstrumentClaim) + max_instruments() * sizeof(PositionSeed) +
         kMaxVenuesConfig * sizeof(VenueResume) + kMaxPastEpochs * sizeof(std::uint16_t) +
         kMaxPastOrders * sizeof(PastOrder);
}
// Strategies attached to one gateway at once.
inline constexpr std::size_t kMaxAttachments = 16;

}  // namespace gw

// ---- the gateway ------------------------------------------------------------------------------

struct GatewayOptions {
  std::string socket_path;       // empty: <journal_dir>/<engine name>.gw
  std::int64_t duration_ns = 0;  // 0: until SIGINT/SIGTERM
  bool dry_run = false;
  bool clear_kill = false;  // remove the account's kill file before starting
  std::string status_path;  // empty: /dev/shm/fastmm-<engine name>.gw.status
  bool no_status = false;
  std::string control_path;  // empty: <attach socket>.ctl
  bool no_control = false;
  std::string program = "fastmm-gateway";
};

// <journal_dir>/<engine name>.gw
[[nodiscard]] std::string default_gateway_path(const Config& cfg);

// The gateway's control socket (fastmm-ctl --gateway <engine name>): commands one datagram each,
// on the same listener as fastmm-live's (live/control_socket.hpp), answered by the gateway's main
// thread. `pull` and `resume` send the attached strategies the engine's own ControlMsg
// (PullQuotes, ResumeQuotes) on their order rings, so their journals record it; `kill` trips the
// account's kill switch as [gateway] max_loss does (KillReason::GatewayOperator); `clear-kill`
// clears it and arms the loss budget again once no strategy is attached.
[[nodiscard]] std::string_view gateway_control_usage() noexcept;

// Runs the gateway until SIGINT/SIGTERM or the duration; returns the exit code (the kExit* codes
// of live/session.hpp). `cfg` must have its venue secrets resolved (resolve_venue_env).
int run_gateway(const Config& cfg, const GatewayOptions& opts);

// ---- the strategy's side ----------------------------------------------------------------------

struct GatewayVenue {
  VenueId id;
  std::string name;
  bool replace = false;
  bool executions = false;
  std::unique_ptr<ShmRing> md;
  std::unique_ptr<ShmRing> order;
  std::unique_ptr<ShmRing> outbound;
};

struct GatewayAttachRequest {
  std::string engine;
  // The instruments this strategy trades, (venue name, symbol). The gateway refuses the attach when
  // another attachment trades one of them, unless [gateway.shared] names it.
  std::vector<std::pair<std::string, std::string>> instruments;
  bool blocks = false;  // the engine runs with spin_mode = "adaptive"
  // Where each venue's execution replay starts, for a strategy that restores a position: the
  // venue's time and the trade ids its store holds from there on (store::Recovery::venue_resume).
  struct Resume {
    std::string venue;
    std::int64_t since_ms = 0;
    std::vector<std::string> known_exec_ids;
  };
  std::vector<Resume> resume;
  // The positions it restored from its store, (venue name, symbol, qty, avg price): the gateway
  // seeds its account with them (gw::PositionSeed).
  struct Position {
    std::string venue;
    std::string symbol;
    Qty qty;
    Price avg_px;
  };
  std::vector<Position> positions;
  // The session epochs of its earlier sessions (store::Recovery::session_epochs), for a strategy
  // that restores its position: executions of their orders are routed here.
  std::vector<std::uint16_t> past_epochs;
  // Its earlier sessions' orders that were not terminal at their last record, with the venue's id
  // of each (store::Recovery::past_orders): an execution the venue names by that id alone is its.
  struct PastOrder {
    std::string venue;
    std::string symbol;
    std::string venue_order_id;
    ClientOrderId cl_ord_id;
  };
  std::vector<PastOrder> past_orders;
};

// One attachment. The connection stays open for as long as this object lives; closing it (the
// destructor, or the process ending) is the detach.
class GatewayClient {
 public:
  // Connects to `path`, attaches and maps the rings. nullptr with the reason in `error`.
  [[nodiscard]] static std::unique_ptr<GatewayClient> attach(const std::string& path,
                                                             const GatewayAttachRequest& req,
                                                             std::string* error);
  GatewayClient(const GatewayClient&) = delete;
  GatewayClient& operator=(const GatewayClient&) = delete;
  ~GatewayClient();

  [[nodiscard]] const InstrumentTable& instruments() const noexcept { return instruments_; }
  // AttachReply::instrument_room.
  [[nodiscard]] std::size_t instrument_room() const noexcept { return instrument_room_; }
  [[nodiscard]] std::vector<GatewayVenue>& venues() noexcept { return venues_; }
  [[nodiscard]] std::uint32_t attach_id() const noexcept { return attach_id_; }
  // The session epoch the gateway gave this attachment: the engine's client order ids carry it.
  [[nodiscard]] std::uint16_t session_epoch() const noexcept { return epoch_; }
  // False once the gateway closed the connection (it exited or dropped this attachment). Never
  // blocks.
  [[nodiscard]] bool connected() noexcept;
  // Closes the connection (the detach). The wake pages and the eventfds stay until the destructor,
  // so the engine's feed Waker and the wake hook remain valid.
  void close() noexcept;

  // The engine's feed Waker lives here: Waker::share(engine_flag()) before the engine starts.
  [[nodiscard]] SleepFlag* engine_flag() noexcept { return &page_->engine.flag; }
  // The gateway's network threads block when idle: install wake_venue as LiveTransport's hook.
  [[nodiscard]] bool gateway_blocks() const noexcept { return gateway_blocks_; }
  // LiveTransport::WakeFn (ctx: this client): after the engine pushed into venue v's outbound
  // ring, writes the venue's eventfd if its network thread is blocked.
  static void wake_venue(void* ctx, VenueId v) noexcept;

 private:
  GatewayClient() = default;
  int fd_ = -1;
  std::uint32_t attach_id_ = 0;
  std::uint16_t epoch_ = 0;
  gw::WakePage* page_ = nullptr;         // this attachment's: its engine's flag
  gw::WakePage* net_page_ = nullptr;     // the gateway's: its network threads' flags
  int wake_fds_[kMaxVenuesConfig] = {};  // [0, wake_count_)
  std::size_t wake_count_ = 0;
  bool gateway_blocks_ = false;
  std::size_t instrument_room_ = 0;
  InstrumentTable instruments_;
  std::vector<GatewayVenue> venues_;
};

}  // namespace fastmm::live
