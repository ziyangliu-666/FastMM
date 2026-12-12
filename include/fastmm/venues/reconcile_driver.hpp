#pragma once
// ReconcileDriver: the open-order snapshot every exchange connector sends the engine
// (ReconcileMsg Begin / OpenOrder* / Position* / End), written once. It owns when a snapshot is
// taken and what it says; the connector owns how the venue is asked and how its rows read.
//
// What the driver does:
//   * one snapshot at a time. A request while one is being fetched is served by another one
//     straight after it; a request while the execution replay before it runs is served by the
//     snapshot that replay releases (the watermark is taken when the snapshot is asked for, so
//     it covers that request too).
//   * the execution replay first (ReconcileHooks::replay_executions), and kExecutionsExact on the
//     Begin when it was complete.
//   * the sent watermark (SentWatermark::value) taken when the snapshot is asked for, after the
//     replay: every order the venue answered before that moment is in the snapshot or over, and
//     an order sent and answered while the replay ran is judged by it too. Taken when the
//     reconciliation was requested instead, those orders would wait for the next snapshot.
//   * the start-up sweep (sweep()): the first snapshot of a session carries an empty watermark,
//     so it says nothing about this session's own orders (one sent before the channel came up can
//     still be in flight) and only finds the orders nobody holds, which the engine cancels.
//   * a failed snapshot is asked again after kRetryNs; one that never answers is abandoned after
//     kFetchTimeoutNs; the generation moves on at every abandon, so a late reply is ignored.
//   * the shadow sweep: an order the connector keeps a shadow for that the snapshot does not name
//     and that was answered before the snapshot was asked for is over; its terminal event was lost
//     (typically with a connection). Without it the fixed-size shadow tables leak. "Before" is by
//     the connector's send sequence (SentWatermark::Mark::seq), not by client order id: behind
//     fastmm-gateway several engines' ids share the connector and are not in send order.
//   * nothing while closed: disconnect() closes the driver first, so a reply aborted by the
//     shutdown cannot start another request.
//   * the balance leg: after every snapshot it has emitted, the account's balances
//     (ReconcileHooks::fetch_balances), sent as one BalanceMsg snapshot (kSnapshot, the last one
//     kSnapshotEnd) of the assets the engine keeps (VenueAssets). request_balances() asks for the
//     balances alone, at most once per kBalanceIntervalNs (a venue without a balance stream after
//     its fills). A failed or unanswered fetch is asked again after kRetryNs. It never holds up
//     the order snapshot, and a venue without one (fetch_balances() false) sends none.
//
// Reactor thread only. Nothing here runs per order or per market-data message; the row buffers
// are reserved up front.
#include "fastmm/core/messages.hpp"
#include "fastmm/core/strong_id.hpp"
#include "fastmm/venues/balances.hpp"
#include "fastmm/venues/event_sink.hpp"
#include "fastmm/venues/order_commands.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fastmm::venues {

// An order shadow as the sweep sees it.
struct SentShadow {
  ClientOrderId id;
  std::uint64_t seq = 0;  // SentWatermark send sequence of its New or Replace
};

// Every connector keeps its order shadows (what it needs to amend, cancel and map the replies and
// fills of an order it sent) in a fixed table of kShadowSlots. An order it cannot record is not
// sent: it goes back to the engine as RejectReason::OrderTableFull, counted here and logged when
// such an episode starts and when it ends. Sent untracked, its replies would carry no instrument
// and a replace or amend of it would be refused as unknown; a USD-M modify without a shadow for
// its new id would leave the venue's later fills booked to the order it replaced, and a Deribit
// order without one reports its first partial fill as the whole order.
//
// Size: the table holds the orders working at the venue plus the replaces in flight, over every
// engine behind the connector; the shadow sweep keeps it to that. One engine has at most
// [engine] order_slots (4096 by default) working orders, and the venues cap open orders per symbol
// at 200 to 500.
inline constexpr std::size_t kShadowSlots = 8192;

class ShadowOverflow {
 public:
  // An order the table had no room for (`size` entries now).
  void refused(std::string_view venue, std::size_t size);
  // The housekeeping timer: the episode is over once the table has room again.
  void check(std::string_view venue, std::size_t size, std::size_t max_size);
  [[nodiscard]] std::uint64_t count() const noexcept { return count_; }

 private:
  std::uint64_t count_ = 0;
  std::uint64_t episode_start_ = 0;  // count_ when the episode began
  bool full_ = false;
};

// What a connector provides. fetch_snapshot() is asynchronous: rows go into the driver's buffers
// (ReconcileDriver::add_order / add_position) and the fetch ends with
// ReconcileDriver::fetched(generation, ok) exactly once, unless the driver moved on
// (ReconcileDriver::current() is false for its generation, and the rows must not be touched).
class ReconcileHooks {
 public:
  // Asks the venue for its open orders (and positions) for `generation`. False: nothing could be
  // sent (no transport now); the driver retries.
  virtual bool fetch_snapshot(std::uint64_t generation) = 0;
  // Asks the venue for the account's balances for `generation`: rows go into
  // ReconcileDriver::add_balance and the fetch ends with ReconcileDriver::balances_fetched()
  // exactly once, unless the driver moved on (balances_current() false). False: nothing was asked
  // (the venue has no balance query, or no transport now).
  virtual bool fetch_balances(std::uint64_t /*generation*/) { return false; }
  // Starts the execution replay, or joins the one running. True: the snapshot waits for
  // ReconcileDriver::replay_done(). False: none can run, the snapshot goes now, not exact.
  virtual bool replay_executions() { return false; }
  // The order shadows the connector keeps, each with the send sequence it was stamped with
  // (SentWatermark::last_seq() when its New or Replace went out), and dropping one.
  virtual void shadow_ids(std::vector<SentShadow>& out) = 0;
  virtual void drop_shadow(ClientOrderId id) = 0;

 protected:
  ~ReconcileHooks() = default;
};

class ReconcileDriver;

// What ReconcileDriver::cancel_all_sent() returns and its answer hands back: the driver's
// open()/close() cycle the request was counted in. An answer from an earlier cycle (a reply that
// comes after a reconnect) counts for nothing.
struct CancelAllTicket {
  std::uint64_t epoch = 0;
};

// Answers one ReconcileDriver::cancel_all_sent() request when it goes out of scope, so every way
// out of a reply handler counts it. A handler that sends more requests of the same cancel-all
// (read the open orders, then cancel them) counts those first, and the snapshot waits for them.
class CancelAllAnswer {
 public:
  CancelAllAnswer(ReconcileDriver& d, CancelAllTicket t) noexcept : d_(d), t_(t) {}
  CancelAllAnswer(const CancelAllAnswer&) = delete;
  CancelAllAnswer& operator=(const CancelAllAnswer&) = delete;
  ~CancelAllAnswer();

 private:
  ReconcileDriver& d_;
  CancelAllTicket t_;
};

class ReconcileDriver {
 public:
  static constexpr std::int64_t kRetryNs = 5'000'000'000;
  static constexpr std::int64_t kFetchTimeoutNs = 60'000'000'000;
  static constexpr std::int64_t kBalanceIntervalNs = 1'000'000'000;

  ReconcileDriver(ReconcileHooks& hooks, SentWatermark& sent);

  // `instruments`: the assets the balance leg forwards are their base and quote on `venue`, or on
  // `instruments_venue` where the account is a pool member of that venue.
  void attach(std::string_view name,
              VenueId venue,
              EventSink* sink,
              const InstrumentTable* instruments = nullptr,
              VenueId instruments_venue = {});
  // connect(): requests are served from now on, when `enabled` (not a dry run, keys usable).
  void open(bool enabled) noexcept;
  // disconnect(): everything in progress is dropped and nothing is asked until open().
  void close() noexcept;
  // Between open(true) and close(): request() and sweep() do something.
  [[nodiscard]] bool enabled() const noexcept { return open_; }

  // A reconciliation (reconnect, the engine's ControlCommand::Reconcile, an order whose fate is
  // unknown).
  void request();
  // The start-up sweep: a snapshot with an empty watermark. Any other request pending with it
  // turns it into an ordinary one, which finds the orders nobody holds as well.
  void sweep();
  // A cancel-all the connector sends on its own (Venue::cancel_all's asynchronous form, on the loss
  // of the order channel) went out as `n` requests. Once the last of them is answered, however it
  // went, the open orders are read again (request()): an order the venue took out then ends in the
  // engine at once, not at the next reconnect, and the engine stops working around it (self-trade
  // checks, quote slots). A connector whose reply names the orders emits their cancel acks itself
  // as each reply comes; the snapshot is then what covers the orders no reply named. Count a
  // request before handing it over, and answer it at once if it was not queued: a write that fails
  // at once calls back before request() returns. The answer carries the ticket the count returned:
  // close() starts the count again, and a reply to a request from before it is not counted.
  [[nodiscard]] CancelAllTicket cancel_all_sent(std::uint32_t n = 1) noexcept {
    cancel_all_left_ += n;
    return CancelAllTicket{cancel_all_epoch_};
  }
  void cancel_all_answered(CancelAllTicket t);
  [[nodiscard]] std::uint32_t cancel_all_outstanding() const noexcept { return cancel_all_left_; }
  // The replay replay_executions() started or joined is over; `complete` when it covered
  // everything since its start.
  void replay_done(bool complete);
  // The transport the fetch in progress went out on is gone: it is abandoned and asked again.
  void transport_lost();

  // Rows of the snapshot being fetched; valid between fetch_snapshot() and fetched().
  [[nodiscard]] bool current(std::uint64_t generation) const noexcept {
    return in_flight_ && generation == generation_;
  }
  // An OpenOrder row with its header set; the connector fills the rest.
  ReconcileMsg& add_order(InstrumentId instrument);
  void add_position(InstrumentId instrument, Qty qty, Price avg_px);
  // The fetch for `generation` is over: `ok` emits the snapshot, otherwise it is asked again after
  // kRetryNs. Ignored for a generation the driver moved on from.
  void fetched(std::uint64_t generation, bool ok);

  // ---- balance leg ----------------------------------------------------------------------------
  // The balances alone, now or once kBalanceIntervalNs has passed since the last fetch started.
  void request_balances();
  [[nodiscard]] bool balances_current(std::uint64_t generation) const noexcept {
    return bal_in_flight_ && generation == bal_generation_;
  }
  // One asset of the fetch in progress; an asset the engine does not keep is skipped. `flags`:
  // BalanceMsg::kAccount for the account-wide margin row.
  void add_balance(std::string_view asset, const BalanceFields& f, std::uint8_t flags = 0);
  // The balance fetch for `generation` is over: `ok` emits the rows as one snapshot stamped with
  // the venue's time `venue_ms` (Unix ms; 0: unknown), otherwise it is asked again after kRetryNs.
  void balances_fetched(std::uint64_t generation, bool ok, std::int64_t venue_ms);
  [[nodiscard]] const VenueAssets& assets() const noexcept { return assets_; }
  [[nodiscard]] std::uint64_t balance_snapshots() const noexcept { return bal_snapshots_; }
  [[nodiscard]] std::uint64_t balance_failures() const noexcept { return bal_failures_; }

  // The housekeeping timer: retries and fetch timeouts.
  void on_timer(std::int64_t now_ns);

  // A snapshot is being fetched or waits for its replay (position checks hold off meanwhile).
  [[nodiscard]] bool busy() const noexcept { return in_flight_ || waiting_replay_; }
  [[nodiscard]] bool retry_pending() const noexcept { return retry_at_ns_ != 0; }
  [[nodiscard]] std::uint64_t snapshots() const noexcept { return snapshots_; }
  [[nodiscard]] std::uint64_t failures() const noexcept { return failures_; }
  [[nodiscard]] std::uint64_t shadows_swept() const noexcept { return shadows_swept_; }

 private:
  // What is wanted, weakest first: a merge keeps the stronger.
  enum class Want : std::uint8_t { None = 0, Sweep = 1, Full = 2 };

  void want(Want w);
  void start();
  void fetch();
  void fail(std::string_view why);
  void emit();
  void sweep_shadows();
  void start_balances();
  void fail_balances(std::string_view why);

  ReconcileHooks& hooks_;
  SentWatermark& sent_;
  std::string name_;
  VenueId venue_{};
  EventSink* sink_ = nullptr;
  bool open_ = false;
  bool waiting_replay_ = false;   // replay_executions() started; the snapshot waits for it
  bool in_flight_ = false;        // fetch_snapshot() sent, fetched() not yet
  bool exact_ = false;            // kExecutionsExact for the snapshot in progress
  Want pending_ = Want::None;     // asked for, not started yet
  Want running_ = Want::None;     // the one in progress (replay or fetch)
  Want retry_want_ = Want::None;  // what the retry asks for
  std::uint64_t generation_ = 0;
  std::uint32_t cancel_all_left_ = 0;   // cancel_all_sent() requests not answered yet
  std::uint64_t cancel_all_epoch_ = 0;  // close() moves it on: older tickets are not counted
  std::int64_t fetch_started_ns_ = 0;
  std::int64_t retry_at_ns_ = 0;  // 0: none
  SentWatermark::Mark watermark_{};
  std::uint64_t snapshots_ = 0;
  std::uint64_t failures_ = 0;
  std::uint64_t shadows_swept_ = 0;
  std::vector<ReconcileMsg> orders_;
  std::vector<ReconcileMsg> positions_;
  std::vector<ClientOrderId> named_;  // the snapshot's client order ids, sorted
  std::vector<SentShadow> shadows_;   // shadow_ids() scratch

  VenueAssets assets_;
  bool bal_in_flight_ = false;
  bool bal_pending_ = false;  // asked for while one was in flight or too soon after the last
  std::uint64_t bal_generation_ = 0;
  std::int64_t bal_started_ns_ = 0;
  std::int64_t bal_retry_at_ns_ = 0;  // 0: none
  std::uint64_t bal_snapshots_ = 0;
  std::uint64_t bal_failures_ = 0;
  std::vector<BalanceMsg> balances_;
};

inline CancelAllAnswer::~CancelAllAnswer() {
  d_.cancel_all_answered(t_);
}

}  // namespace fastmm::venues
