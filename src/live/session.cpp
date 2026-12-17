#include "fastmm/live/session.hpp"

#include "fastmm/backtest/journal_follower.hpp"
#include "fastmm/config/env_subst.hpp"
#include "fastmm/core/host_tuning.hpp"
#include "fastmm/core/journal.hpp"
#include "fastmm/core/journal_archive.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/msg_ring.hpp"
#include "fastmm/core/oms.hpp"
#include "fastmm/core/risk.hpp"
#include "fastmm/core/seqlock.hpp"
#include "fastmm/core/session_state.hpp"
#include "fastmm/core/status_segment.hpp"
#include "fastmm/core/thread_utils.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/core/transport.hpp"
#include "fastmm/live/control_socket.hpp"
#include "fastmm/live/fill_auditor.hpp"
#include "fastmm/live/gateway.hpp"
#include "fastmm/live/input_reader.hpp"
#include "fastmm/live/instance_lock.hpp"
#include "fastmm/live/live_backend.hpp"
#include "fastmm/live/planned_end.hpp"
#include "fastmm/live/restart_check.hpp"
#include "fastmm/live/sd_notify.hpp"
#include "fastmm/live/sentinel.hpp"
#include "fastmm/live/shutdown_guard.hpp"
#include "fastmm/live/thread_affinity.hpp"
#include "fastmm/live/treasury_thread.hpp"
#include "fastmm/live/venue_slot.hpp"
#include "fastmm/net/reactor.hpp"
#include "fastmm/store/registry.hpp"
#include "fastmm/store/store_thread.hpp"
#include "fastmm/strategies/ab_test.hpp"
#include "fastmm/strategies/param_overrides.hpp"
#include "fastmm/strategies/param_publisher.hpp"
#include "fastmm/strategies/registry.hpp"
#include "fastmm/venues/event_sink.hpp"
#include "fastmm/venues/registry.hpp"
#include "fastmm/venues/symbology.hpp"
#include "fastmm/version.hpp"

#include <fmt/format.h>

#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

extern char** environ;

namespace fastmm::live {

namespace {

// Bytes from the state file written with another state_version than the strategy's: the message
// that refuses them; empty when they are the strategy's (or there are none).
std::string state_version_error(const IEngineRunner& runner,
                                const std::string& path,
                                std::size_t bytes,
                                std::uint32_t version) {
  if (!runner.keeps_state() || bytes == 0 || version == runner.strategy_state_version()) return {};
  return fmt::format(
      "the state file {} has state_version {} of {}; this build restores version {} (move the "
      "file aside to start fresh)",
      path,
      version,
      runner.strategy_name(),
      runner.strategy_state_version());
}

// --takeover's request to the session holding the lock. With `keep` ([engine] succession =
// "adopt") it asks the session to leave its orders resting for this one to adopt; a session from
// before `handoff keep` refuses the argument, and is asked plainly. The reply without its line end.
ControlReply ask_handoff(const std::string& ctl_path, bool keep, std::string& reply) {
  ControlReply r = control_request(ctl_path, keep ? "handoff keep" : "handoff", 5000, reply);
  if (keep && r == ControlReply::Answered && reply.find("takes no arguments") != std::string::npos)
    r = control_request(ctl_path, "handoff", 5000, reply);
  while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r')) reply.pop_back();
  return r;
}

// Why the control loop ended.
enum class StopReason : std::uint8_t {
  None,          // still running
  Duration,      // --duration elapsed
  Signal,        // SIGINT, SIGTERM
  RingOverflow,  // a venue's order ring overflowed
  Killed,        // the engine tripped the kill switch itself, [engine] on_kill = "exit"
  SlowTier,      // LiveOptions::watchdog named a cause
  NotInline,     // the runner cannot run inline (threading = "single")
  Journal,       // the journal cannot be written
  Stop,          // the control socket's `stop`
  GatewayGone,   // the gateway closed the attachment
  Handoff,       // the control socket's `handoff`
  Standby,       // a warm standby that gave up or could not take over (standby_rc)
  Stalled,       // the engine thread stalled ([engine] stall_ms)
};

// As the "shutting down (...)" line gives it.
std::string_view to_string(StopReason r) noexcept {
  switch (r) {
    case StopReason::None:
      return "running";
    case StopReason::Duration:
      return "duration elapsed";
    case StopReason::Signal:
      return "signal";
    case StopReason::RingOverflow:
      return "order ring overflow";
    case StopReason::Killed:
      return "kill switch";
    case StopReason::SlowTier:
      return "slow tier failed";
    case StopReason::NotInline:
      return "the engine could not run inline";
    case StopReason::Journal:
      return "the journal cannot be written";
    case StopReason::Stop:
      return "control socket: stop";
    case StopReason::GatewayGone:
      return "the gateway went away";
    case StopReason::Handoff:
      return "control socket: handoff";
    case StopReason::Standby:
      return "the standby did not take over";
    case StopReason::Stalled:
      return "engine stalled";
  }
  return "?";
}

// Somebody asked for the stop: no emergency.
bool planned_stop(StopReason r) noexcept {
  return r == StopReason::Duration || r == StopReason::Signal || r == StopReason::Stop ||
         r == StopReason::Handoff;
}

// The exit code when every venue's cancel_all succeeded (kExitRuntime when one failed).
int exit_code(StopReason r, int standby_rc) noexcept {
  if (r == StopReason::Killed) return kExitKilled;
  if (r == StopReason::SlowTier) return kExitSlowTier;
  if (r == StopReason::Standby) return standby_rc;
  return planned_stop(r) ? kExitOk : kExitRuntime;
}

// How often a session without its sentinel's lease says so.
constexpr std::int64_t kLeaseReminderNs = 10'000'000'000;
// The shutdown's venue cancel-all waits this long at most for the engine to take the kill switch.
constexpr std::int64_t kKillTakenWaitNs = 2'000'000'000;
// After the cancel-all, the engine runs on until the venues have confirmed every cancel and
// acknowledged (and so let it cancel) every order still in flight, this long at most.
constexpr std::int64_t kSettleWaitNs = 1'000'000'000;
// A session handing its orders over (`handoff keep`) waits this long at most for the orders still
// in flight to be acknowledged before it stops its engine.
constexpr std::int64_t kHandoverSettleWaitNs = 1'000'000'000;
// ... and asks its successor this often whether it has settled them.
constexpr std::int64_t kSuccessionPollNs = 20'000'000;
// [engine] standby_follow: a warm standby asks the running session for its journal this often
// until it answers, and at its take-over waits this long at most for the replay to reach the end
// of the journal (only when it had caught up with the writer: one still catching up is not
// waited for).
constexpr std::int64_t kFollowAskNs = 1'000'000'000;
constexpr std::int64_t kFollowEndWaitNs = 2'000'000'000;
// [engine] stall_ms counts the control loop's turns while the engine's heartbeat stands still, each
// for at most this long: a host that stopped the whole process (a VM paused, SIGSTOP) stopped the
// engine and this thread alike, and the engine is not to blame for it.
constexpr std::int64_t kStallTurnCapNs = 100'000'000;

// Idle states slower to leave than this are named at start when no cpu_dma_latency request is
// held. C1 and C1E take a few microseconds; C6 in a cloud VM took 110 us to wake a blocked thread.
constexpr int kSlowIdleExitUs = 20;

// Set by the signal handler, read by the thread that runs the session, which need not be the one
// the signal lands on: an atomic, lock-free so the handler may store it.
std::atomic<int> g_signal{0};
static_assert(std::atomic<int>::is_always_lock_free);
std::atomic<int> g_hup{0};  // SIGHUP: clear the kill switch and resume quoting
std::atomic<std::int64_t> g_first_signal_ns{0};
std::atomic<ShutdownWatchdog*> g_watchdog{nullptr};
static_assert(std::atomic<std::int64_t>::is_always_lock_free);
extern "C" void on_signal(int sig) {
  if (sig == SIGUSR1) {  // log rotation: the sink reopens [logging] file
    Logger::instance().request_reopen();
    return;
  }
  if (sig == SIGHUP) {
    g_hup = 1;
    signal_wake();
    return;
  }
  const std::int64_t now = monotonic_ns();
  const std::int64_t first = g_first_signal_ns.load(std::memory_order_relaxed);
  if (g_signal != 0 && second_signal_forces_exit(first, now))
    force_exit("second stop signal while shutting down: exiting without waiting for cancel_all");
  if (first == 0) g_first_signal_ns.store(now, std::memory_order_relaxed);
  if (ShutdownWatchdog* w = g_watchdog.load(std::memory_order_acquire)) w->stop_requested(now);
  g_signal = sig;
  signal_wake();
}

struct sigaction g_old_int {};
struct sigaction g_old_term {};
struct sigaction g_old_hup {};
struct sigaction g_old_usr1 {};
std::atomic<bool> g_handlers_installed{false};

void install_signal_handlers() {
  // Each session starts without a pending stop: a process can run several sessions (tests).
  g_signal = 0;
  g_hup = 0;
  g_first_signal_ns.store(0);
  static_cast<void>(signal_wake_fd());  // made before the handler can write it
  signal_wake_drain();                  // a wake-up an earlier session left behind
  struct sigaction sa {};
  sa.sa_handler = &on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, &g_old_int);
  sigaction(SIGTERM, &sa, &g_old_term);
  sigaction(SIGHUP, &sa, &g_old_hup);
  sigaction(SIGUSR1, &sa, &g_old_usr1);
  g_handlers_installed.store(true);
}

// Restores the previous handlers when the session returns (a Python process gets its
// KeyboardInterrupt back).
struct SignalGuard {
  SignalGuard() { install_signal_handlers(); }
  SignalGuard(const SignalGuard&) = delete;
  SignalGuard& operator=(const SignalGuard&) = delete;
  SignalGuard(SignalGuard&&) = delete;
  SignalGuard& operator=(SignalGuard&&) = delete;
  ~SignalGuard() { restore_signal_handlers(); }
};

// Run-to-completion ([engine] threading = "single"): the engine thread runs the venue's network
// loop between engine steps (inline_poll). Market data reaches the engine as soon as the venue
// commits it to the md ring (inline_drain, the md sink's drain hook), and the engine's orders go
// straight to Venue::send_now (send_direct): no event crosses a thread between the packet read and
// the order write. The rings stay as same-thread FIFOs: order events, control messages and events
// the venue emits while the engine is running (a refused order) wait for the next step.
struct Inline {
  VenueSlot* slot = nullptr;
  IEngineRunner* runner = nullptr;
  bool active = false;  // between the engine's start and finish
  std::size_t drained = 0;
  std::atomic<bool> unsupported{false};
};

void inline_drain(void* ctx) noexcept {
  auto* in = static_cast<Inline*>(ctx);
  if (in->active) in->drained += in->runner->drain();
}

std::size_t inline_poll(void* ctx) noexcept {
  auto* in = static_cast<Inline*>(ctx);
  in->active = true;  // the engine has started
  in->drained = 0;
  VenueSlot& s = *in->slot;
  const int io = s.reactor->run_once(0);
  s.venue->poll();
  return static_cast<std::size_t>(io > 0 ? io : 0) + in->drained;
}

// Venue::send_now writes every message or refuses it through the order sink.
std::size_t send_direct(void* ctx, std::span<const EventHeader* const> batch) noexcept {
  static_cast<venues::Venue*>(ctx)->send_now(batch);
  return batch.size();
}

void inline_loop(Inline& in, int cpu) {
  VenueSlot& s = *in.slot;
  set_thread_name("fm-engine");
  pin_to_cpu(cpu);
  Logger::instance().attach_current_thread();
  s.venue->connect(*s.reactor);
  connect_md_copies(s);
  if (!in.runner->run_inline(&inline_poll, &in)) {
    FASTMM_LOG_ERROR("the strategy's runner cannot run inline ([engine] threading = \"single\")");
    in.unsupported.store(true);
  }
  // The engine has finished: nothing reaches it any more. Let the cancels it sent go out.
  in.active = false;
  s.md_sink.set_drain_hook(nullptr, nullptr, false);
  s.order_sink.set_drain_hook(nullptr, nullptr, false);
  for (int i = 0; i < 20; ++i) s.reactor->run_once(5);
  disconnect_md_copies(s);
  s.venue->disconnect();
  s.reactor->run_once(0);
}

// [engine] rt_priority / net_rt_priority: a refusal leaves the thread on the default scheduler.
void set_rt_priority(std::thread& t, std::string_view name, std::string_view key, int priority) {
  if (priority == 0) return;
  if (const int err = set_fifo_priority(t.native_handle(), priority); err != 0) {
    FASTMM_LOG_WARN("{}: SCHED_FIFO {} for {} refused: {} (needs CAP_SYS_NICE or LimitRTPRIO)",
                    key,
                    priority,
                    name,
                    std::strerror(err));
  } else {
    FASTMM_LOG_INFO("{}: {} runs SCHED_FIFO at priority {}", key, name, priority);
  }
}

// The start-up topology check (host_tuning.hpp topology_report): where the engine and network
// threads sit on the physical cores, and what the spin mode costs there. Read only.
void log_topology(const Config& cfg, bool single, const VenueSlots& slots) {
  TopologyInput in;
  in.hot.push_back({"engine", cfg.engine.cpu});
  if (!single) {
    // One hot thread per network thread: venues that share one are named together.
    for (const std::vector<std::size_t>& g : net_groups(cfg.engine.cpu,
                                                        cfg.engine.net_cpus,
                                                        slots.size(),
                                                        cfg.spin_mode(),
                                                        cfg.engine.net_spin_dedicated)) {
      const int cpu = g.front() < cfg.engine.net_cpus.size() ? cfg.engine.net_cpus[g.front()] : -1;
      std::string name;
      for (const std::size_t i : g) {
        name += (name.empty() ? "net " : " + net ") + std::to_string(i) + " (" +
                std::string(slots[i]->venue->name()) + ")";
      }
      in.hot.push_back({std::move(name), cpu});
    }
  }
  in.cores = cpu_cores();
  cpu_set_t mask;
  CPU_ZERO(&mask);
  if (sched_getaffinity(0, sizeof mask, &mask) == 0) {
    for (int c = 0; c < CPU_SETSIZE; ++c) {
      if (CPU_ISSET(static_cast<std::size_t>(c), &mask)) in.process_cpus.push_back(c);
    }
  }
  in.busy = cfg.spin_mode() == SpinMode::Busy;
  in.net_spin_dedicated = cfg.engine.net_spin_dedicated;
  // A log argument holds kLogMaxStrBytes: a line goes out in pieces of that size, up to 8.
  for (const TopologyLine& l : topology_report(in)) {
    std::array<std::string_view, 8> part{};
    const std::string_view text(l.text);
    for (std::size_t i = 0; i < part.size() && i * kLogMaxStrBytes < text.size(); ++i)
      part[i] = text.substr(i * kLogMaxStrBytes, kLogMaxStrBytes);
    if (l.warn) {
      FASTMM_LOG_WARN("topology: {}{}{}{}{}{}{}{}",
                      part[0],
                      part[1],
                      part[2],
                      part[3],
                      part[4],
                      part[5],
                      part[6],
                      part[7]);
    } else {
      FASTMM_LOG_INFO("topology: {}{}{}{}{}{}{}{}",
                      part[0],
                      part[1],
                      part[2],
                      part[3],
                      part[4],
                      part[5],
                      part[6],
                      part[7]);
    }
  }
}

// [engine] log_irq_affinity: read only, and nothing it cannot read stops the session.
void log_irq_affinity(const Config& cfg, bool single) {
  std::vector<NicIrqs> nics;
  try {
    nics = nic_irqs();
  } catch (const std::exception& e) {
    FASTMM_LOG_WARN("irq affinity: cannot read the interrupts: {}", std::string_view(e.what()));
    return;
  }
  if (nics.empty()) FASTMM_LOG_INFO("irq affinity: no network interface backed by a device");
  // Single: the engine thread runs the network loop and net_cpus is ignored.
  const std::span<const int> net_cpus =
      single ? std::span<const int>{} : std::span<const int>(cfg.engine.net_cpus);
  for (const IrqReportLine& l : irq_affinity_report(nics, cfg.engine.cpu, net_cpus)) {
    if (l.irq < 0) {
      FASTMM_LOG_INFO("irq affinity: {}: no queue interrupt found", std::string_view(l.iface));
    } else if (l.engine) {
      FASTMM_LOG_WARN("irq affinity: {} irq {} {} -> CPUs {} ({}): it interrupts the engine's core",
                      std::string_view(l.iface),
                      l.irq,
                      std::string_view(l.name),
                      std::string_view(l.cpus),
                      std::string_view(l.pinned));
    } else {
      FASTMM_LOG_INFO(
          "irq affinity: {} irq {} {} -> CPUs {} ({})",
          std::string_view(l.iface),
          l.irq,
          std::string_view(l.name),
          std::string_view(l.cpus),
          l.pinned.empty() ? std::string_view("no pinned thread") : std::string_view(l.pinned));
    }
  }
  for (const NicIrqs& nic : nics) {
    const std::string w = coalesce_warning(nic.iface, nic_coalesce(nic.iface));
    // A log argument holds kLogMaxStrBytes: the line goes out in pieces of that size.
    std::array<std::string_view, 4> part{};
    for (std::size_t i = 0; i < part.size() && i * kLogMaxStrBytes < w.size(); ++i)
      part[i] = std::string_view(w).substr(i * kLogMaxStrBytes, kLogMaxStrBytes);
    if (!w.empty()) FASTMM_LOG_WARN("irq affinity: {}{}{}{}", part[0], part[1], part[2], part[3]);
  }
}

bool push_control(MsgRing& ring,
                  ControlCommand cmd,
                  VenueId venue = VenueId::invalid(),
                  std::uint64_t arg = 0) {
  ControlMsg m{};
  init_header(m, EventType::Control, InstrumentId{}, venue);
  m.command = cmd;
  m.arg = arg;
  m.hdr.recv_ts = wall_now();
  return ring.try_push(&m, m.hdr.len);
}

// "76990.12 x 0.0003", "+2" more resting orders on the side; "-" when none rests.
std::string paper_side(const Level& best, std::uint32_t orders) {
  if (orders == 0) return "-";
  char px[kMaxDecimalChars];
  char qty[kMaxDecimalChars];
  std::string s(px, best.price.to_decimal(px));
  s += " x ";
  s.append(qty, best.qty.to_decimal(qty));
  if (orders > 1) s += fmt::format(" +{}", orders - 1);
  return s;
}

// A dry run's paper orders (live/paper_venue.hpp): one line per instrument with what rests and
// what the engine would have sent so far.
void log_paper_quotes(const VenueSlots& slots, const InstrumentTable& instruments) {
  for (const auto& s : slots) {
    if (s->paper == nullptr) continue;
    for (const PaperQuotes& q : s->paper->quotes()) {
      if (!instruments.contains(q.instrument)) continue;
      FASTMM_LOG_INFO("[{}] dry run {}: bid {} ask {} would send new={} cancel={} replace={}",
                      s->venue->name(),
                      instruments.get(q.instrument).symbol,
                      paper_side(q.bid, q.bid_orders),
                      paper_side(q.ask, q.ask_orders),
                      q.news,
                      q.cancels,
                      q.replaces);
    }
  }
}

// Long-baseline recalibration on the calling (main) thread: logs how far the previous mapping had
// drifted and any host wall-clock step, then publishes; the engine's and the venues' clocks pick it
// up themselves.
void recalibrate_tsc(TscCalibrator& calibrator,
                     Seqlocked<TscCalibration>& pub,
                     TscCalibration& last) {
  const TscRecalibration r = calibrator.update();
  if (!r.ok) {
    FASTMM_LOG_WARN("TSC recalibration skipped (no TSC mapping or baseline too short)");
    return;
  }
  if (r.host_step_ns > 1'000'000 || r.host_step_ns < -1'000'000) {
    FASTMM_LOG_WARN(
        "host wall clock stepped by {} ns relative to CLOCK_MONOTONIC_RAW within {:.1f} s; the "
        "engine clock follows it",
        r.host_step_ns,
        r.elapsed_s);
  }
  const double drift_ppm =
      r.elapsed_s > 0 ? static_cast<double>(r.drift_ns - r.host_step_ns) / r.elapsed_s / 1e3 : 0.0;
  FASTMM_LOG_INFO(
      "tsc recalibrated: drift {} ns over {:.1f} s ({:.3f} ppm excluding host steps), rate change "
      "{:.3f} ppm, {:.6f} GHz",
      r.drift_ns,
      r.elapsed_s,
      drift_ppm,
      r.rate_change_ppm,
      r.calibration.ghz);
  pub.store(r.calibration);
  last = r.calibration;
}

// Log lines carry at most kLogMaxStrBytes of a string argument, so a long breakdown is split over
// several lines with the same prefix, cut between reasons.
void log_reject_breakdown(std::string_view kind, const RejectCounts& c) {
  std::string line;
  const auto emit = [&] {
    if (!line.empty())
      FASTMM_LOG_INFO("fastmm-live: {} by reason: {}", kind, std::string_view(line));
    line.clear();
  };
  for (const auto& [reason, count] : nonzero_rejects(c)) {
    std::string item = std::string(to_string(reason)) + " " + std::to_string(count);
    if (!line.empty() && line.size() + 2 + item.size() > kLogMaxStrBytes) emit();
    line += line.empty() ? item : ", " + item;
  }
  emit();
}

std::string host_name() {
  char buf[HOST_NAME_MAX + 1] = {};
  if (::gethostname(buf, sizeof buf - 1) != 0) return {};
  return buf;
}

// What the previous session of this engine left behind. Logged before this one starts, so an
// operator sees the open orders, the last position and the cumulative PnL without a query.
//
// It is what FastMM recorded, not what the venue holds: FastMM does not fetch execution history
// from a venue at start-up, so a fill that happened while the process was down is missing until
// the venue's reconciliation snapshot arrives (docs/reference/storage.md).
// The store's summary of the engine's newest session, read-only; nothing without a store or a
// session in it.
std::optional<store::Recovery> read_recovery(const Config& cfg) {
  const std::string backend_name = store::configured_backend(cfg.storage);
  if (backend_name == store::kNoBackend) return std::nullopt;
  store::register_builtin_backends();
  auto reader = store::StoreRegistry::instance().make_reader(backend_name);
  if (reader == nullptr) return std::nullopt;
  store::BackendOptions opts;
  opts.config = &cfg.storage;
  opts.engine_name = cfg.engine.name;
  opts.default_dir = cfg.engine.journal_dir;
  opts.read_only = true;
  if (auto r = reader->open(opts); !r) return std::nullopt;  // no store yet: the first session
  store::QueryFilter f;
  f.engine = cfg.engine.name;
  auto rec = reader->recovery(f);
  if (!rec || !rec->found) return std::nullopt;
  return std::move(*rec);
}

std::optional<store::Recovery> log_previous_session(const Config& cfg) {
  auto rec = read_recovery(cfg);
  if (!rec) return std::nullopt;
  const store::Recovery& p = *rec;
  FASTMM_LOG_WARN(
      "previous session {} ({}) started {} and {}: realized {} unrealized {} fees {} net {} over "
      "{} fill(s)",
      p.session_id,
      p.strategy,
      p.started_utc,
      p.stopped_utc.empty() ? std::string("never recorded a shutdown") : "stopped " + p.stopped_utc,
      p.realized,
      p.unrealized,
      p.fees,
      p.net,
      p.fills);
  // A clean shutdown asks for the kill switch itself, so only an unrequested one is news.
  if (p.kill_latched ||
      (!p.kill_reason.empty() && p.kill_reason != "None" && p.kill_reason != "Requested"))
    FASTMM_LOG_WARN("previous session kill switch: {}{}",
                    std::string_view(p.kill_reason),
                    p.kill_latched ? " (latched)" : "");
  if (!p.journal_complete)
    FASTMM_LOG_ERROR(
        "the previous session's journal was not closed: its tail is missing and a replay of it "
        "will refuse to run");
  if (p.records_dropped != 0)
    FASTMM_LOG_WARN("the previous session dropped {} store record(s): its rows are incomplete",
                    p.records_dropped);
  for (const std::string& line : p.positions)
    FASTMM_LOG_WARN("previous position: {}", std::string_view(line));
  // With [engine] succession = "adopt" they are this session's to adopt at its first
  // reconciliation (left by `handoff keep`, or by a session that died).
  for (const std::string& line : p.open_orders) {
    if (cfg.engine.succession == "adopt")
      FASTMM_LOG_INFO("the previous session left order {} open; adopted if the venue still has it",
                      std::string_view(line));
    else
      FASTMM_LOG_ERROR(
          "the previous session still had order {} open at its last record; the venue may still "
          "hold it",
          std::string_view(line));
  }
  // Executions an earlier restart booked twice. The rows stay as they are. A position restored
  // from the newest session's copies is refused below (check_restored) unless the venue reports
  // its own before the session trades.
  for (const store::Recovery::Duplicate& d : p.duplicates)
    FASTMM_LOG_ERROR(
        "the store holds {} {} of {} {} ({} {}) {} times, in sessions {}: it was booked more than "
        "once",
        d.funding ? "funding payment" : "execution",
        d.id,
        d.venue,
        d.symbol,
        d.side,
        d.qty,
        d.copies,
        d.sessions);
  if (p.duplicate_count != 0)
    FASTMM_LOG_ERROR(
        "the store holds {} execution(s) more than once: the stored positions and PnL of those "
        "sessions count them twice (fastmm-pnl duplicates --engine {})",
        p.duplicate_count,
        cfg.engine.name);
  FASTMM_LOG_INFO("previous session: fastmm-pnl recover --engine {}", cfg.engine.name);
  return rec;
}

// A stored position belongs to the venue of this name (by its id in a store that predates names).
bool same_venue(const store::Recovery::PositionState& p, std::string_view venue, VenueId vid) {
  return p.venue.empty() ? p.venue_id == vid.value : p.venue == venue;
}

// Where one venue's first execution replay of a restored session starts: the store's resume point
// for it, found by the venue's name (by its id in a store that predates the names), else the
// engine-clock fallback of an old store, else the start of the sessions (a venue with no stored
// fill). `instruments` is null before a gateway attach, which takes no trade ids.
struct ResumePlan {
  std::int64_t since_ms = 0;  // venue time, inclusive; 0: no replay
  std::vector<std::string> known;
  std::vector<std::pair<InstrumentId, std::int64_t>> next_ids;  // Venue::resume_trade_ids
  // Venue::resume_known_trade_ids
  std::vector<std::pair<InstrumentId, std::vector<std::int64_t>>> known_after;
};

ResumePlan resume_plan(const store::Recovery& prev,
                       std::string_view venue,
                       VenueId vid,
                       const InstrumentTable* instruments) {
  const auto same = [&](const std::string& name, std::uint8_t id) {
    return name.empty() ? id == vid.value : name == venue;
  };
  ResumePlan p;
  const store::Recovery::VenueResume* r = nullptr;
  for (const store::Recovery::VenueResume& v : prev.venue_resume) {
    if (same(v.venue, v.venue_id)) r = &v;
  }
  if (r != nullptr) {
    p.since_ms = r->since_ms;
    p.known = r->known_exec_ids;
    if (r->shrunk)
      FASTMM_LOG_WARN(
          "{}: more than {} stored executions in the {} ms before the previous sessions' last "
          "fill; its execution replay starts {} ms after that fill rather than {} ms before",
          venue,
          store::Recovery::kMaxKnownExecIds,
          store::Recovery::kResumeOverlapMs,
          r->since_ms - r->last_fill_ms,
          store::Recovery::kResumeOverlapMs);
  } else if (prev.venue_resume.empty() && prev.fallback_since_ms > 0) {
    // A store whose fills carry no venue time (written before schema 3).
    p.since_ms = prev.fallback_since_ms;
    p.known = prev.fallback_exec_ids;
    FASTMM_LOG_INFO(
        "{}: no stored fill of this venue carries the venue's time; its execution replay starts "
        "from the engine clock",
        venue);
  } else {
    // No stored fill of this venue: everything it executed since the sessions began is unbooked.
    p.since_ms = prev.unbooked_since_ms;
    p.known = prev.fallback_exec_ids;
    if (p.since_ms > 0)
      FASTMM_LOG_INFO(
          "{}: no stored fill of this venue; its execution replay starts {} s before the previous "
          "sessions began, engine clock",
          venue,
          store::Recovery::kFallbackOverlapNs / 1'000'000'000);
  }
  if (instruments != nullptr) {
    for (const store::Recovery::TradeIdMark& m : prev.last_trade_ids) {
      if (!same(m.venue, m.venue_id)) continue;
      for (const Instrument& in : *instruments) {
        if (in.venue != vid || in.symbol.view() != m.symbol) continue;
        p.next_ids.emplace_back(in.id, m.last_id + 1);
        if (!m.known_after.empty()) p.known_after.emplace_back(in.id, m.known_after);
      }
    }
  }
  return p;
}

// Carries the previous session's positions over, on venues that can replay what happened while
// nothing was running. The position enters the engine as a reconciliation on the venue's order
// ring, so the journal records it and a replay starts from the same place; then the venue's
// execution replay starts where the store's record ends and books every execution the store does
// not have - fills of orders that were still resting when the process died, and trades made on the
// account outside FastMM - with their real prices and fees. A venue that cannot replay executions
// starts flat, as before: a stored position with nothing to bring it up to date could be wrong.
//
// With fastmm-gateway the messages go on the control ring instead (this process does not produce
// into the gateway's order ring) and the execution replay's start travels in the attach request.
struct RestoreVenue {
  std::string_view name;
  bool can_replay = false;         // VenueCapabilities::executions
  bool position_snapshot = false;  // VenueCapabilities::position_snapshot
};

// The instruments restore_positions restores, with whether their venue reports the position itself
// before the engine sends an order (a derivative or a stock on a venue with a position snapshot).
std::vector<RestoredInstrument> restored_instruments(const InstrumentTable& instruments,
                                                     std::span<const RestoreVenue> venues) {
  std::vector<RestoredInstrument> out;
  for (const Instrument& in : instruments) {
    if (in.venue.value >= venues.size()) continue;
    const RestoreVenue& v = venues[in.venue.value];
    if (!v.can_replay) continue;
    // Derivatives, and stocks (a broker holds them as a signed position, shorts included).
    const bool reported = in.is_derivative() || in.asset_class == AssetClass::Equity;
    out.push_back({v.name, in.symbol.view(), v.position_snapshot && reported});
  }
  return out;
}

// A restored position the store's newest session booked executions twice into (wrong_positions):
// refused with kExitState, or traded on with --accept-position. 0: go on.
int check_restored(const store::Recovery& prev,
                   std::span<const RestoredInstrument> restored,
                   const Config& cfg,
                   const LiveOptions& opts) {
  const std::vector<store::Recovery::DoubleBooked> wrong = wrong_positions(prev, restored);
  if (wrong.empty()) return 0;
  if (opts.accept_position) {
    for (const store::Recovery::DoubleBooked& d : wrong)
      FASTMM_LOG_WARN(
          "--accept-position: {} {}: trading from the stored position though session {} booked {} "
          "of its execution(s) more than once",
          std::string_view(d.venue),
          std::string_view(d.symbol),
          prev.session_id,
          d.executions);
    return 0;
  }
  const RestartRefusal r = position_refusal(prev, wrong, cfg.engine.name);
  std::fprintf(stderr, "%s: %s\n", opts.program.c_str(), r.message.c_str());
  return r.exit_code;
}

template <class Push, class Resume>
void restore_positions(const store::Recovery& prev,
                       const InstrumentTable& instruments,
                       std::span<const RestoreVenue> venues,
                       Push&& push,
                       Resume&& resume) {
  for (std::size_t i = 0; i < venues.size(); ++i) {
    const bool can_replay = venues[i].can_replay;
    const VenueId vid{static_cast<std::uint8_t>(i)};
    for (const store::Recovery::PositionState& p : prev.position_state) {
      if (p.qty_raw == 0 || !same_venue(p, venues[i].name, vid)) continue;
      const Instrument* inst = nullptr;
      for (const Instrument& in : instruments) {
        if (in.venue == vid && in.symbol.view() == p.symbol) inst = &in;
      }
      if (inst == nullptr) continue;
      if (!can_replay) {
        FASTMM_LOG_WARN(
            "{}: not restoring the previous position {} {} - this venue cannot replay what "
            "happened "
            "while nothing was running, so the session starts flat",
            venues[i].name,
            p.symbol,
            Qty::from_raw(p.qty_raw));
        continue;
      }
      ReconcileMsg m{};
      init_header(m, EventType::Reconcile, inst->id, vid);
      m.kind = ReconcileMsg::Kind::Position;
      m.position_qty = Qty::from_raw(p.qty_raw);
      m.avg_px = Price::from_raw(p.avg_px_raw);
      push(i, m);
      FASTMM_LOG_INFO("{}: restored position {} {} @ {} from the previous session",
                      venues[i].name,
                      p.symbol,
                      m.position_qty,
                      m.avg_px);
    }
    if (!can_replay) continue;
    if (ResumePlan plan = resume_plan(prev, venues[i].name, vid, &instruments); plan.since_ms > 0)
      resume(i, plan);
  }
}

}  // namespace

void restore_signal_handlers() noexcept {
  if (!g_handlers_installed.exchange(false)) return;
  sigaction(SIGINT, &g_old_int, nullptr);
  sigaction(SIGTERM, &g_old_term, nullptr);
  sigaction(SIGHUP, &g_old_hup, nullptr);
  sigaction(SIGUSR1, &g_old_usr1, nullptr);
}

bool resolve_venue_env(Config& cfg, bool dry_run, const char* prog) {
  venues::register_builtin_venues();
  for (VenueSection& v : cfg.venues) {
    auto resolve = [&](const char* key, std::string& value, bool secret) {
      if (!has_env_reference(value)) return true;
      auto r = substitute_env(value);
      if (r) {
        value = *r;
        return true;
      }
      if (secret && dry_run) {
        value.clear();
        return true;
      }
      if (secret) {
        std::fprintf(
            stderr,
            "%s: venue '%s' needs API keys: environment variable %s is not set "
            "(venues.%s.%s). Export it, or run with --dry-run for public market data only.\n",
            prog,
            v.name.c_str(),
            r.error().c_str(),
            v.name.c_str(),
            key);
      } else {
        std::fprintf(stderr,
                     "%s: venues.%s.%s: environment variable %s is not set\n",
                     prog,
                     v.name.c_str(),
                     key,
                     r.error().c_str());
      }
      return false;
    };
    if (!resolve("ws_url", v.ws_url, false) || !resolve("ws_api_url", v.ws_api_url, false) ||
        !resolve("rest_url", v.rest_url, false) || !resolve("ca_file", v.ca_file, false) ||
        !resolve("api_key", v.api_key, true) || !resolve("api_secret", v.api_secret, true) ||
        !resolve("api_passphrase", v.api_passphrase, true))
      return false;
    for (auto& [k, val] : v.extra) {
      if (!resolve(k.c_str(), val, false)) return false;
    }
    auto extra = [&](const char* key) {
      const auto it = v.extra.find(key);
      return it == v.extra.end() ? std::string_view{} : std::string_view(it->second);
    };
    // Ed25519 keys have no secret (the private key comes from private_key_file / _env). Binance
    // SBE market data needs the API key even in a dry run, and a venue whose market data needs
    // the account's keys (VenueCapabilities::market_data_keys) keeps both.
    const bool ed25519 = extra("key_type") == "ed25519";
    const bool sbe_md = extra("md_format") == "sbe";
    // The venue declares whether it needs credentials at all (venues/registry.hpp); nasdaq_itch,
    // for one, takes market data without keys and logs OUCH in with ouch_username / ouch_password.
    const venues::VenueEntry* entry = venues::VenueRegistry::instance().find(v.kind);
    const bool needs_keys = entry == nullptr || entry->caps.credentials;
    const bool md_keys = entry != nullptr && entry->caps.market_data_keys;
    if ((dry_run || v.public_only) && !md_keys) {
      if (!sbe_md) v.api_key.clear();
      v.api_secret.clear();
      v.api_passphrase.clear();
    } else if (needs_keys && (v.api_key.empty() || (v.api_secret.empty() && !ed25519))) {
      std::fprintf(stderr,
                   "%s: venue '%s' has no api_key/api_secret. Set them via ${ENV} references, or "
                   "run with --dry-run for public market data only.\n",
                   prog,
                   v.name.c_str());
      return false;
    }
  }
  return true;
}

bool trades_with_keys(const Config& cfg) {
  venues::register_builtin_venues();
  return std::any_of(cfg.venues.begin(), cfg.venues.end(), [](const VenueSection& v) {
    if (v.public_only) return false;
    if (const auto oe = v.extra.find("order_entry"); oe != v.extra.end() && oe->second == "none")
      return false;
    const venues::VenueEntry* entry = venues::VenueRegistry::instance().find(v.kind);
    if (entry == nullptr || entry->caps.credentials) return !v.api_key.empty();
    const auto it = v.extra.find("ouch_username");
    return it != v.extra.end() && !it->second.empty();
  });
}

namespace {

int run_session(const Config& cfg, const LiveOptions& opts);

// [shadow] enabled: fastmm-shadow, from this program's directory, in a process and a session of its
// own. It reads the journal and owes this process nothing: only a detached thread reaps it, and
// this one never hears of it again, and it moves itself off the engine's and the network threads'
// cores. A second session finds the one already running by its lock, and it leaves by itself
// ([shadow] idle_exit_s).
void start_shadow(const Config& cfg, const LiveOptions& opts) {
  std::error_code ec;
  const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", ec);
  const std::filesystem::path exe = cfg.shadow.program.empty()
                                        ? self.parent_path() / "fastmm-shadow"
                                        : std::filesystem::path(cfg.shadow.program);
  if (ec || !std::filesystem::exists(exe, ec)) {
    FASTMM_LOG_WARN("[shadow] enabled, but there is no {}", exe.string());
    return;
  }
  const std::string log = cfg.engine.journal_dir + "/" + cfg.engine.name + ".shadow.log";
  const std::string idle = std::to_string(cfg.shadow.idle_exit_s);
  const char* argv[] = {
      exe.c_str(), "--config", opts.config_path.c_str(), "--idle-exit", idle.c_str(), nullptr};
  posix_spawn_file_actions_t files;
  posix_spawn_file_actions_init(&files);
  posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&files, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
  posix_spawn_file_actions_adddup2(&files, 1, 2);
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
  pid_t pid = 0;
  const int rc =
      posix_spawn(&pid, exe.c_str(), &files, &attr, const_cast<char* const*>(argv), environ);
  posix_spawnattr_destroy(&attr);
  posix_spawn_file_actions_destroy(&files);
  if (rc != 0) {
    FASTMM_LOG_WARN("[shadow] could not start {}: {}", exe.string(), std::strerror(rc));
    return;
  }
  FASTMM_LOG_INFO("[shadow] {} started, pid {}, log {}", exe.string(), pid, log);
  std::thread([pid] { static_cast<void>(::waitpid(pid, nullptr, 0)); }).detach();  // no zombie
}

// A dry run's configuration: nothing a keyed session of the engine reads is read or written. It
// runs as `<name>-dryrun` (its status file, control socket, journal), takes no instance lock,
// opens no store, starts flat (no position restored, no strategy state file) and keeps no kill
// ledger (run_session skips it).
Config dry_run_config(const Config& in) {
  Config c = in;
  c.engine.name += "-dryrun";
  c.engine.instance_lock = false;
  c.engine.lock_file.clear();
  c.engine.restore_position = false;
  c.strategy.state_file.clear();
  c.storage.values["backend"] = std::string(store::kNoBackend);
  return c;
}

}  // namespace

int run_live(const Config& cfg, const LiveOptions& opts) {
  if (!opts.dry_run) return run_session(cfg, opts);
  if (opts.standby || opts.takeover) {
    std::fprintf(stderr,
                 "%s: --standby and --takeover hand a keyed session over; not with --dry-run\n",
                 opts.program.c_str());
    return kExitUsage;
  }
  FASTMM_LOG_INFO(
      "dry run: runs as engine {}-dryrun and starts flat; no store, kill ledger, strategy state "
      "file or instance lock",
      std::string_view(cfg.engine.name));
  return run_session(dry_run_config(cfg), opts);
}

namespace {

int run_session(const Config& cfg, const LiveOptions& opts) {
  const char* prog = opts.program.c_str();
  const LiveStrategy* const custom = opts.strategy;
  // Under a Type=notify unit: READY=1 once the session serves (trades, or waits as a standby),
  // WATCHDOG=1 from the control loop, STOPPING=1 when the shutdown starts.
  SystemdNotifier systemd;
  // ---- instruments, venues, reference data (main thread, blocking) ---------------------
  // Attached to fastmm-gateway: the venues, their reference data and the instrument table are the
  // gateway's.
  const bool via_gateway = !opts.gateway_path.empty();
  InstrumentTable instruments;
  if (!via_gateway) {
    try {
      instruments = load_instruments(cfg);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "%s: %s\n", prog, e.what());
      return kExitConfig;
    }
    if (instruments.size() == 0) {
      std::fprintf(stderr, "%s: no [[instruments]] configured\n", prog);
      return kExitConfig;
    }
  }
  const StrategyEntry* const strategy =
      custom != nullptr ? nullptr : StrategyRegistry::instance().find(cfg.strategy.name);
  if (custom != nullptr && !custom->make) {
    std::fprintf(
        stderr, "%s: the strategy '%s' has no runner factory\n", prog, custom->name.c_str());
    return kExitConfig;
  }
  if (custom == nullptr && (strategy == nullptr || !strategy->supports(TransportKind::Live))) {
    // One write: the async logger writes to stderr too (the dry run's INFO line), and a line
    // printed piece by piece took its line in the middle.
    std::string line =
        fmt::format("{}: unknown strategy '{}' (available:", prog, cfg.strategy.name);
    for (const StrategyEntry& e : list_strategies()) {
      if (e.supports(TransportKind::Live)) fmt::format_to(std::back_inserter(line), " {}", e.name);
    }
    line += ")\n";
    std::fwrite(line.data(), 1, line.size(), stderr);
    return kExitConfig;
  }
  // Every [risk] limit is off by default: a session that trades with real keys names a position
  // limit and a loss limit, or says it means to run without them.
  if (!opts.dry_run && !via_gateway && trades_with_keys(cfg)) {
    if (const std::string why = cfg.unlimited_risk(); !why.empty()) {
      std::fprintf(stderr, "%s: %s.\n", prog, why.c_str());
      return kExitConfig;
    }
  }
  const std::string_view strategy_name =
      custom != nullptr ? std::string_view(custom->name) : strategy->name;
  const ParamSchema* const param_schema = custom != nullptr ? custom->params : strategy->schema;
  // Parameter names are checked before any venue is contacted; values are checked when the engine
  // is built. A LiveStrategy without a schema checks its own.
  for (const auto& [key, value] : cfg.strategy.params) {
    if (param_schema != nullptr && param_schema->find(key) == nullptr) {
      std::fprintf(stderr,
                   "%s: %.*s: unknown parameter '%s' (see --list-strategies)\n",
                   prog,
                   static_cast<int>(strategy_name.size()),
                   strategy_name.data(),
                   key.c_str());
      return kExitConfig;
    }
  }

  // ---- instance lock ----------------------------------------------------------------------
  // One process of this engine name trades at a time (live/instance_lock.hpp). Taken before the
  // kill state, the store or the epoch file is read and before any venue hears from this process;
  // released after the shutdown has cancelled, flushed and closed all of them. A standby process
  // loads the venues' reference data and fees first, then waits here for it.
  const bool standby = opts.standby || opts.takeover;
  const bool want_lock = standby || cfg.engine.instance_lock;
  const std::string lock_path =
      instance_lock_path(cfg.engine.lock_file, cfg.engine.journal_dir, cfg.engine.name);
  const std::string ctl_path = opts.control_path.empty()
                                   ? cfg.engine.journal_dir + "/" + cfg.engine.name + ".ctl"
                                   : opts.control_path;
  InstanceLock instance_lock;
  // Installed before the wait in standby (a signal ends the wait), else just before the threads.
  std::optional<SignalGuard> signals;
  const auto take_lock = [&]() -> int {
    std::string err;
    InstanceLock::Status st = instance_lock.try_acquire(lock_path, &err);
    if (st == InstanceLock::Status::Error) {
      std::fprintf(stderr, "%s: %s\n", prog, err.c_str());
      return kExitConfig;
    }
    if (st == InstanceLock::Status::Held) {
      const std::uint32_t holder = InstanceLock::holder_pid(lock_path);
      if (!standby) {
        std::fprintf(stderr,
                     "%s: process %u holds the instance lock %s and trades this engine's account. "
                     "Take it over with --takeover, wait for it with --standby, or stop it.\n",
                     prog,
                     holder,
                     lock_path.c_str());
        return kExitLocked;
      }
      signals.emplace();
      std::int64_t deadline = 0;  // passive standby: until the lock comes free or a signal
      if (opts.takeover) {
        std::string reply;
        const ControlReply r = ask_handoff(ctl_path, cfg.engine.succession == "adopt", reply);
        if (r != ControlReply::Answered || !reply.starts_with("ok")) {
          std::fprintf(stderr,
                       "%s: --takeover: process %u holds the instance lock %s and did not accept "
                       "the handoff on %s: %s\n",
                       prog,
                       holder,
                       lock_path.c_str(),
                       ctl_path.c_str(),
                       reply.c_str());
          return kExitLocked;
        }
        deadline = monotonic_ns() + std::int64_t{cfg.engine.handoff_timeout_ms} * 1'000'000;
        FASTMM_LOG_WARN(
            "takeover: process {} accepted the handoff; waiting up to {} ms for it to cancel, "
            "flush and release {}",
            holder,
            cfg.engine.handoff_timeout_ms,
            lock_path);
      } else {
        FASTMM_LOG_WARN(
            "standby: process {} holds {}; taking over when it exits (fastmm-ctl --path {} "
            "handoff)",
            holder,
            lock_path,
            ctl_path);
      }
      static_cast<void>(systemd.notify("READY=1\nSTATUS=standby: waiting for the instance lock"));
      while (st == InstanceLock::Status::Held) {
        systemd.keep_alive(monotonic_ns());
        if (g_signal != 0) {
          FASTMM_LOG_WARN("standby: stopped by a signal before taking over; nothing was traded");
          return kExitOk;
        }
        if (deadline != 0 && monotonic_ns() >= deadline) {
          std::fprintf(stderr,
                       "%s: --takeover: process %u still holds %s %d ms after accepting the "
                       "handoff\n",
                       prog,
                       holder,
                       lock_path.c_str(),
                       cfg.engine.handoff_timeout_ms);
          return kExitLocked;
        }
        sleep_for(milliseconds(10));
        st = instance_lock.try_acquire(lock_path, &err);
        if (st == InstanceLock::Status::Error) {
          std::fprintf(stderr, "%s: %s\n", prog, err.c_str());
          return kExitConfig;
        }
      }
      FASTMM_LOG_WARN("{}: instance lock {} taken over from process {}",
                      opts.takeover ? "takeover" : "standby",
                      lock_path,
                      holder);
    }
    // A session started without the lock may still be running on the same files.
    std::string probe;
    if (control_request(ctl_path, {}, 1000, probe) == ControlReply::Answered) {
      std::fprintf(stderr,
                   "%s: a session answers on %s without holding the instance lock %s; stop it "
                   "first (fastmm-ctl --path %s stop)\n",
                   prog,
                   ctl_path.c_str(),
                   lock_path.c_str(),
                   ctl_path.c_str());
      instance_lock.release();
      return kExitLocked;
    }
    FASTMM_LOG_INFO("instance lock: {}", lock_path);
    return 0;
  };

  // Latched kill switch and the loss budget already spent, so a restart does not re-arm
  // [risk] max_loss (docs/how-to/operations/kill-switch-and-shutdown.md). Read before any venue or
  // the gateway is contacted: a latched trip exits 6 even while they are unreachable. A standby
  // process reads it once it holds the lock: the session before it writes it last on its way out.
  const std::string kill_path =
      cfg.engine.kill_file.empty()
          ? KillStateStore::default_path(cfg.engine.journal_dir, cfg.engine.name)
          : cfg.engine.kill_file;
  KillState kill_state;
  // The store's newest session, for checking the kill and epoch files against it
  // (live/restart_check.hpp); read once, again after `stored_read = false`.
  std::optional<store::Recovery> stored_rec;
  bool stored_read = false;
  const auto stored = [&]() -> const store::Recovery* {
    if (!stored_read) {
      stored_read = true;
      stored_rec = read_recovery(cfg);
    }
    return stored_rec ? &*stored_rec : nullptr;
  };
  // `holding`: this process holds the instance lock (or needs none) and may clear the file.
  const auto load_kill = [&](bool holding = true) -> int {
    if (opts.dry_run) return 0;  // a dry run keeps no ledger and starts from none
    if (const std::filesystem::path kp(kill_path); kp.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(kp.parent_path(), ec);
    }
    if (opts.clear_kill && holding) {
      if (auto r = KillStateStore::clear(kill_path); !r) {
        std::fprintf(stderr, "%s: %s\n", prog, r.error().c_str());
        return kExitConfig;
      }
      FASTMM_LOG_WARN("--clear-kill: {} removed; the whole [risk] max_loss budget is armed again",
                      kill_path);
    }
    std::error_code missing_ec;
    const bool kill_missing = !std::filesystem::exists(kill_path, missing_ec) && !missing_ec;
    if (auto loaded = KillStateStore::load(kill_path)) {
      kill_state = *loaded;
      // A daily budget: what an earlier day spent is not this day's (the latch stays).
      if (cfg.risk.max_loss_period == "utc_day" &&
          start_loss_period(kill_state, utc_day_start(wall_now().ns)))
        FASTMM_LOG_INFO("[risk] max_loss: a new UTC day; the kill file's count starts from zero");
    } else {
      std::fprintf(stderr, "%s: %s\n", prog, loaded.error().c_str());
      return kExitConfig;
    }
    // Every keyed session writes the file as it starts: none while the store holds sessions means
    // it was lost, and with it a latched trip and the loss budget spent.
    if (kill_missing && !opts.clear_kill) {
      if (const store::Recovery* rec = stored(); rec != nullptr) {
        if (const RestartRefusal r = check_kill_file(*rec, kill_path)) {
          std::fprintf(stderr, "%s: %s\n", prog, r.message.c_str());
          return r.exit_code;
        }
        FASTMM_LOG_WARN(
            "[engine] kill_file {} is missing while the store holds session {} of this engine: "
            "[risk] max_loss is measured from zero again",
            kill_path,
            rec->session_id);
      }
    }
    if (kill_state.latched && (!opts.clear_kill || holding)) {
      std::fprintf(stderr,
                   "%s: a %s kill switch is latched in %s (net PnL %.8f over %llu session(s)). "
                   "Check the positions, then clear it with --clear-kill or by removing the file; "
                   "that arms the whole [risk] max_loss budget again.\n",
                   prog,
                   std::string(to_string(kill_state.reason)).c_str(),
                   kill_path.c_str(),
                   kill_state.carry().to_double(),
                   static_cast<unsigned long long>(kill_state.sessions));
      return kExitKilled;
    }
    return 0;
  };
  // Standby on the venues directly: the reference data and fees are loaded before the wait.
  const bool lock_late = standby && !via_gateway;
  if (want_lock && !lock_late) {
    if (const int rc = take_lock(); rc != 0) return rc;
  }
  if (!lock_late) {
    if (const int rc = load_kill(); rc != 0) return rc;
  }

  VenueSlots slots;
  std::unique_ptr<GatewayClient> gateway;
  std::vector<InstrumentId> not_mine;  // attached: the instruments other strategies trade
  std::vector<std::string> venue_names;
  std::uint64_t replace_venues = 0;  // bit v: venue v trades with cancel-replace (journal header)
  // Bit v: venue v replays executions and reconciles at connect; nothing is sent before it has
  // (EngineConfig::await_reconcile, journal header).
  VenueMask await_venues = 0;
  // Bit v: venue v can leave its orders to a successor and adopt an earlier session's
  // (VenueCapabilities::adopt_orders; on its own connections, not in a dry run).
  VenueMask adopt_capable = 0;
  // What the previous session left behind, read before the venues attach so its positions can be
  // carried over (restore_positions). Read-only: the store itself is opened further down.
  std::optional<store::Recovery> previous;
  const auto read_previous = [&] { previous = log_previous_session(cfg); };
  if (via_gateway) {
    if (cfg.single_threaded()) {
      std::fprintf(stderr,
                   "%s: [engine] threading = \"single\" runs the venue in this process; it "
                   "cannot attach to a gateway\n",
                   prog);
      return kExitConfig;
    }
    read_previous();
    if (!cfg.universe.empty())
      FASTMM_LOG_WARN(
          "[[universe]] is the gateway's: a strategy attached to one takes the instruments the "
          "gateway lists, and claims those it trades (ctx.admit to quoted)");
    GatewayAttachRequest req;
    req.engine = cfg.engine.name;
    req.blocks = cfg.spin_mode() == SpinMode::Adaptive;
    // What this strategy trades: its own [[instruments]]. The gateway's table holds every
    // instrument of the account; the others stay disabled here.
    for (const InstrumentSection& in : cfg.instruments) {
      if (in.enabled) req.instruments.emplace_back(in.venue, in.symbol);
    }
    if (req.instruments.empty()) {
      std::fprintf(stderr,
                   "%s: no enabled [[instruments]]: a strategy attached to a gateway names the "
                   "instruments it trades there\n",
                   prog);
      return kExitConfig;
    }
    if (previous && cfg.engine.restore_position) {
      // The gateway's venues report no capabilities here: every restored instrument counts as one
      // whose venue does not report its position.
      std::vector<RestoredInstrument> restored;
      restored.reserve(req.instruments.size());
      for (const auto& [venue, symbol] : req.instruments) restored.push_back({venue, symbol});
      if (const int rc = check_restored(*previous, restored, cfg, opts); rc != 0) return rc;
      // Each venue's execution replay starts where the store's record of it ends, in its own
      // clock. The trade-id start (Venue::resume_trade_ids) stays in-process: the gateway's venue
      // is shared, and it filters another attachment's replay for this one by time and ids.
      for (const auto& [venue, symbol] : req.instruments) {
        bool listed = false;
        for (const GatewayAttachRequest::Resume& r : req.resume)
          listed = listed || r.venue == venue;
        if (listed) continue;
        ResumePlan plan = resume_plan(*previous, venue, VenueId{}, nullptr);
        if (plan.since_ms > 0) req.resume.push_back({venue, plan.since_ms, std::move(plan.known)});
      }
      // Executions of its earlier sessions' orders are its own: another attachment's replay, or
      // its own, routes them here, and the gateway counts them in its share of the account.
      static_assert(store::Recovery::kMaxSessionEpochs <= gw::kMaxPastEpochs);
      req.past_epochs = previous->session_epochs;
      // And the orders a venue's trade history may name by its own order id alone.
      for (const store::Recovery::PastOrder& o : previous->past_orders) {
        const auto id = decode_cl_ord_id(o.cl_ord_id);
        if (!id || req.past_orders.size() == gw::kMaxPastOrders) continue;
        req.past_orders.push_back({o.venue, o.symbol, o.venue_order_id, *id});
      }
      // The gateway's account starts from what this strategy restores (restore_positions below).
      // A store that predates venue names matches by symbol alone.
      for (const auto& [venue, symbol] : req.instruments) {
        for (const store::Recovery::PositionState& p : previous->position_state) {
          if (p.symbol == symbol && p.qty_raw != 0 && (p.venue.empty() || p.venue == venue))
            req.positions.push_back(
                {venue, symbol, Qty::from_raw(p.qty_raw), Price::from_raw(p.avg_px_raw)});
        }
      }
    }
    std::string err;
    gateway = GatewayClient::attach(opts.gateway_path, req, &err);
    if (gateway == nullptr) {
      std::fprintf(stderr, "%s: gateway %s: %s\n", prog, opts.gateway_path.c_str(), err.c_str());
      return kExitVenue;
    }
    instruments = gateway->instruments();
    for (const GatewayVenue& v : gateway->venues()) venue_names.push_back(v.name);
    // Another strategy's instruments: their market data arrives here, their quotes are pulled
    // below and risk refuses any order on them (InstrumentDisabled), as the gateway would.
    std::size_t mine = 0;
    for (std::uint32_t k = 0; k < instruments.size(); ++k) {
      Instrument& inst = instruments.get(InstrumentId{k});
      const std::string_view venue = venue_names[inst.venue.value];
      bool claimed = false;
      for (const auto& [v, sym] : req.instruments)
        claimed = claimed || (v == venue && sym == inst.symbol.view());
      if (claimed) {
        ++mine;
      } else {
        inst.flags = static_cast<std::uint8_t>(inst.flags & ~Instrument::kEnabled);
        not_mine.push_back(inst.id);
      }
    }
    FASTMM_LOG_INFO(
        "gateway: attached to {} (attachment {}, session epoch {}): {} venue(s), {} of {} "
        "instrument(s) traded here, with the gateway's reference data",
        opts.gateway_path,
        gateway->attach_id(),
        gateway->session_epoch(),
        venue_names.size(),
        mine,
        instruments.size());
    if (instruments.size() == 0) {
      std::fprintf(stderr, "%s: the gateway has no instruments\n", prog);
      return kExitConfig;
    }
  } else {
    venues::VenueFactoryOptions vopts;
    vopts.dry_run = opts.dry_run;
    vopts.record_raw_dir = opts.record_raw_dir;
    vopts.busy_poll = cfg.spin_mode() == SpinMode::Busy;
    if (!vopts.record_raw_dir.empty()) std::filesystem::create_directories(vopts.record_raw_dir);
    if (const int rc = make_venue_slots(cfg, vopts, instruments, prog, slots, opts.dry_run);
        rc != 0)
      return rc;
    for (const auto& s : slots) venue_names.emplace_back(s->venue->name());
  }
  // ---- fee rates ---------------------------------------------------------------------------
  // [[instruments]] maker_bps / taker_bps, else [venues.<x>.fees]; a connector with fetch_fees
  // replaces them with the account's own. Those are written into the configuration the journal and
  // the store embed (`recorded`), so a replay reports and charges the rates this session used.
  FeeTable fees = fee_table(cfg, &instruments, &venue_names);
  std::optional<Config> fetched_fees;
  for (const auto& s : slots) {
    auto r = s->venue->account_fees(instruments);
    if (!r) {
      std::fprintf(stderr, "%s: %s\n", prog, r.error().c_str());
      return kExitVenue;
    }
    for (const venues::VenueFee& f : *r) {
      const Instrument& inst = instruments.get(f.instrument);
      const std::string_view venue = venue_names[inst.venue.value];
      const FeeRates configured = fees.schedule(f.instrument);
      if (configured == f.rates) {
        FASTMM_LOG_INFO("{}: {} account fees maker {} bps, taker {} bps, as configured",
                        venue,
                        inst.symbol.view(),
                        f.rates.maker_bps(),
                        f.rates.taker_bps());
      } else {
        FASTMM_LOG_WARN(
            "{}: {} account fees maker {} bps, taker {} bps; configured {} / {} bps: using the "
            "account's",
            venue,
            inst.symbol.view(),
            f.rates.maker_bps(),
            f.rates.taker_bps(),
            configured.maker_bps(),
            configured.taker_bps());
      }
      fees.set_instrument(f.instrument, f.rates);
      if (!fetched_fees) fetched_fees = cfg;
      for (InstrumentSection& is : fetched_fees->instruments) {
        if (is.venue == venue && is.symbol == inst.symbol.view()) {
          is.maker_bps = f.rates.maker_bps();
          is.taker_bps = f.rates.taker_bps();
        }
      }
    }
  }
  const Config& recorded = fetched_fees ? *fetched_fees : cfg;
  // Warm standby: when the lock is held and every venue that trades can hold its private channels
  // back (Venue::defer_private) and replays its executions before it quotes (await_reconcile),
  // this process connects to market data and runs its strategy now, with every order refused
  // until it has taken the lock over, read what the session before it left and reconciled. Else
  // it waits for the lock here, before it connects at all.
  bool warm = false;
  if (lock_late) {
    std::string err;
    const InstanceLock::Status st = instance_lock.try_acquire(lock_path, &err);
    if (st == InstanceLock::Status::Error) {
      std::fprintf(stderr, "%s: %s\n", prog, err.c_str());
      return kExitConfig;
    }
    if (st == InstanceLock::Status::Held && !cfg.single_threaded() && !opts.dry_run) {
      warm = true;
      for (std::size_t i = 0; i < slots.size(); ++i) {
        if (cfg.venues[i].public_only) continue;
        const venues::VenueEntry* entry =
            venues::VenueRegistry::instance().find(cfg.venues[i].kind);
        if (entry == nullptr || !entry->caps.executions || !slots[i]->venue->defer_private())
          warm = false;
      }
      if (!warm) {
        for (auto& s : slots) s->venue->enable_private();  // undo: nothing is connected yet
        FASTMM_LOG_INFO(
            "standby: a venue cannot hold its private channels back; waiting for the lock before "
            "connecting");
      }
    }
    if (warm) {
      if (const int rc = load_kill(/*holding=*/false); rc != 0) return rc;
    } else {
      if (const int rc = take_lock(); rc != 0) return rc;
      if (const int rc = load_kill(); rc != 0) return rc;
    }
  }
  // This process holds the instance lock or needs none: it may write the kill, state, status and
  // store files and talk to the account. A warm standby gets there in the control loop.
  bool owner = !warm;

  // [accounting] converts the PnL totals, [risk] max_loss and the exposure caps to one reporting
  // currency. Without it every total is one currency-less Notional. The venues' reference data has
  // been loaded, so kInverse (and with it each instrument's settlement currency) is known here.
  FxPlan fx_plan;
  if (cfg.accounting.configured()) {
    std::string warning;
    auto plan = session_fx_plan(instruments,
                                cfg.accounting,
                                venue_names,
                                /*all_instruments=*/false,
                                cfg.risk_limits().reads_totals(),
                                &warning);
    if (!plan) {
      std::fprintf(stderr,
                   "%s: [accounting]: %s. [risk] max_loss, max_gross_notional and "
                   "max_net_notional are in %s.\n",
                   prog,
                   plan.error().c_str(),
                   cfg.accounting.reporting_currency.c_str());
      return kExitConfig;
    }
    if (!warning.empty()) FASTMM_LOG_WARN("[accounting]: {}", warning);
    fx_plan = *plan;
  }
  if (fx_plan.active()) {
    for (std::size_t c = 1; c < fx_plan.count; ++c) {
      const FxSource& src = fx_plan.sources[c];
      if (!src.instrument.valid()) {
        FASTMM_LOG_WARN("accounting: {} has no source; its PnL is not in the {} totals",
                        fx_plan.names[c],
                        fx_plan.reporting());
        continue;
      }
      const Instrument& si = instruments.get(src.instrument);
      FASTMM_LOG_INFO("accounting: {} converts to {} at the mid of {}:{}{}",
                      fx_plan.names[c],
                      fx_plan.reporting(),
                      venue_names[si.venue.value],
                      si.symbol,
                      src.invert ? " (inverted)" : "");
    }
  } else if (const SettlementMix mix = instruments.settlement_mix(); mix.mixed()) {
    const std::string a(mix.first->settlement_ccy());
    const std::string b(mix.other->settlement_ccy());
    const std::string sa(mix.first->symbol.view());
    const std::string sb(mix.other->symbol.view());
    if (cfg.risk_limits().max_loss.is_positive()) {
      const char* ca = a.empty() ? "?" : a.c_str();
      const char* cb = b.empty() ? "?" : b.c_str();
      std::fprintf(stderr,
                   "%s: instruments settle in different currencies (%s in %s, %s in %s) and "
                   "[risk] max_loss is one number in one currency. Add\n\n"
                   "  [accounting]\n"
                   "  reporting_currency = \"%s\"\n\n"
                   "  [accounting.fx]\n"
                   "  %s = \"<venue>:<symbol>\"\n\n"
                   "where <symbol> is an [[instruments]] entry whose mid prices %s in %s (or %s in "
                   "%s; enabled = false if it is not traded), one line per settlement currency "
                   "other than %s; or run one session per settlement currency; or unset [risk] "
                   "max_loss.\n",
                   prog,
                   sa.c_str(),
                   ca,
                   sb.c_str(),
                   cb,
                   ca,
                   cb,
                   cb,
                   ca,
                   ca,
                   cb,
                   ca);
      return kExitConfig;
    }
    FASTMM_LOG_WARN(
        "instruments settle in different currencies ({} in {}, {} in {}): the PnL totals in the "
        "logs and the status file add unrelated numbers ([accounting] converts them)",
        mix.first->symbol,
        a.empty() ? std::string_view("?") : std::string_view(a),
        mix.other->symbol,
        b.empty() ? std::string_view("?") : std::string_view(b));
  }

  // [factors] and [risk.underlying] (core/exposure.hpp): the risk factors and their loadings,
  // over the instruments of the table (with the venues' multipliers and kInverse, known from here
  // on).
  FactorPlan factor_plan;
  if (cfg.risk.underlying.configured() || !cfg.factors.empty() || cfg.factors_spec().configured()) {
    auto plan = build_factor_plan(instruments, cfg.factors_spec(), cfg.risk.underlying);
    if (!plan) {
      std::fprintf(stderr, "%s: %s\n", prog, plan.error().c_str());
      return kExitConfig;
    }
    factor_plan = std::move(*plan);
    for (const FactorDef& f : factor_plan.factors) {
      std::string members;
      for (const Instrument& i : instruments) {
        const bool unit = f.unit == i.id;
        bool loads =
            unit || (!f.unit.valid() && same_currency(f.name.view(), i.base.view()) &&
                     (i.asset_class == AssetClass::Option ? f.options != OptionLoading::None
                                                          : counts_toward_underlying(i)));
        for (const LoadingDef& l : factor_plan.loadings) {
          loads = loads || (l.id == i.id && same_currency(factor_plan.factors[l.factor].name.view(),
                                                          f.name.view()));
        }
        if (!loads) continue;
        if (!members.empty()) members += ", ";
        members += venue_names[i.venue.value] + ":" + std::string(i.symbol.view());
        if (i.inverse()) members += " (inverse)";
      }
      FASTMM_LOG_INFO("risk: factor {} max_net={} over {}",
                      f.name.view(),
                      f.max_net,
                      members.empty() ? std::string("no instrument yet") : members);
      if (f.window.ns > 0)
        FASTMM_LOG_INFO("risk: factor {} window={}ms max_change={} hold={}ms",
                        f.name.view(),
                        f.window.millis(),
                        f.max_change,
                        f.hold.millis());
    }
  }

  venues::SymbolTable symbols;
  if (!symbols.build(instruments)) {
    std::fprintf(stderr, "%s: duplicate or empty instrument symbols\n", prog);
    return kExitConfig;
  }
  // [engine] max_instruments: room for the instruments listed while the session runs, made before
  // any other thread reads the table (the engine publishes into it: TablePublisher below).
  // Attached to a gateway: room for the gateway's table, whose listings take the same ids here.
  const std::size_t table_room =
      via_gateway ? std::max<std::size_t>(static_cast<std::size_t>(cfg.engine.max_instruments),
                                          gateway->instrument_room())
                  : static_cast<std::size_t>(cfg.engine.max_instruments);
  instruments.reserve(std::clamp<std::size_t>(table_room, instruments.size(), max_instruments()));
  // An instrument the engine listed goes into the tables the venues and the control socket read,
  // on the engine thread, before the engine tells the venue (LiveTransport::publish_instrument).
  struct TablePublisher {
    InstrumentTable* instruments;
    venues::SymbolTable* symbols;
    static void publish(void* ctx, const Instrument& inst) noexcept {
      auto* p = static_cast<TablePublisher*>(ctx);
      const auto id = p->instruments->publish(inst);
      if (!id || *id != inst.id) {
        FASTMM_LOG_ERROR(
            "{}: the session's table took it {} (the engine's id {}): its venue "
            "will not find it",
            inst.symbol.view(),
            id ? "as another id" : "not",
            inst.id.value);
        return;
      }
      if (!p->symbols->add(inst.id, inst.venue, inst.symbol.view()))
        FASTMM_LOG_ERROR("{}: the venues' symbol table did not take it", inst.symbol.view());
    }
  } table_publisher{&instruments, &symbols};

  // ---- rings, transport, feed -----------------------------------------------------------
  TscClock clock;
  TscCalibrator tsc_calibrator;  // long-baseline recalibration (main thread only)
  clock.set_calibration(tsc_calibrator.start());
  // Calibrations measured by the main thread; the engine refreshes `clock` from it on its own
  // thread and the venues convert their latency histograms with it.
  Seqlocked<TscCalibration> tsc_pub(clock.calibration());
  // Slew each measured offset away over one recalibration period instead of accumulating it.
  clock.attach_calibration_source(&tsc_pub,
                                  TscClock::kDefaultStepThreshold,
                                  cfg.engine.tsc_recalibrate_s > 0
                                      ? seconds(cfg.engine.tsc_recalibrate_s)
                                      : TscClock::kDefaultSlewHorizon);
  TscCalibration last_tsc = clock.calibration();  // main thread's copy of the latest publish
  LiveTransport transport;
  transport.set_publish_hook(&TablePublisher::publish, &table_publisher);
  RingFeed feed;
  // [venues.*] md_copy_cpus: market-data copies on threads of their own (venue_slot.hpp).
  MdCopyThreads copy_threads;
  feed.set_budget_per_ring(cfg.engine.feed_budget_per_ring);
  // Attached and adaptive: the engine sleeps on a futex in the gateway's wake page, which the
  // gateway's network threads and this process's producers all notify.
  if (gateway && cfg.spin_mode() == SpinMode::Adaptive) feed.waker().share(gateway->engine_flag());
  MsgRing control_ring(1U << 18);
  static_cast<void>(feed.add_ring(&control_ring));
  // [engine] sentinel: the lease is not held before the first grant, and the engine knows it
  // before its first event (journaled, so a replay starts the same way).
  std::unique_ptr<SentinelClient> sentinel;
  if (!cfg.engine.sentinel.empty()) {
    if (via_gateway) {
      std::fprintf(stderr,
                   "%s: [engine] sentinel: a strategy behind a gateway has none of its own (the "
                   "sentinel cancels whole accounts)\n",
                   prog);
      return kExitConfig;
    }
    if (opts.dry_run) {
      FASTMM_LOG_INFO("dry run: [engine] sentinel {} not used", cfg.engine.sentinel);
    } else {
      SentinelClientConfig sc;
      sc.address = cfg.engine.sentinel;
      sc.lease_ms = static_cast<std::uint32_t>(cfg.engine.sentinel_lease_ms);
      sc.name = cfg.engine.name;
      if (!cfg.engine.sentinel_key.empty()) {
        auto key = substitute_env(cfg.engine.sentinel_key);
        if (!key) {
          std::fprintf(stderr,
                       "%s: [engine] sentinel_key: environment variable '%s' is not set\n",
                       prog,
                       key.error().c_str());
          return kExitUsage;
        }
        sc.key = std::move(*key);
      }
      auto opened = SentinelClient::open(std::move(sc));
      if (!opened) {
        std::fprintf(stderr, "%s: %s\n", prog, opened.error().c_str());
        return kExitConfig;
      }
      sentinel = std::move(*opened);
      if (!push_control(control_ring, ControlCommand::Lease, VenueId::invalid(), 0)) {
        std::fprintf(stderr, "%s: control ring full\n", prog);
        return kExitRuntime;
      }
      FASTMM_LOG_INFO("sentinel {}: lease {} ms{}; quoting waits for the first grant",
                      cfg.engine.sentinel,
                      cfg.engine.sentinel_lease_ms,
                      cfg.engine.sentinel_key.empty() ? ", no key" : "");
    }
  }
  // Pool treasuries ([venues.<primary>.treasury]): their records reach the engine (and so the
  // journal) on a ring of their own, whose only producer is fm-treasury.
  // The home planners ([venues.<primary>.pool] plan_interval_s) run on the same thread and ring.
  // The pools' sweeps ([venues.<primary>.pool] sweep) and their transfer worker run there too.
  std::vector<std::string> treasury_pools;
  std::vector<std::string> planner_pools;
  std::vector<std::string> lane_pools;
  for (const VenueSection& v : cfg.venues) {
    if (v.treasury.enabled) treasury_pools.push_back(v.name);
    if (v.pool.configured && v.pool.plan_interval_s > 0) planner_pools.push_back(v.name);
    if (!v.pool.configured || v.pool.sweep == "false") continue;
    const VenueId primary = cfg.venue_id(v.name);
    const bool key =
        primary.value < slots.size() && slots[primary.value]->venue->caps().internal_transfer;
    if (!key && !v.transfers.dry_run) {
      if (v.pool.sweep == "true") {
        std::fprintf(stderr,
                     "%s: venues.%s.pool: sweep = true needs a connector that carries transfers "
                     "out (transfer_api_key_env); set the key, sweep = \"auto\" or [venues.%s."
                     "transfers] dry_run = true\n",
                     prog,
                     v.name.c_str(),
                     v.name.c_str());
        return kExitConfig;
      }
      FASTMM_LOG_WARN(
          "[pool {}] sweep = \"auto\": no transfer key, so no sweep; pieces trade off "
          "on their accounts",
          v.name);
      continue;
    }
    lane_pools.push_back(v.name);
  }
  std::unique_ptr<MsgRing> treasury_ring;
  if (!treasury_pools.empty() || !planner_pools.empty() || !lane_pools.empty()) {
    if (via_gateway || opts.dry_run) {
      FASTMM_LOG_WARN("[venues.*.treasury], [venues.*.pool] planner and sweep: not run {}",
                      via_gateway ? "by a strategy attached to a gateway"
                                  : "in a dry run (no private sessions, no balances)");
      treasury_pools.clear();
      planner_pools.clear();
      lane_pools.clear();
    } else {
      treasury_ring = std::make_unique<MsgRing>(1U << 16);
      if (!feed.add_ring(treasury_ring.get())) {
        std::fprintf(stderr, "%s: too many engine input rings\n", prog);
        return kExitConfig;
      }
    }
  }
  // [[inputs]] (core/input.hpp): fm-input hands their records to the engine on a ring of its own;
  // [[outputs]]: the engine writes each into a ring the session makes.
  const InputsConfig inputs_cfg = inputs_config(cfg);
  std::unique_ptr<MsgRing> input_ring;
  std::unique_ptr<InputReader> input_reader;
  std::vector<std::unique_ptr<ShmRing>> output_rings;
  std::vector<std::string> output_paths;
  if (!inputs_cfg.inputs.empty()) {
    input_ring = std::make_unique<MsgRing>(std::size_t{1} << 20);
    if (!feed.add_ring(input_ring.get())) {
      std::fprintf(stderr, "%s: too many engine input rings\n", prog);
      return kExitConfig;
    }
    input_reader = std::make_unique<InputReader>(
        inputs_cfg, cfg.engine.name, symbols, venue_names, *input_ring, [&feed] { feed.notify(); });
    if (auto r = input_reader->open(); !r) {
      std::fprintf(stderr, "%s: [[inputs]] %s\n", prog, r.error().c_str());
      return kExitConfig;
    }
  }
  for (const OutputStreamSpec& o : inputs_cfg.outputs) {
    const std::string path = output_ring_path(cfg.engine.name, o.name);
    ::unlink(path.c_str());
    auto r = ShmRing::create(path, o.ring_bytes);
    if (!r) {
      std::fprintf(stderr, "%s: [[outputs]] %s: %s\n", prog, o.name.c_str(), r.error().c_str());
      return kExitConfig;
    }
    output_rings.push_back(std::make_unique<ShmRing>(std::move(*r)));
    output_paths.push_back(path);
    FASTMM_LOG_INFO(
        "output {}: ring {} ({} bytes, schema {})", o.name, path, o.ring_bytes, o.schema.to_text());
  }
  struct OutputFiles {
    const std::vector<std::string>* paths;
    ~OutputFiles() {
      for (const std::string& p : *paths) ::unlink(p.c_str());
    }
  } output_files{&output_paths};
  if (custom != nullptr) {
    for (MsgRing* const ring : custom->inputs) {
      if (!feed.add_ring(ring)) {
        std::fprintf(stderr, "%s: too many engine input rings\n", prog);
        return kExitConfig;
      }
    }
  }
  // Destroyed before `feed`, on every return: the caller's producers stop waking it first.
  struct WakerGuard {
    const live::LiveStrategy* s;
    ~WakerGuard() {
      if (s != nullptr && s->set_waker) s->set_waker({});
    }
  } waker_guard{custom};
  if (custom != nullptr && custom->set_waker) custom->set_waker([&feed] { feed.notify(); });
  Wake wake_ctx{&slots, cfg.spin_mode() == SpinMode::Busy};
  const net::ReactorBackend net_backend =
      via_gateway ? net::ReactorBackend::Epoll : resolve_net_backend(cfg);
  if (!via_gateway && !warm) read_previous();
  // The venues of this process as restore_positions treats them.
  const auto restore_venues = [&] {
    std::vector<RestoreVenue> rv;
    for (std::size_t i = 0; i < slots.size(); ++i) {
      const venues::VenueEntry* entry = venues::VenueRegistry::instance().find(cfg.venues[i].kind);
      rv.push_back({slots[i]->venue->name(),
                    entry != nullptr && entry->caps.executions,
                    entry != nullptr && entry->caps.position_snapshot});
    }
    return rv;
  };
  for (std::size_t i = 0; i < slots.size(); ++i) {
    VenueSlot& s = *slots[i];
    const VenueId vid{static_cast<std::uint8_t>(i)};
    wire_venue_slot(s, vid, cfg, net_backend, symbols, instruments, &tsc_pub);
    // Copies with cores of their own get threads and rings of their own; single: the engine thread
    // runs them with the venue.
    const std::size_t copy_threads_before = copy_threads.size();
    wire_md_copies(s, i, cfg, net_backend, cfg.single_threaded() ? nullptr : &copy_threads);
    // Orders first: order events must not wait behind a burst of market data.
    static_cast<void>(feed.add_ring(s.order_ring.get()));
    static_cast<void>(feed.add_ring(s.md_ring.get()));
    for (std::size_t k = copy_threads_before; k < copy_threads.size(); ++k) {
      if (!feed.add_ring(copy_threads[k]->ring.get())) {
        std::fprintf(stderr, "%s: too many engine input rings (md_copy_cpus)\n", prog);
        return kExitConfig;
      }
    }
    const bool replace = s.venue->caps().supports_replace && cfg.venues[i].supports_replace;
    transport.set_venue(vid, s.outbound.get(), replace);
    transport.set_budget_source(vid, &s.venue->budget_source());
    if (replace) replace_venues |= std::uint64_t{1} << i;
    const venues::VenueEntry* entry = venues::VenueRegistry::instance().find(cfg.venues[i].kind);
    if (entry != nullptr && entry->caps.executions && !opts.dry_run && !cfg.venues[i].public_only)
      await_venues |= VenueMask{1} << i;
    if (entry != nullptr && entry->caps.adopt_orders && !opts.dry_run && !cfg.venues[i].public_only)
      adopt_capable |= VenueMask{1} << i;
  }
  if (via_gateway) {
    // An adaptive gateway's network threads block in their reactors: wake them after a push.
    if (gateway->gateway_blocks())
      transport.set_wake_hook(&GatewayClient::wake_venue, gateway.get());
    for (GatewayVenue& v : gateway->venues()) {
      static_cast<void>(feed.add_ring(v.order.get()));
      static_cast<void>(feed.add_ring(v.md.get()));
      transport.set_venue(v.id, v.outbound.get(), v.replace);
      if (v.replace) replace_venues |= std::uint64_t{1} << v.id.value;
      if (v.executions && !opts.dry_run) await_venues |= venue_mask(v.id);
    }
    if (previous && cfg.engine.restore_position) {
      std::vector<RestoreVenue> rv;
      for (const GatewayVenue& v : gateway->venues()) rv.push_back({v.name, v.executions});
      restore_positions(
          *previous,
          instruments,
          rv,
          [&](std::size_t, const ReconcileMsg& m) {
            if (!control_ring.try_push(&m, m.hdr.len))
              FASTMM_LOG_ERROR("control ring full: a restored position was dropped");
          },
          [](std::size_t, const ResumePlan&) {});
    }
    // The strategy is not asked to quote what another attachment trades (a scoped pull, as
    // `fastmm-ctl pull --instrument` sends it; journaled like any control message).
    for (const InstrumentId id : not_mine) {
      ControlMsg m{};
      init_header(m, EventType::Control, id, instruments.get(id).venue);
      m.command = ControlCommand::PullQuotes;
      if (!control_ring.try_push(&m, m.hdr.len))
        FASTMM_LOG_ERROR("control ring full: an instrument of another strategy stays quotable");
    }
  } else {
    if (previous && cfg.engine.restore_position) {
      const std::vector<RestoreVenue> rv = restore_venues();
      if (const int rc =
              check_restored(*previous, restored_instruments(instruments, rv), cfg, opts);
          rc != 0)
        return rc;
      restore_positions(
          *previous,
          instruments,
          rv,
          [&](std::size_t i, const ReconcileMsg& m) {
            static_cast<void>(slots[i]->order_sink.push(m.hdr));
          },
          [&](std::size_t i, const ResumePlan& plan) {
            slots[i]->venue->resume_executions(plan.since_ms, plan.known);
            if (!plan.next_ids.empty()) slots[i]->venue->resume_trade_ids(plan.next_ids);
            if (!plan.known_after.empty())
              slots[i]->venue->resume_known_trade_ids(plan.known_after);
          });
    }
    transport.set_wake_hook(&wake_venue, &wake_ctx);
  }

  // ---- engine + journal -------------------------------------------------------------------
  RunnerDeps deps;
  deps.engine.session_id = static_cast<std::uint64_t>(wall_now().ns);
  deps.engine.rng_seed = cfg.engine.rng_seed;
  // Attached: the gateway gave this session its epoch, unique among the strategies trading on its
  // venues. Otherwise the epoch file's next. Best effort: SessionEpochStore reports its own error
  // if the file cannot be written.
  if (const std::filesystem::path epoch(cfg.engine.epoch_file);
      !gateway && epoch.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(epoch.parent_path(), ec);
    if (ec) {
      const std::string dir = epoch.parent_path().string();
      const std::string why = ec.message();
      FASTMM_LOG_WARN("cannot create session epoch directory {}: {}",
                      std::string_view(dir),
                      std::string_view(why));
    }
  }
  // A missing epoch file starts the counter at 1: refused while the store holds sessions whose
  // client order ids it would reuse.
  if (std::error_code ec;
      !gateway && !opts.dry_run && !std::filesystem::exists(cfg.engine.epoch_file, ec) && !ec) {
    const store::Recovery* rec = previous ? &*previous : stored();
    if (rec != nullptr) {
      if (const RestartRefusal r = check_epoch_file(*rec, cfg.engine.epoch_file)) {
        std::fprintf(stderr, "%s: %s\n", prog, r.message.c_str());
        return r.exit_code;
      }
    }
  }
  bool epoch_wrapped = false;
  const auto epoch = gateway ? Result<std::uint16_t, std::string>(gateway->session_epoch())
                             : SessionEpochStore::next_epoch(cfg.engine.epoch_file, &epoch_wrapped);
  if (!epoch) {
    // Fail closed: without a fresh epoch this session would reuse another one's client order ids.
    std::fprintf(stderr, "%s: %s\n", prog, epoch.error().c_str());
    return kExitConfig;
  }
  if (epoch_wrapped)
    FASTMM_LOG_WARN(
        "session epoch has cycled past 65535: client order ids of sessions that long ago can "
        "repeat");
  deps.engine.session_epoch = *epoch;
  deps.engine.max_events_per_step = cfg.engine.max_events_per_step;
  deps.engine.crossed_grace = milliseconds(cfg.engine.crossed_grace_ms);
  deps.engine.ack_timeout = milliseconds(cfg.engine.ack_timeout_ms);
  deps.engine.flatten_interval = milliseconds(cfg.engine.flatten_interval_ms);
  deps.engine.flatten_timeout = milliseconds(cfg.engine.flatten_timeout_ms);
  deps.engine.flatten_slippage_bps = cfg.engine.flatten_slippage_bps;
  deps.engine.cancel_unknown_own = cfg.engine.cancel_unknown == "own";
  deps.engine.base_flows = base_flows_of(cfg.engine.base_flows);
  deps.engine.base_flows_settle = seconds(cfg.engine.base_flows_settle_s);
  deps.engine.base_flows_from_zero = cfg.engine.base_flows_from == "zero";
  deps.engine.md_on_demand = cfg.engine.md_on_demand;
  deps.engine.md_release = seconds(cfg.engine.md_release_s);
  deps.engine.order_slots = static_cast<std::size_t>(cfg.engine.order_slots);
  deps.engine.max_instruments = table_room;
  deps.engine.expiry_pull = seconds(cfg.engine.expiry_pull_s);
  deps.engine.queue_conservatism_bps = std::llround(cfg.engine.queue_conservatism * 10'000.0);
  deps.engine.max_param_age = milliseconds(cfg.strategy.max_param_age_ms);
  deps.engine.markout_ms = cfg.engine.markout_ms;
  deps.engine.state_file = cfg.strategy.state_file;
  deps.engine.state_interval = seconds(cfg.strategy.state_interval_s);
  deps.engine.checkpoint_interval = seconds(cfg.engine.checkpoint_s);
  if (!cfg.strategy.state_file.empty() && !warm) {
    // A warm standby reads it when it takes over (ControlCommand::TakeOver), after the session
    // before it has written it last.
    // The strategy's state from the last session; no file is a first start. An unreadable one is
    // a configuration error: trading on fresh state when the operator meant otherwise is not.
    auto loaded = read_strategy_state(
        cfg.strategy.state_file, deps.engine.initial_state, deps.engine.initial_state_version);
    if (!loaded) {
      std::fprintf(stderr, "%s: %s\n", prog, loaded.error().c_str());
      return kExitConfig;
    }
    if (!*loaded)
      FASTMM_LOG_INFO("strategy state file {} does not exist yet", cfg.strategy.state_file);
  }
  deps.engine.latency_publish_interval = milliseconds(cfg.engine.latency_publish_ms);
  deps.engine.cpu = cfg.engine.cpu;
  deps.engine.spin_mode = cfg.spin_mode();
  deps.engine.risk = cfg.risk_limits();
  deps.engine.fill_cluster = cfg.fill_cluster_config();
  deps.engine.hazard = hazard_config(cfg, instruments, venue_names);
  deps.engine.windows = window_config(cfg, instruments, venue_names);
  deps.engine.inputs = inputs_cfg;
  for (const std::unique_ptr<ShmRing>& ring : output_rings) {
    deps.engine.inputs.sinks.push_back(
        OutputSink{ring.get(), [](void* ctx, const InputWire& w) noexcept {
                     return static_cast<ShmRing*>(ctx)->try_push(&w, w.len);
                   }});
  }
  deps.engine.reduce_only = cfg.risk.reduce_only;
  deps.engine.reduce_only_venues = cfg.reduce_only_venues();
  deps.engine.quotes = cfg.quote_params();
  deps.engine.capacity = cfg.capacity_config();
  deps.engine.fx = fx_plan;
  deps.engine.fees = fees;
  deps.engine.balance = balance_config(cfg, &instruments, &venue_names);
  deps.engine.collateral = cfg.collateral_plan(&venue_names);
  deps.engine.venue_names = venue_names;
  deps.engine.perp = perp_config(cfg);
  deps.engine.factors = factor_plan;
  // A dry run quotes on paper (live/paper_venue.hpp): the engine runs as it would live. A strategy
  // attached to a gateway has no venue of its own to put paper in front of, and does not quote.
  deps.engine.quoting_enabled = !(opts.dry_run && via_gateway);
  deps.engine.await_reconcile = await_venues;
  // [engine] succession = "adopt": an earlier session's orders are adopted where they can be, at
  // a first reconciliation that comes before anything is sent.
  if (cfg.engine.succession == "adopt") {
    deps.engine.adopt_venues = adopt_capable & await_venues;
    if (deps.engine.adopt_venues == 0)
      FASTMM_LOG_WARN(
          "[engine] succession = \"adopt\": no venue of this session can adopt orders; an "
          "earlier session's are cancelled");
  }
  deps.engine.pools = cfg.pool_plan();
  deps.engine.homes = pool_homes(cfg, instruments);
  // A sweep runs only on the pools resolved above (a key, or a dry run of the lane).
  for (std::size_t v = 0; v < deps.engine.homes.lane.size(); ++v) {
    LaneConfig& lc = deps.engine.homes.lane[v];
    const bool runs = std::any_of(lane_pools.begin(), lane_pools.end(), [&](const std::string& n) {
      return cfg.venue_id(n).value == v;
    });
    lc.sweep = runs ? SweepMode::On : SweepMode::Off;
  }
  for (const VenueSection& v : cfg.venues) {
    if (!v.pool_of.empty())
      FASTMM_LOG_INFO("venue {} is an account of pool {}: orders, no market data of its own",
                      v.name,
                      v.pool_of);
  }
  deps.instruments = &instruments;
  deps.params = cfg.strategy.params;

  ++kill_state.sessions;
  deps.engine.pnl_carry = kill_state.carry();

  // ---- storage backend ([storage] backend) ------------------------------------------------
  // The engine hands fills, orders, positions and kill events to a ring, exactly as it does the
  // journal; a StoreThread turns them into rows. "none" costs nothing: no ring, no thread, and
  // the engine's RecordWriter is disabled.
  const std::string backend_name = store::configured_backend(cfg.storage);
  std::unique_ptr<MsgRing> record_ring;
  std::unique_ptr<store::StoreThread> store_thread;
  if (backend_name != store::kNoBackend) {
    const auto ring_bytes =
        static_cast<std::size_t>(cfg.storage.get_int("ring_bytes", std::int64_t{4} * 1024 * 1024));
    record_ring = std::make_unique<MsgRing>(ring_size(ring_bytes));
    deps.record_ring = record_ring.get();
  }
  // Opens the backend; a warm standby once it holds the lock (the session before it writes the
  // same store until then). The engine's records wait in the ring.
  const auto make_store = [&]() -> int {
    if (backend_name == store::kNoBackend) return 0;
    store::register_builtin_backends();
    auto& registry = store::StoreRegistry::instance();
    auto backend = registry.make_backend(backend_name);
    if (backend == nullptr) {
      std::fprintf(stderr,
                   "%s: [storage] backend = \"%s\" is not registered (have %s)\n",
                   prog,
                   backend_name.c_str(),
                   registry.names().c_str());
      return kExitConfig;
    }
    store::BackendOptions bopts;
    bopts.config = &cfg.storage;
    bopts.engine_name = cfg.engine.name;
    bopts.default_dir = cfg.engine.journal_dir;
    // Fail closed: an operator who does not want a store sets backend = "none" rather than
    // starting a session whose record silently goes nowhere.
    if (auto r = backend->open(bopts); !r) {
      std::fprintf(stderr, "%s: [storage] %s\n", prog, r.error().c_str());
      return kExitConfig;
    }
    store_thread = std::make_unique<store::StoreThread>(*record_ring, std::move(backend));
    FASTMM_LOG_INFO("storage: {}", backend_name);
    return 0;
  };
  if (!warm) {
    if (const int rc = make_store(); rc != 0) return rc;
  }

  // ---- fill audit ([venues.<name>] fill_audit_interval_s) ---------------------------------
  // The venue's trade history against the store: the store holds what the engine booked, and the
  // venue runs in this process.
  std::unique_ptr<store::Reader> audit_reader;
  std::unique_ptr<FillAuditor> auditor;
  std::vector<std::size_t> audit_index(cfg.venues.size(), SIZE_MAX);  // venue -> auditor target
  {
    std::vector<FillAuditTarget> targets;
    for (std::size_t i = 0; i < cfg.venues.size(); ++i) {
      const VenueSection& v = cfg.venues[i];
      if (v.fill_audit_interval_s <= 0) continue;
      if (via_gateway) {
        FASTMM_LOG_WARN("{}: fill_audit_interval_s is ignored: the venue runs in the gateway",
                        v.name);
        continue;
      }
      if (opts.dry_run || v.public_only) continue;  // no account to audit
      if (backend_name == store::kNoBackend || !store_thread) {
        std::fprintf(stderr,
                     "%s: venues.%s.fill_audit_interval_s compares the venue's executions with "
                     "the store's: it needs [storage] (backend is \"none\")\n",
                     prog,
                     v.name.c_str());
        return kExitConfig;
      }
      if (!slots[i]->venue->can_audit_executions()) {
        std::fprintf(stderr,
                     "%s: venues.%s.fill_audit_interval_s: kind \"%s\" has no fill audit\n",
                     prog,
                     v.name.c_str(),
                     v.kind.c_str());
        return kExitConfig;
      }
      FillAuditTarget t;
      t.venue = v.name;
      t.connector = slots[i]->venue.get();
      t.post = [r = slots[i]->reactor.get()](std::function<void()> task) {
        r->post(std::move(task));
      };
      t.interval_ms = std::int64_t{v.fill_audit_interval_s} * 1000;
      t.lag_ms = std::int64_t{v.fill_audit_lag_s} * 1000;
      t.book = v.fill_audit_mode == "book";
      audit_index[i] = targets.size();
      targets.push_back(std::move(t));
    }
    if (!targets.empty()) {
      audit_reader = store::StoreRegistry::instance().make_reader(backend_name);
      store::BackendOptions ropts;
      ropts.config = &cfg.storage;
      ropts.engine_name = cfg.engine.name;
      ropts.default_dir = cfg.engine.journal_dir;
      ropts.read_only = true;
      if (audit_reader == nullptr) {
        std::fprintf(stderr,
                     "%s: [storage] backend \"%s\" cannot be queried: no fill audit\n",
                     prog,
                     backend_name.c_str());
        return kExitConfig;
      }
      if (auto r = audit_reader->open(ropts); !r) {
        std::fprintf(stderr, "%s: fill audit: %s\n", prog, r.error().c_str());
        return kExitConfig;
      }
      store::Reader* reader = audit_reader.get();
      const std::string engine_name = cfg.engine.name;
      auditor = std::make_unique<FillAuditor>(
          std::move(targets),
          [reader, engine_name](
              const std::string& venue, std::int64_t from_ms, std::int64_t to_ms) {
            store::BookedFillQuery q;
            q.engine = engine_name;
            q.venue = venue;
            q.from_ms = from_ms;
            q.to_ms = to_ms;
            return reader->booked_fills(q);
          },
          wall_now().ns / 1'000'000);
      for (std::size_t i = 0; i < auditor->size(); ++i) {
        const FillAuditTarget& t = auditor->target(i);
        FASTMM_LOG_INFO("{}: fill audit every {} s, {} s back ({})",
                        t.venue,
                        t.interval_ms / 1000,
                        t.lag_ms / 1000,
                        t.book ? "book what is missing" : "report");
      }
    }
  }

  std::unique_ptr<MsgRing> journal_ring;
  std::unique_ptr<JournalFileWriter> journal;
  std::string journal_path;
  const bool journaling = !opts.no_journal && (!opts.journal_path.empty() || cfg.engine.journal);
  // [engine] journal_retention_days, journal_max_total_bytes: before the new journal takes its
  // room; then, with journal_compress too, the archiver every minute (core/journal_archive.hpp).
  JournalRetention retention;
  retention.compress = cfg.engine.journal_compress == "zstd";
  retention.retention_days = cfg.engine.journal_retention_days;
  retention.max_total_bytes = cfg.engine.journal_max_total_bytes;
  std::unique_ptr<JournalArchiver> archiver;
  if (journaling && (retention.retention_days > 0 || retention.max_total_bytes > 0)) {
    const JournalSweep s = sweep_journals(cfg.engine.journal_dir, retention, /*compress=*/false);
    if (s.removed_old + s.removed_cap != 0)
      FASTMM_LOG_INFO(
          "journal retention: {} file(s) removed from {} ({} older than {} day(s), {} over the "
          "{}-byte cap); {} bytes of journals left",
          s.removed_old + s.removed_cap,
          cfg.engine.journal_dir,
          s.removed_old,
          retention.retention_days,
          s.removed_cap,
          retention.max_total_bytes,
          s.total_bytes);
    if (s.over_cap)
      FASTMM_LOG_WARN(
          "journal retention: the journals in {} total {} bytes, over "
          "journal_max_total_bytes, and the rest are in use",
          cfg.engine.journal_dir,
          s.total_bytes);
    if (!s.error.empty()) FASTMM_LOG_WARN("journal retention: {}", std::string_view(s.error));
  }
  if (journaling) {
    std::string path = opts.journal_path;
    if (path.empty()) {
      path = cfg.engine.journal_dir + "/" + cfg.engine.name + "-" +
             std::to_string(deps.engine.session_id) + ".fmj";
    }
    const std::filesystem::path p(path);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path());
    journal_ring = std::make_unique<MsgRing>(ring_size(cfg.engine.journal_ring_bytes));
    // Everything a replay needs besides the events: the effective configuration (secrets
    // omitted) and the session settings that do not come from it.
    const std::string effective = recorded.effective_toml();
    JournalSessionInfo info;
    info.session_id = deps.engine.session_id;
    info.start_ts = wall_now();
    info.tsc = clock.calibration();
    info.config_hash = Config::text_hash(effective);
    info.rng_seed = deps.engine.rng_seed;
    info.strategy = strategy_name;
    info.instruments = &instruments;
    info.has_session = true;
    info.session_epoch = deps.engine.session_epoch;
    info.quoting_enabled = deps.engine.quoting_enabled;
    info.replace_venues = replace_venues;
    info.await_reconcile = await_venues;
    info.adopt_venues = deps.engine.adopt_venues;
    info.config_toml = effective;
    info.params = param_schema;
    if (custom != nullptr) info.strategy_meta = custom->meta;
    JournalOptions jopts;
    static_cast<void>(parse_journal_sync(cfg.engine.journal_sync, jopts.sync));  // validated
    jopts.max_bytes = cfg.engine.journal_max_bytes;
    journal = std::make_unique<JournalFileWriter>(*journal_ring, path, info, jopts);
    if (!journal->ok()) {
      std::fprintf(stderr, "%s: cannot open journal %s\n", prog, path.c_str());
      return kExitRuntime;
    }
    deps.journal_ring = journal_ring.get();
    journal_path = path;
    FASTMM_LOG_INFO("journal: {} (sync {}, rotate at {} bytes, 0 = never)",
                    path,
                    to_string(jopts.sync),
                    jopts.max_bytes);
    if (cfg.shadow.enabled && !opts.dry_run) start_shadow(cfg, opts);
  }

  LiveBackend backend{&clock, &transport, &feed};
  deps.backend = &backend;
  std::unique_ptr<IEngineRunner> runner;
  try {
    runner = custom != nullptr
                 ? custom->make(deps)
                 : StrategyRegistry::instance().make(strategy->name, TransportKind::Live, deps);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s: %s\n", prog, e.what());
    return kExitConfig;
  }
  if (runner == nullptr) {
    std::fprintf(stderr,
                 "%s: cannot build a live runner for '%s'\n",
                 prog,
                 std::string(strategy_name).c_str());
    return kExitConfig;
  }
  if (const std::string bad = state_version_error(*runner,
                                                  cfg.strategy.state_file,
                                                  deps.engine.initial_state.size(),
                                                  deps.engine.initial_state_version);
      !bad.empty()) {
    std::fprintf(stderr, "%s: %s\n", prog, bad.c_str());
    return kExitConfig;
  }

  // ---- pool treasuries -------------------------------------------------------------------
  // fm-treasury reads the engine's balance table, and sends transfers through the pool's primary
  // (live/treasury_thread.hpp). The ledger of each is read now: a transfer an earlier process left
  // in flight is asked for before anything new is planned.
  std::unique_ptr<TreasuryThread> treasury;
  if (!treasury_pools.empty() || !planner_pools.empty() || !lane_pools.empty()) {
    std::vector<TreasuryThread::Pool> pools;
    const auto venue_of = [&slots](VenueId v) -> venues::Venue* {
      return v.value < slots.size() ? slots[v.value]->venue.get() : nullptr;
    };
    const auto refresh = [&slots](VenueId v) {
      if (v.value >= slots.size()) return;
      venues::Venue* venue = slots[v.value]->venue.get();
      slots[v.value]->reactor->post([venue] { venue->request_balances(); });
    };
    for (const std::string& name : treasury_pools) {
      TreasuryConfig tc = cfg.treasury_config(name);
      const VenueId primary = cfg.venue_id(name);
      if (!tc.dry_run && !slots[primary.value]->venue->caps().internal_transfer) {
        std::fprintf(stderr,
                     "%s: venues.%s.treasury: the connector has no transfer credentials "
                     "(transfer_api_key_env / transfer_api_secret_env); set them or dry_run = "
                     "true\n",
                     prog,
                     name.c_str());
        return kExitConfig;
      }
      auto t = std::make_unique<Treasury>(std::move(tc));
      if (auto r = t->open(); !r) {
        std::fprintf(stderr, "%s: venues.%s.treasury: %s\n", prog, name.c_str(), r.error().c_str());
        return kExitConfig;
      }
      const TreasuryConfig& c = t->config();
      FASTMM_LOG_INFO(
          "[treasury {}] {} over {} accounts{}: targets={} reserve={} threshold={} max_per_hour={} "
          "min_interval_s={} ledger {}",
          name,
          std::string_view(c.asset),
          c.members.size(),
          c.dry_run ? " (dry run)" : "",
          to_string(c.targets),
          c.reserve,
          c.threshold,
          c.max_per_hour,
          c.min_interval_ns / 1'000'000'000,
          std::string_view(c.state_file));
      auto port = std::make_unique<LiveTreasuryPort>(
          primary, venue_of, refresh, treasury_ring.get(), [&feed] { feed.notify(); });
      pools.push_back({std::move(t), std::move(port)});
    }
    treasury = std::make_unique<TreasuryThread>(
        std::move(pools), [&runner](std::vector<TreasuryBalance>& out) {
          const EngineLiveStats live = runner->live_stats();
          const std::size_t n = std::min<std::size_t>(live.balance_count, kMaxLiveBalances);
          for (std::size_t i = 0; i < n; ++i) {
            const LiveBalance& b = live.balances[i];
            if (b.account != 0) continue;
            TreasuryBalance row;
            row.venue = VenueId{b.venue};
            row.asset.assign(std::string_view(b.asset, ::strnlen(b.asset, sizeof b.asset)));
            row.free = Notional::from_raw(b.free_raw);
            row.locked = Notional::from_raw(b.locked_raw);
            row.known = b.known != 0;
            row.as_of_ns = b.as_of_ns;
            row.transferable = Notional::from_raw(b.transferable_raw);
            out.push_back(row);
          }
        });
    treasury->set_funding([&runner](VenueId primary, std::string_view asset, PoolFunding& out) {
      return runner->pool_funding(primary, asset, out);
    });
    if (!planner_pools.empty()) {
      std::vector<std::unique_ptr<HomePlanner>> planners;
      for (const std::string& name : planner_pools) {
        const VenueId primary = cfg.venue_id(name);
        const PoolPlacement& p = deps.engine.homes.of(primary);
        FASTMM_LOG_INFO("[pool {}] placement={} planner every {} s over {} h, at most {} moves",
                        name,
                        to_string(p.placement),
                        p.plan_interval.ns / 1'000'000'000,
                        static_cast<double>(p.plan_lookback.ns) / 3600e9,
                        p.plan_max_moves);
        planners.push_back(std::make_unique<HomePlanner>(primary, p, deps.engine.homes.pin));
      }
      MsgRing* ring = treasury_ring.get();
      treasury->set_planners(
          std::move(planners),
          [&runner](VenueId primary, PoolLoad& out) { return runner->pool_load(primary, out); },
          [ring, &feed](const ControlMsg& m) {
            if (!ring->try_push(&m, m.hdr.len)) return false;
            feed.notify();
            return true;
          });
    }
    if (!lane_pools.empty()) {
      std::vector<LanePool> lanes;
      std::vector<std::unique_ptr<TreasuryPort>> ports;
      for (const std::string& name : lane_pools) {
        const VenueId primary = cfg.venue_id(name);
        LanePool lp;
        lp.primary = primary;
        lp.cfg = deps.engine.homes.lane_of(primary);
        lp.members = deps.engine.pools.members(primary);
        for (std::size_t k = 0; k < lp.members.size(); ++k)
          lp.names[k] = cfg.venues[lp.members[k].value].name;
        ports.push_back(std::make_unique<LiveTreasuryPort>(
            primary, venue_of, refresh, treasury_ring.get(), [&feed] { feed.notify(); }));
        lp.port = ports.back().get();
        const LaneConfig& c = lp.cfg;
        FASTMM_LOG_INFO(
            "[transfers {}] sweep{}: delay {} ms, dust {} s, at most {} in flight, {}/min {}/h "
            "{}/day, breaker {} s, ledger {}",
            name,
            c.dry_run ? " (dry run: journaled, nothing sent)" : "",
            c.sweep_delay.ns / 1'000'000,
            c.sweep_dust.ns / 1'000'000'000,
            c.max_in_flight,
            c.per_minute,
            c.per_hour,
            c.per_day,
            c.breaker.ns / 1'000'000'000,
            c.state_file);
        lanes.push_back(std::move(lp));
      }
      auto worker = std::make_unique<TransferWorker>(std::move(lanes));
      if (auto r = worker->open(); !r) {
        std::fprintf(stderr, "%s: transfers: %s\n", prog, r.error().c_str());
        return kExitConfig;
      }
      treasury->set_lanes(std::move(worker), std::move(ports), [&runner](LaneIntent& in) {
        return runner->pop_transfer_intent(in);
      });
    }
  }

  const bool single = cfg.single_threaded();
  Inline inline_ctx;
  if (single) {
    if (slots.size() != 1) {
      std::fprintf(stderr, "%s: [engine] threading = \"single\" needs exactly one venue\n", prog);
      return kExitConfig;
    }
    VenueSlot& s = *slots[0];
    inline_ctx.slot = &s;
    inline_ctx.runner = runner.get();
    s.md_sink.set_drain_hook(&inline_drain, &inline_ctx, /*on_commit=*/true);
    s.order_sink.set_drain_hook(&inline_drain, &inline_ctx, /*on_commit=*/false);
    transport.set_direct(&send_direct, s.venue.get());
    if (!cfg.engine.net_cpus.empty())
      FASTMM_LOG_WARN(
          "[engine] threading = \"single\": net_cpus is ignored (the engine thread, "
          "cpu, runs the network loop)");
    if (cfg.engine.net_rt_priority != 0)
      FASTMM_LOG_WARN(
          "[engine] threading = \"single\": net_rt_priority is ignored (rt_priority applies to "
          "the engine thread, which runs the network loop)");
  }

  // ---- threads --------------------------------------------------------------------------
  // Single: the engine thread runs the network loop and net_cpus is ignored.
  confine_other_threads(cpu_layout(cfg, cfg.engine.cpu, !single));
  log_topology(cfg, single, slots);
  // Threads started from here on (journal, network, engine) inherit the timer slack.
  if (cfg.engine.timer_slack_ns > 0) {
    if (set_timer_slack(nanoseconds(cfg.engine.timer_slack_ns))) {
      FASTMM_LOG_INFO("timer slack: {} ns", cfg.engine.timer_slack_ns);
    } else {
      FASTMM_LOG_WARN("timer slack: prctl(PR_SET_TIMERSLACK) refused");
    }
  }
  if (cfg.engine.lock_memory) {
    if (const int err = lock_all_memory(); err != 0) {
      FASTMM_LOG_WARN("lock_memory: mlockall failed: {} (raise ulimit -l / LimitMEMLOCK)",
                      std::strerror(err));
    } else {
      FASTMM_LOG_INFO("lock_memory: all memory locked");
    }
  }
  // Withdrawn when it goes out of scope, after every thread has stopped.
  CpuLatencyRequest cpu_latency;
  if (cfg.engine.cpu_dma_latency_us >= 0) {
    if (const int err = cpu_latency.open(cfg.engine.cpu_dma_latency_us); err != 0) {
      FASTMM_LOG_WARN("cpu_dma_latency: {} not held: {}: {} (needs write access to the device)",
                      cfg.engine.cpu_dma_latency_us,
                      kCpuDmaLatencyPath,
                      std::strerror(err));
    } else if (const std::string driver = cpuidle_driver(); driver == "none") {
      FASTMM_LOG_WARN(
          "cpu_dma_latency: held, but this host has no cpuidle driver, so it changes nothing: an "
          "idle CPU halts (in a VM the hypervisor may take it off the core) and pays the wake-up");
    } else {
      FASTMM_LOG_INFO("cpu_dma_latency: CPUs held at {} us exit latency or less ({})",
                      cfg.engine.cpu_dma_latency_us,
                      driver);
    }
  }
  // Busy threads never idle, but the CPUs that take the NIC's interrupts do, and so does a thread
  // that blocks: each wake-up from a deep state comes that much later.
  if (!cpu_latency.active()) {
    for (const SlowIdleState& s : slow_idle_states(kSlowIdleExitUs)) {
      FASTMM_LOG_WARN(
          "idle states: CPUs {} may enter {} ({} us exit latency): a packet whose interrupt lands "
          "there, or a thread blocked there, waits for the CPU to wake. Set [engine] "
          "cpu_dma_latency_us or disable the state on those CPUs (scripts/host-setup.sh cstates)",
          s.cpus,
          s.name,
          s.exit_us);
    }
  }
  if (cfg.engine.log_irq_affinity) log_irq_affinity(cfg, single);
  if (!signals) signals.emplace();
  // A stop that does not finish in time ends the process anyway (shutdown_guard.hpp).
  ShutdownWatchdog shutdown_watchdog;
  struct WatchdogRegistration {
    explicit WatchdogRegistration(ShutdownWatchdog* w) { g_watchdog.store(w); }
    ~WatchdogRegistration() { g_watchdog.store(nullptr); }
    WatchdogRegistration(const WatchdogRegistration&) = delete;
    WatchdogRegistration& operator=(const WatchdogRegistration&) = delete;
  } const watchdog_registration(&shutdown_watchdog);
  // The control socket's parameter publisher, made before the store opens so the store records
  // the parameters the session starts with.
  std::unique_ptr<ParamPublisher> publisher;
  struct ControlSinkCtx {
    MsgRing* ring;
    RingFeed* feed;
  } control_sink_ctx{&control_ring, &feed};
  const ParamSink control_sink{&control_sink_ctx, [](void* c, const ParamUpdateMsg& m) noexcept {
                                 auto* x = static_cast<ControlSinkCtx*>(c);
                                 if (!x->ring->try_push(&m.hdr, m.hdr.len)) return false;
                                 x->feed->notify();
                                 return true;
                               }};
  if (custom == nullptr && strategy != nullptr && strategy->publisher != nullptr) {
    // The publisher shares the control ring, so a `param` and the `pull` after it reach the
    // engine in the order the operator typed them. This thread is the ring's only producer.
    try {
      publisher = strategy->publisher(control_sink, cfg.strategy.params, instruments.size());
    } catch (const std::exception& e) {
      FASTMM_LOG_WARN("parameter updates are not available: {}", std::string_view(e.what()));
    }
  } else if (custom != nullptr && custom->publisher) {
    try {
      publisher = custom->publisher(control_sink);
    } catch (const std::exception& e) {
      FASTMM_LOG_WARN("parameter updates are not available: {}", std::string_view(e.what()));
    }
  }
  // [ab]: the test's arm changes go out through the control socket's publisher, from this thread.
  std::unique_ptr<AbController> ab;
  if (cfg.ab.enabled()) {
    if (cfg.ab.assignment == "branch") {
      std::fprintf(stderr,
                   "%s: [ab] assignment = \"branch\" runs each arm as a backtest of its own; a "
                   "session runs one market\n",
                   prog);
      return kExitConfig;
    }
    if (!publisher) {
      std::fprintf(stderr,
                   "%s: [ab] needs a strategy whose parameters fastmm-live can update (a "
                   "FASTMM_PARAMS struct)\n",
                   prog);
      return kExitConfig;
    }
    try {
      ab = std::make_unique<AbController>(AbPlan(cfg.ab, instruments, venue_names), *publisher);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "%s: %s\n", prog, e.what());
      return kExitConfig;
    }
    FASTMM_LOG_INFO("[ab] {}: {} arms, assignment {}",
                    cfg.ab.name,
                    cfg.ab.arms.size(),
                    std::string_view(cfg.ab.assignment));
  }
  // [strategy.overrides]: each instrument's own values, published ahead of the first event.
  std::vector<InstrumentParams> overrides;
  try {
    overrides =
        resolve_overrides(cfg.strategy.groups, cfg.strategy.overrides, instruments, venue_names);
  } catch (const ConfigError& e) {
    std::fprintf(stderr, "%s: %s\n", prog, e.what());
    return kExitConfig;
  }
  if (!overrides.empty()) {
    if (!publisher || !publisher->per_instrument()) {
      std::fprintf(stderr,
                   "%s: [strategy.overrides] needs a strategy that keeps a parameter set per "
                   "instrument (ParamScope::PerInstrument, or a Python strategy)\n",
                   prog);
      return kExitConfig;
    }
    for (const InstrumentParams& o : overrides) {
      const std::string_view symbol = instruments.get(o.instrument).symbol.view();
      for (const auto& [name, value] : o.values) {
        if (ab && ab->owns(name)) {
          std::fprintf(stderr,
                       "%s: [strategy.overrides] sets %s for %.*s, which the [ab] arms set\n",
                       prog,
                       name.c_str(),
                       static_cast<int>(symbol.size()),
                       symbol.data());
          return kExitConfig;
        }
      }
      ParamUpdateMsg m{};
      if (auto err = publisher->build(o.values, o.instrument, m)) {
        std::fprintf(stderr,
                     "%s: [strategy.overrides] %.*s: %s\n",
                     prog,
                     static_cast<int>(symbol.size()),
                     symbol.data(),
                     err->c_str());
        return kExitConfig;
      }
    }
  }
  // The overrides not yet published; a full control ring leaves the rest to the next turn.
  std::size_t overrides_sent = overrides.size();
  const auto publish_overrides = [&] {
    while (overrides_sent < overrides.size()) {
      const InstrumentParams& o = overrides[overrides_sent];
      try {
        if (publisher->publish_as(
                o.values, o.instrument, ParamUpdateMsg::Origin::Config, "config") == 0)
          return;
      } catch (const std::invalid_argument& e) {
        FASTMM_LOG_ERROR("[strategy.overrides] {}: {}",
                         instruments.get(o.instrument).symbol.view(),
                         std::string_view(e.what()));
      }
      ++overrides_sent;
    }
  };
  // The session's rows: a warm standby's from when it takes over.
  const auto start_store = [&]() -> int {
    if (!store_thread) return 0;
    store::SessionOpen so;
    so.session_id = deps.engine.session_id;
    so.session_epoch = deps.engine.session_epoch;
    so.started_ns = wall_now().ns;
    so.engine_name = cfg.engine.name;
    so.strategy = std::string(strategy_name);
    so.version = FASTMM_VERSION_STRING;
    so.build_info = build_info();
    so.config_hash = recorded.effective_hash();
    so.config_toml = recorded.effective_toml();
    so.journal_path = journal_path;
    so.host = host_name();
    so.pid = static_cast<std::uint32_t>(::getpid());
    so.dry_run = opts.dry_run;
    so.pnl_carry_raw = kill_state.carry().raw;
    so.venues = venue_names;
    if (cfg.ab.enabled()) {
      so.ab_test = cfg.ab.name;
      for (const AbArmSection& a : cfg.ab.arms) {
        std::string params;
        for (const auto& [k, v] : a.params) {
          if (!params.empty()) params += ' ';
          params.append(k).append("=").append(v);
        }
        so.ab_arms.push_back({a.name, params});
      }
    }
    // The parameter table, and the parameters the session starts with: all of them, defaults
    // included, from the control socket's publisher; the configured ones otherwise.
    if (param_schema != nullptr) {
      for (const ParamDesc& d : *param_schema)
        so.param_table.push_back({d.name, static_cast<std::uint8_t>(d.type)});
    }
    if (publisher) {
      for (const ParamPublisher::Value& v : publisher->values())
        so.params.push_back({v.name, v.text, v.raw, true});
      so.params_complete = true;
    } else {
      for (const auto& [name, value] : cfg.strategy.params)
        so.params.push_back({name, value, 0, false});
    }
    store::Backend& store_backend = store_thread->backend();
    if (auto r = store_backend.session_open(so); !r) {
      std::fprintf(stderr, "%s: [storage] %s\n", prog, r.error().c_str());
      return kExitConfig;
    }
    if (auto r = store_backend.instruments(
            deps.engine.session_id,
            std::span<const Instrument>(instruments.data(), instruments.size()));
        !r) {
      std::fprintf(stderr, "%s: [storage] %s\n", prog, r.error().c_str());
      return kExitConfig;
    }
    store_thread->start();
    return 0;
  };
  if (!warm) {
    if (const int rc = start_store(); rc != 0) return rc;
  }
  // The overrides and the arms the instruments start in, ahead of the first event the engine
  // takes.
  if (!warm) {
    overrides_sent = 0;
    publish_overrides();
  }
  if (ab && !warm) static_cast<void>(ab->poll(wall_now()));
  if (journal) journal->start();
  if (journal && retention.any()) {
    archiver = std::make_unique<JournalArchiver>(cfg.engine.journal_dir, retention);
    archiver->start();
    FASTMM_LOG_INFO("journal archive: {} every minute (compress {}, {} day(s), cap {} bytes)",
                    cfg.engine.journal_dir,
                    cfg.engine.journal_compress,
                    retention.retention_days,
                    retention.max_total_bytes);
  }
  std::thread engine_thread;
  if (single) {
    engine_thread = std::thread(inline_loop, std::ref(inline_ctx), cfg.engine.cpu);
  } else {
    for (auto& s : slots) {
      if (cfg.spin_mode() == SpinMode::Adaptive) s->consumer = &feed.waker();
    }
    for (auto& t : copy_threads) {
      if (cfg.spin_mode() == SpinMode::Adaptive) t->consumer = &feed.waker();
    }
    start_net_threads(slots, cfg, cfg.engine.cpu);
    start_md_copy_threads(copy_threads);
    engine_thread = std::thread([&] { runner->run(); });
    for (std::size_t i = 0; i < slots.size(); ++i) {
      if (!slots[i]->thread.joinable()) continue;  // its group's thread is an earlier venue's
      const std::string name = "fm-net-" + std::to_string(i);
      set_rt_priority(slots[i]->thread, name, "net_rt_priority", cfg.engine.net_rt_priority);
    }
  }
  set_rt_priority(engine_thread, "fm-engine", "rt_priority", cfg.engine.rt_priority);

  if (input_reader) input_reader->start();
  // A warm standby's audit and treasury start with its private channels, when it takes over.
  if (treasury && !warm) treasury->start();
  if (auditor && !warm) auditor->start();

  FASTMM_LOG_INFO(
      "fastmm-live: session {} strategy={} venues={} instruments={} dry_run={} epoch={} net={} "
      "threading={}",
      deps.engine.session_id,
      strategy_name,
      venue_names.size(),
      instruments.size(),
      opts.dry_run,
      deps.engine.session_epoch,
      net::to_string(net_backend),
      std::string_view(cfg.engine.threading));

  // ---- live status for fastmm-top --------------------------------------------------------
  StatusWriter status;
  StatusSnapshot snap;
  std::vector<LiveQuoteInstrument> live_quotes;  // the engine's tables, copied at each publish
  std::vector<LivePerp> live_perps;
  // A warm standby's from when it takes over: until then the file is the running session's.
  const auto open_status = [&] {
    if (opts.no_status) return;
    const std::string path =
        opts.status_path.empty() ? default_status_path(cfg.engine.name) : opts.status_path;
    std::string err;
    if (status.open(path, &err)) {
      FASTMM_LOG_INFO("status: {} (watch with fastmm-top --path {})", path, path);
    } else {
      FASTMM_LOG_WARN("status file {} unavailable: {}", path, err);
    }
  };
  if (owner) open_status();
  snap.pid = static_cast<std::uint32_t>(::getpid());
  snap.session_id = deps.engine.session_id;
  snap.started_ns = wall_now().ns;
  snap.dry_run = opts.dry_run ? 1 : 0;
  set_status_name(snap.engine_name, cfg.engine.name);
  set_status_name(snap.strategy, strategy_name);
  if (cfg.ab.enabled()) {
    set_status_name(snap.ab_test, cfg.ab.name);
    for (std::size_t a = 0; a < cfg.ab.arms.size() && a < kStatusMaxArms; ++a)
      set_status_name(snap.ab_arms[a], cfg.ab.arms[a].name);
  }
  snap.venue_count =
      static_cast<std::uint8_t>(std::min<std::size_t>(venue_names.size(), kStatusMaxVenues));
  set_status_name(snap.tzdata, tzdata_version());
  snap.window_count = static_cast<std::uint32_t>(
      std::min<std::size_t>(deps.engine.windows.rules.size(), kStatusMaxWindows));
  for (std::size_t w = 0; w < snap.window_count; ++w) {
    set_status_name(snap.windows[w].name, deps.engine.windows.rules[w].name);
    snap.windows[w].action = static_cast<std::uint8_t>(deps.engine.windows.rules[w].action);
  }
  const auto control_params_published = [&]() -> std::uint64_t {
    return publisher ? publisher->published() : 0;
  };
  const auto publish_status = [&](StatusRunState state, const EngineLiveStats& live) {
    snap.state = state;
    snap.updated_ns = wall_now().ns;
    snap.events = live.stats.events;
    snap.max_loss_raw = live.max_loss_raw;
    snap.book_updates = live.stats.book_updates;
    snap.orders_sent = live.stats.orders_sent;
    snap.cancels_sent = live.stats.cancels_sent;
    snap.replaces_sent = live.stats.replaces_sent;
    snap.fills = live.stats.fills;
    snap.risk_rejects = live.stats.risk_rejects;
    snap.balance_withheld = live.stats.balance_withheld;
    snap.capacity_priced_out = live.stats.capacity_priced_out;
    snap.capacity_observed = live.stats.capacity_observed;
    snap.estimated_fills = live.stats.estimated_fills;
    snap.estimates_pending = live.stats.estimates_pending;
    snap.estimates_forgotten = live.stats.estimates_forgotten;
    snap.store_enabled = store_thread && owner ? 1 : 0;
    if (store_thread) {
      snap.store_rows = store_thread->backend().rows();
      snap.store_errors = store_thread->backend().errors();
    }
    snap.store_dropped = live.stats.records_dropped;
    if (treasury) snap.treasury = treasury->stats();
    snap.venue_rejects = live.stats.venue_rejects;
    set_status_rejects(snap.risk_reject_reasons, live.stats.risk_rejects_by_reason);
    set_status_rejects(snap.venue_reject_reasons, live.stats.venue_rejects_by_reason);
    snap.quoting_elapsed_ns = live.quoting_elapsed_ns;
    snap.quoting_two_sided_ns = live.quoting_two_sided_ns;
    runner->live_quotes(live_quotes);
    snap.quotes.resize(live_quotes.size());
    for (std::size_t k = 0; k < live_quotes.size(); ++k) {
      StatusQuote& sq = snap.quotes[k];
      sq.q = live_quotes[k];
      const InstrumentId qid{live_quotes[k].instrument};
      set_status_name(
          sq.symbol,
          instruments.contains(qid) ? instruments.get(qid).symbol.view() : std::string_view());
    }
    snap.metric_count = std::min<std::uint32_t>(live.metric_count, kMaxStrategyMetrics);
    for (std::uint32_t k = 0; k < snap.metric_count; ++k) snap.metrics[k] = live.metrics[k];
    snap.risk_tokens = live.risk_tokens;
    snap.risk_token_wait_ns = live.risk_token_wait_ns;
    snap.risk_orders_per_sec = live.risk_orders_per_sec;
    snap.risk_burst = live.risk_burst;
    snap.param_updates = live.param_updates;
    snap.param_last_seq = live.param_last_seq;
    snap.param_last_ns = live.param_last_ns;
    snap.param_last_origin = static_cast<std::uint8_t>(live.param_last_origin);
    std::memcpy(snap.param_last_source, live.param_last_source, sizeof snap.param_last_source);
    snap.param_control_published = control_params_published();
    snap.param_control_applied = live.param_control_seq;
    snap.kills = live.kills;
    snap.venue_kills = live.venue_kills;
    snap.kill_flags = live.kill_flags;
    snap.kill_reason = static_cast<std::uint8_t>(live.kill_reason);
    snap.flatten_state = static_cast<std::uint8_t>(live.flatten_state);
    snap.flatten_instruments_left = live.flatten_instruments_left;
    snap.flatten_orders = live.flatten_orders;
    snap.lanes = live.lanes;
    snap.reduce_only = live.reduce_only;
    snap.reduce_only_venues = live.reduce_only_venues;
    snap.reduce_only_instruments = live.reduce_only_instruments;
    for (std::size_t w = 0; w < snap.window_count; ++w) {
      snap.windows[w].open = ((live.windows_open >> w) & 1U) != 0 ? 1 : 0;
      snap.windows[w].next_edge_s = live.window_edge_s[w];
    }
    snap.realized_pnl_raw = live.stats.realized_pnl_raw;
    snap.unrealized_pnl_raw = live.stats.unrealized_pnl_raw;
    snap.fees_raw = live.stats.fees_raw;
    for (std::size_t u = 0; u < live.factor_count && u < kStatusMaxUnderlyings; ++u) {
      StatusUnderlying& su = snap.underlyings[u];
      set_status_name(su.name, live.underlyings[u].name.view());
      su.net_raw = live.underlyings[u].net_raw;
      su.max_net_raw = live.underlyings[u].max_net_raw;
      su.known = live.underlyings[u].known ? 1 : 0;
    }
    snap.balance_count = std::min<std::uint32_t>(live.balance_count, kStatusMaxBalances);
    for (std::size_t i = 0; i < snap.balance_count; ++i) {
      const LiveBalance& lb = live.balances[i];
      StatusBalance& sb = snap.balances[i];
      set_status_name(sb.asset, std::string_view(lb.asset, ::strnlen(lb.asset, sizeof lb.asset)));
      sb.venue = lb.venue;
      sb.account = lb.account;
      sb.known = lb.known;
      sb.free_raw = lb.free_raw;
      sb.locked_raw = lb.locked_raw;
      sb.total_raw = lb.total_raw;
      sb.equity_raw = lb.equity_raw;
      sb.maintenance_raw = lb.maintenance_raw;
      sb.as_of_ns = lb.as_of_ns;
    }
    runner->live_perps(live_perps);
    snap.perps.resize(live_perps.size());
    for (std::size_t i = 0; i < live_perps.size(); ++i) {
      const LivePerp& lp = live_perps[i];
      const InstrumentId id{lp.instrument};
      to_status_perp(
          snap.perps[i], lp, instruments.contains(id) ? instruments.get(id).symbol.view() : "?");
    }
    for (std::size_t i = 0; i < static_cast<std::size_t>(LatencyInterval::Count); ++i)
      snap.latency[i] = to_status_latency(live.latency.interval[i]);
    for (std::size_t i = 0; i < snap.venue_count; ++i) {
      StatusVenue& sv = snap.venues[i];
      const VenueId vid{static_cast<std::uint8_t>(i)};
      set_status_name(sv.name, venue_names[i]);
      sv.killed = (live.kill_flags & RiskEngine::venue_bit(vid)) != 0 ? 1 : 0;
      sv.kill_reason =
          static_cast<std::uint8_t>(live.venue_kill_reasons[RiskEngine::venue_slot(vid)]);
      if (i >= slots.size()) continue;  // the venue runs in the gateway
      fill_status_venue(slots[i]->venue->status(), sv);
      fill_status_budget(slots[i]->venue->budget_source().load(), sv);
      if (auditor && audit_index[i] != SIZE_MAX) {
        const FillAuditCounters c = auditor->counters(audit_index[i]);
        sv.fill_audits = c.audits;
        sv.fill_audit_failures = c.failures;
        sv.fill_audit_missing = c.missing;
        sv.fill_audit_phantom = c.phantom;
        sv.fill_audit_mismatched = c.mismatched;
        sv.fill_audit_duplicates = c.duplicates;
      }
    }
    if (status.is_open()) status.publish(snap);
  };
  // Writes the cumulative PnL (and latches a max-loss trip) next to the journal, off the engine
  // thread. A write failure does not stop the session.
  KillStateWriter kill_writer(kill_path, "fastmm-live: ");
  // The strategy's state the engine captured (every state_interval_s and at the end): written here,
  // off the engine thread, atomically (write_file_atomic). A failed write is logged and tried again
  // with the next capture.
  std::string state_bytes;
  auto save_strategy_state = [&] {
    if (!owner || cfg.strategy.state_file.empty() || !runner->take_strategy_state(state_bytes))
      return;
    if (auto w = write_strategy_state(
            cfg.strategy.state_file, state_bytes, runner->strategy_state_version());
        !w)
      FASTMM_LOG_ERROR("strategy state: {}", w.error());
  };
  const auto persist_kill = [&](const EngineLiveStats& live) {
    if (!owner) return;  // the running session's file until this one takes over
    KillState st = kill_state;
    st.realized = kill_state.realized + Notional::from_raw(live.stats.realized_pnl_raw);
    st.fees = kill_state.fees + Notional::from_raw(live.stats.fees_raw);
    if (live.kill_reason == KillReason::MaxLoss) {
      st.latched = true;
      st.reason = KillReason::MaxLoss;
    }
    snap.kill_latched = st.latched ? 1 : 0;
    snap.pnl_carry_raw = kill_state.carry().raw;
    if (opts.dry_run) return;  // never the keyed sessions' ledger
    kill_writer.update(st);
  };
  // [risk] max_loss_period = "utc_day": at 00:00 UTC the engine measures net PnL from zero again
  // (ControlCommand::ResetLossBudget, journaled with the rest of its input) and the kill file
  // starts the day's count. A full control ring: tried again on the next status turn.
  const auto roll_loss_period = [&](const EngineLiveStats& live) {
    if (cfg.risk.max_loss_period != "utc_day" || !owner) return;
    const std::int64_t day = utc_day_start(wall_now().ns);
    if (day == kill_state.period_start_ns) return;
    ControlMsg m{};
    init_header(m, EventType::Control, InstrumentId{}, VenueId::invalid());
    m.command = ControlCommand::ResetLossBudget;
    m.hdr.recv_ts = wall_now();
    if (!control_ring.try_push(&m, m.hdr.len)) return;
    feed.notify();
    kill_state.realized = Notional::from_raw(-live.stats.realized_pnl_raw);
    kill_state.fees = Notional::from_raw(-live.stats.fees_raw);
    kill_state.period_start_ns = day;
  };
  persist_kill(runner->live_stats());
  publish_status(StatusRunState::Running, runner->live_stats());

  // ---- control loop -----------------------------------------------------------------------
  const std::int64_t start = steady_now().ns;
  PlannedEnd planned_end("fastmm-live", opts.duration_ns, start, wall_now().ns);
  planned_end.announce(systemd.active());
  snap.ends_ns = planned_end.wall_ns();
  std::int64_t next_tick = start + 1'000'000'000;
  // [logging] status_interval_s: the per-venue status lines every this many ticks (0: never).
  const std::int64_t status_every = cfg.status_interval_s(Logger::instance().to_file());
  std::int64_t ticks = 0;
  constexpr std::int64_t kPaperReportTicks = 5;  // a dry run's quote lines
  const bool paper =
      std::any_of(slots.begin(), slots.end(), [](const auto& s) { return s->paper != nullptr; });
  const std::int64_t recalibrate_ns =
      static_cast<std::int64_t>(cfg.engine.tsc_recalibrate_s) * 1'000'000'000;
  std::int64_t next_recalibration = start + recalibrate_ns;
  if (recalibrate_ns > 0 && !last_tsc.use_tsc)
    FASTMM_LOG_INFO(
        "no invariant TSC: the clock uses clock_gettime; TSC recalibration is off; latency "
        "intervals {}",
        last_tsc.has_rate() ? "use the TSC (constant_tsc)" : "use clock_gettime");
  StopReason reason = StopReason::None;
  // [engine] stall_ms: the engine's heartbeat as last seen, and how long it has stood still.
  const std::int64_t stall_ns = std::int64_t{cfg.engine.stall_ms} * 1'000'000;
  std::uint64_t last_beat = 0;
  std::int64_t beat_still_ns = 0;
  std::int64_t last_turn_ns = steady_now().ns;
  std::string watchdog_cause;
  std::int64_t next_status = start + 250'000'000;
  const bool exit_on_kill = cfg.engine.on_kill != "stay";
  KillReason engine_kill = KillReason::None;  // the unrequested global kill, once seen
  std::int64_t next_kill_reminder = 0;
  std::uint64_t reported_venue_kills = 0;  // venue kill bits already logged
  // A store that fails or drops records leaves the next start an incomplete record to restore
  // from: logged when it first happens, and with [storage] kill_on_failure the kill switch trips
  // (KillReason::StoreFailure) on every new failure.
  const bool kill_on_store_failure = cfg.storage.get_bool("kill_on_failure", false);
  std::uint64_t store_faults = 0;  // errors + dropped records already acted on
  const auto check_store = [&](const EngineLiveStats& live) {
    if (!store_thread || !owner) return;
    const std::uint64_t errors = store_thread->backend().errors();
    const std::uint64_t dropped = live.stats.records_dropped;
    if (errors + dropped <= store_faults) return;
    const bool first = store_faults == 0;
    store_faults = errors + dropped;
    if (kill_on_store_failure && (live.kill_flags & 1U) == 0) {
      FASTMM_LOG_ERROR(
          "store: {} write error(s), {} record(s) dropped and [storage] kill_on_failure = true: "
          "tripping the kill switch",
          errors,
          dropped);
      if (!push_control(
              control_ring, ControlCommand::TripKill, VenueId::invalid(), kTripKillStoreFailure))
        FASTMM_LOG_ERROR("control ring full: the store failure did not trip the kill switch");
      feed.notify();
    } else if (first) {
      FASTMM_LOG_ERROR(
          "store: {} write error(s), {} record(s) dropped: a restart restores positions from an "
          "incomplete record",
          errors,
          dropped);
    }
  };

  // ---- control socket ---------------------------------------------------------------------
  // Everything an operator can do to a running session besides the signals, over an AF_UNIX
  // socket this thread owns (live/control_socket.hpp). The commands that change what the engine
  // does become messages on the control ring, so the journal records them and a replay
  // reproduces them.
  const auto clear_kill = [&] {
    if (!push_control(control_ring, ControlCommand::ResetKill)) return false;
    feed.notify();
    kill_state.latched = false;
    kill_state.reason = KillReason::None;
    engine_kill = KillReason::None;
    reported_venue_kills = 0;
    return true;
  };
  // Pushes onto the control ring and wakes an engine blocked while idle (adaptive spin).
  ControlPlane plane;
  plane.instruments = &instruments;
  plane.limits = cfg.risk_limits();
  plane.check_balance = cfg.risk.check_balance;
  plane.totals_one_currency = fx_plan.active() || !instruments.settlement_mix().mixed();
  // The plan's factors, by the index the engine gives them (a factor the wildcard makes while the
  // session runs is not among them).
  for (const FactorDef& f : factor_plan.factors)
    plane.underlyings.push_back({std::string(f.name.view()), f.max_net});
  plane.submit = [&](const EventHeader& h) {
    if (!control_ring.try_push(&h, h.len)) return false;
    feed.notify();
    return true;
  };
  plane.home_refusal = [&](InstrumentId id, VenueId account) -> std::string {
    const PoolPlan pools = cfg.pool_plan();
    const VenueId primary = instruments.get(id).venue;
    if (!pools.pooled(primary) || !deps.engine.homes.of(primary).configured)
      return "the instrument's venue has no [venues.<primary>.pool] table";
    if (!pools.admits(primary, account)) return "that account is not in the instrument's pool";
    return {};
  };
  plane.venue = [&](std::string_view name, VenueId& out) {
    for (std::size_t i = 0; i < venue_names.size(); ++i) {
      if (venue_names[i] != name) continue;
      out = VenueId{static_cast<std::uint8_t>(i)};
      return true;
    }
    return false;
  };
  plane.venue_names = &venue_names;
  if (!via_gateway) {
    plane.listing = [&, cap = instruments.room()](VenueId v) -> std::string {
      const VenueId primary = cfg.pool_plan().primary(v);
      if (primary.value >= slots.size() || !slots[primary.value]->venue->caps().listing)
        return "this venue cannot list symbols while the session runs";
      if (instruments.size() >= cap ||
          instruments.size() >= static_cast<std::size_t>(cfg.engine.max_instruments))
        return fmt::format(
            "the table holds {} instruments, as many as [engine] max_instruments "
            "allows ({})",
            instruments.size(),
            cfg.engine.max_instruments);
      return {};
    };
  }
  plane.request_stop = [&] {
    if (reason == StopReason::None) reason = StopReason::Stop;
  };
  // `handoff keep`: the venues whose orders stay for the successor to adopt (0: every order is
  // cancelled, as for any stop).
  VenueMask handover_kept = 0;
  plane.handoff = [&](bool keep) -> ControlPlane::Handoff {
    // Without the lock a successor cannot tell when this session is done with the account.
    if (!instance_lock.held())
      return {"this session holds no instance lock ([engine] instance_lock = true or --standby)",
              0};
    if (reason == StopReason::None) {
      reason = StopReason::Handoff;
      if (keep && !gateway) handover_kept = adopt_capable;
    }
    return {{}, handover_kept};
  };
  plane.succession = [&]() -> std::string {
    if (!owner) return "ok waiting (a standby that has not taken over)\n";
    const std::uint64_t st = runner->succession();
    if ((st & kSuccessionSettled) == 0) return "ok waiting\n";
    return fmt::format("ok settled adopted={}\n", st & 0xFFFF'FFFFU);
  };
  plane.journal = [&]() -> std::string {
    if (journal_path.empty()) return {};
    std::error_code ec;
    const std::filesystem::path abs = std::filesystem::absolute(journal_path, ec);
    return ec ? journal_path : abs.string();
  };
  plane.clear_kill = [&] {
    FASTMM_LOG_WARN("control socket: clearing the kill switch and resuming quoting");
    return clear_kill();
  };
  plane.status = [&] {
    std::string out = format_status(snap, wall_now().ns, /*color=*/false);
    const RiskLimits& l = plane.limits;
    const auto dec = [](auto v) {
      char buf[48];
      const std::size_t n = v.to_decimal(buf);
      return std::string(buf, n);
    };
    out += fmt::format(
        "limits     max_order_qty={} max_order_notional={} max_position={} max_open_orders={} "
        "price_collar_bps={} fat_finger_bps={} stale_md_ms={} max_loss={} max_gross_notional={} "
        "max_net_notional={} orders_per_sec={} burst={} stp={} max_feed_lag_ms={} "
        "check_balance={}\n",
        dec(l.max_order_qty),
        dec(l.max_order_notional),
        dec(l.max_position),
        l.max_open_orders,
        l.price_collar_bps,
        l.fat_finger_bps,
        l.stale_md.millis(),
        dec(l.max_loss),
        dec(l.max_gross_notional),
        dec(l.max_net_notional),
        l.orders_per_sec,
        l.burst,
        l.stp,
        l.max_feed_lag_ms,
        plane.check_balance);
    for (const auto& [name, max_net] : plane.underlyings)
      out += fmt::format("limits     underlying.{}.max_net={}\n", name, dec(max_net));
    if (sentinel) {
      const SentinelClient::Counters c = sentinel->counters();
      const std::int64_t left = sentinel->until() - steady_now().ns;
      out += fmt::format(
          "sentinel   {} lease={} left_ms={} sent={} granted={} pending={} dropped={} rtt_us={}\n",
          cfg.engine.sentinel,
          left > 0 ? "held" : "lost",
          left > 0 ? left / 1'000'000 : 0,
          c.sent,
          c.granted,
          c.pending,
          c.dropped,
          c.last_rtt_ns / 1000);
    }
    return out;
  };
  // `params`: the control socket's sequence numbers as the engine reports them now, then the
  // values.
  const auto describe_params = [&](InstrumentId inst) {
    const EngineLiveStats live = runner->live_stats();
    const std::uint64_t published = publisher ? publisher->published() : 0;
    const std::uint64_t applied = live.param_control_seq;
    const std::string_view source(live.param_last_source,
                                  strnlen(live.param_last_source, sizeof live.param_last_source));
    std::string out = fmt::format(
        "published={} applied={} pending={} engine_updates={} last_seq={} last_origin={} "
        "last_source={}",
        published,
        applied,
        published > applied ? published - applied : 0,
        live.param_updates,
        live.param_last_seq,
        to_string(live.param_last_origin),
        source.empty() ? std::string_view("-") : source);
    if (!publisher) return out + "\n(this strategy's publisher does not report its values)";
    // The publisher's copy follows every update it sent: what the engine holds once nothing is
    // pending, and the values it is about to apply while something is.
    out += published > applied ? "\nvalues=published (not yet applied)" : "\nvalues=applied";
    std::string values = publisher->describe(inst.valid() ? inst : ParamPublisher::kAllInstruments);
    for (char& c : values) {
      if (c == ' ') c = '\n';
    }
    if (!values.empty()) out += "\n" + values;
    // The instrument's own values, or which instruments hold some.
    if (inst.valid()) {
      const std::vector<std::string> own = publisher->own(inst);
      std::string names;
      for (const std::string& n : own) names += (names.empty() ? "" : " ") + n;
      out += "\nown=" + (names.empty() ? std::string("-") : names);
    } else {
      std::string held;
      for (const Instrument& i : instruments) {
        const std::size_t n = publisher->own(i.id).size();
        if (n != 0) held += fmt::format("{}{}:{}", held.empty() ? "" : " ", i.symbol.view(), n);
      }
      if (!held.empty()) out += "\nown=" + held;
    }
    return out;
  };
  if (publisher) {
    plane.params = [&](const ControlPlane::ParamRequest& req) {
      ControlPlane::ParamResult r;
      if (ab && ab->state(wall_now()) != AbController::State::Ended) {
        std::vector<std::string> names = req.reset;
        for (const auto& [name, value] : req.values) names.push_back(name);
        for (const std::string& name : names) {
          if (!ab->owns(name)) continue;
          r.error = "parameter '" + name + "' belongs to the [ab] test " + cfg.ab.name +
                    " until `ab stop` or `ab promote <arm>`";
          return r;
        }
      }
      std::vector<InstrumentId> scope{req.instrument};
      if (!req.group.empty()) {
        if (!cfg.strategy.groups.contains(req.group)) {
          r.error = "no group '" + req.group + "' in [strategy.groups]";
          return r;
        }
        scope = resolve_scope(req.group, cfg.strategy.groups, instruments, venue_names);
      }
      // A group's updates are checked together first, so a refusal sends none of them.
      for (const InstrumentId id : scope) {
        ParamUpdateMsg m{};
        if (auto err = publisher->build(req.values,
                                        id,
                                        m,
                                        ParamUpdateMsg::kArmKeep,
                                        req.reset.empty() ? 0 : ParamUpdateMsg::kReset);
            err && req.reset.empty()) {
          r.error = *err;
          return r;
        }
      }
      try {
        for (const InstrumentId id : scope) {
          r.seq =
              req.reset.empty()
                  ? publisher->publish_as(
                        req.values, id, ParamUpdateMsg::Origin::Control, req.source)
                  : publisher->reset(req.reset, id, ParamUpdateMsg::Origin::Control, req.source);
          if (r.seq == 0) {
            r.error = "the control ring is full; try again";
            break;
          }
        }
      } catch (const std::invalid_argument& e) {
        r.error = e.what();
      }
      if (r.error.empty())
        FASTMM_LOG_INFO("control socket: param seq={} source={}",
                        r.seq,
                        req.source.empty() ? std::string_view("-") : std::string_view(req.source));
      return r;
    };
    plane.describe_params = describe_params;
  } else if (custom != nullptr && custom->set_params) {
    plane.params = [&](const ControlPlane::ParamRequest& req) {
      // The caller's publisher numbers its own updates: no sequence to confirm against.
      return ControlPlane::ParamResult{custom->set_params(req.values, req.instrument), 0};
    };
    plane.describe_params = describe_params;
  }
  if (ab) {
    plane.ab = [&](const ControlPlane::AbRequest& req) -> std::string {
      const Timestamp now = wall_now();
      if (req.kind == ControlPlane::AbRequest::Kind::Status) return "ok " + ab->status(now);
      if (ab->state(now) == AbController::State::Ended)
        return "error the [ab] test " + cfg.ab.name + " has ended\n";
      int promote = AbPlan::kNoArm;
      if (req.kind == ControlPlane::AbRequest::Kind::Promote) {
        promote = ab->arm(req.arm);
        if (promote == AbPlan::kNoArm) return "error no arm named '" + req.arm + "'\n";
      }
      ab->stop(promote);
      const bool sent = ab->poll(now);
      FASTMM_LOG_WARN("control socket: [ab] {} ended, every instrument on {}",
                      cfg.ab.name,
                      promote == AbPlan::kNoArm ? std::string("the configured parameters")
                                                : "arm " + req.arm + "'s parameters");
      return std::string("ok ab ") + (promote == AbPlan::kNoArm ? "stop" : "promote " + req.arm) +
             (sent ? " queued\n" : " waits for room in the control ring\n");
    };
  }
  ControlSocket control_socket;
  // A warm standby's from when it takes over: until then the path is the running session's.
  const auto open_control = [&] {
    if (opts.no_control) return;
    std::string ctl_error;
    if (control_socket.open(ctl_path, &ctl_error)) {
      FASTMM_LOG_INFO("control socket: {} (fastmm-ctl --path {} status)", ctl_path, ctl_path);
    } else {
      FASTMM_LOG_WARN("control socket {} unavailable: {}", ctl_path, ctl_error);
    }
  };
  if (owner) open_control();

  // ---- warm standby -------------------------------------------------------------------------
  // The engine runs on market data with every order refused (await_reconcile: no venue has
  // reconciled). --takeover asks for the handoff once every book is synced (or after 30 s); the
  // lock is polled every 10 ms. Taking over reads what the session before this one wrote last, in
  // the order a cold start reads it, then opens the private channels; the venues' replays and
  // reconciliations open the gate.
  bool handoff_sent = false;
  std::int64_t handoff_deadline = 0;
  const std::int64_t warm_start = steady_now().ns;
  const auto books_synced = [&] {
    bool any = false;  // a pool member has no books; a status not published yet has none either
    for (const auto& sl : slots) {
      const venues::VenueStatus st = sl->venue->status();
      if (st.books_total == 0) continue;
      any = true;
      if (st.books_synced < st.books_total) return false;
    }
    return any;
  };
  // [engine] standby_follow: a replay of the running session's journal as it is written
  // (backtest/journal_follower.hpp), on a thread of its own with the other threads' cores. Not for
  // --takeover: the session it replaces stops and writes its state file last.
  std::unique_ptr<bt::JournalFollower> follower;
  bool follow = warm && cfg.engine.standby_follow && !opts.takeover;
  if (follow && custom != nullptr && !custom->make_replay) {
    FASTMM_LOG_WARN(
        "[engine] standby_follow: strategy {} has no replay runner; the standby does not follow "
        "the journal",
        strategy_name);
    follow = false;
  }
  std::int64_t next_follow_ask = 0;
  const auto start_follow = [&](std::int64_t now) {
    // The session it followed has ended (handed over to another process): follow the next one.
    // A follow that failed is not tried again.
    if (follower && follower->ended()) {
      const std::optional<bt::FollowerResult> r = follower->result(Duration{});
      if (r && r->clean_end && r->error.empty()) {
        FASTMM_LOG_INFO("standby: the journal {} has ended; following the next session's",
                        follower->path());
      } else {
        FASTMM_LOG_WARN("standby: following {} stopped: {}; the state file's state is restored",
                        follower->path(),
                        std::string_view(r ? r->error : std::string()));
        follow = false;
      }
      follower.reset();
    }
    if (!follow || follower || now < next_follow_ask) return;
    next_follow_ask = now + kFollowAskNs;
    std::string reply;
    if (control_request(ctl_path, "journal", 1000, reply) != ControlReply::Answered) return;
    while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r')) reply.pop_back();
    if (!reply.starts_with("ok ")) {
      // A session that writes no journal, or one from before `journal`.
      FASTMM_LOG_WARN("standby: the running session names no journal to follow ({})",
                      std::string_view(reply));
      follow = false;
      return;
    }
    bt::ReplayStrategy rs;
    rs.name = std::string(strategy_name);
    if (custom != nullptr) {
      rs.schema = custom->params;
      rs.make = custom->make_replay;
    }
    follower = std::make_unique<bt::JournalFollower>(reply.substr(3), std::move(rs));
    follower->start();
    FASTMM_LOG_INFO("standby: following the running session's journal {}", follower->path());
  };
  // At the take-over: the strategy's state where the journal ends, when the replay reached it, the
  // session before ended there without stopping (it died), and the replay sent what it sent.
  const auto take_followed = [&]() -> std::optional<std::string> {
    if (!follower) return std::nullopt;
    const std::unique_ptr<bt::JournalFollower> f = std::move(follower);
    const bool caught_up = f->caught_up();
    std::optional<bt::FollowerResult> r = f->result(Duration{caught_up ? kFollowEndWaitNs : 0});
    if (!r) {
      FASTMM_LOG_WARN(
          "standby: the replay of {} had not reached its end ({} events replayed{}); the state "
          "file's state is restored",
          f->path(),
          f->events(),
          caught_up ? "" : ", still catching up");
      return std::nullopt;
    }
    if (!r->error.empty()) {
      FASTMM_LOG_WARN("standby: following {} stopped: {}; the state file's state is restored",
                      f->path(),
                      std::string_view(r->error));
      return std::nullopt;
    }
    if (r->clean_end) {
      FASTMM_LOG_INFO(
          "standby: the session before ended its journal {} itself; its state file is restored",
          f->path());
      return std::nullopt;
    }
    if (!r->exact) {
      FASTMM_LOG_WARN(
          "standby: the replay of {} did not send what the session sent ({}); the state file's "
          "state is restored",
          f->path(),
          std::string_view(r->mismatch));
      return std::nullopt;
    }
    if (!r->has_state) {
      FASTMM_LOG_INFO("standby: replayed {} to its end ({} events); the strategy keeps no state",
                      f->path(),
                      r->events);
      return std::nullopt;
    }
    FASTMM_LOG_WARN(
        "standby: the strategy's state is where the journal {} ends ({} events replayed exactly, "
        "{} bytes), not the state file's",
        f->path(),
        r->events,
        r->state.size());
    return std::move(r->state);
  };
  const auto take_over = [&]() -> int {
    std::string probe;
    if (control_request(ctl_path, {}, 1000, probe) == ControlReply::Answered) {
      FASTMM_LOG_ERROR(
          "standby: a session answers on {} without holding the instance lock {}; not taking "
          "over",
          ctl_path,
          lock_path);
      return kExitLocked;
    }
    stored_read = false;  // the session before this one has written it since
    if (const int rc = load_kill(); rc != 0) return rc;
    read_previous();
    const std::vector<RestoreVenue> rv = restore_venues();
    if (previous && cfg.engine.restore_position) {
      if (const int rc =
              check_restored(*previous, restored_instruments(instruments, rv), cfg, opts);
          rc != 0)
        return rc;
    }
    ++kill_state.sessions;
    // [engine] standby_follow: the state where the journal of the session before ends, when that
    // session died (one that stopped wrote its state file last) and the replay matched it.
    if (std::optional<std::string> followed = take_followed()) {
      runner->stage_strategy_state(std::move(*followed));
    } else if (!cfg.strategy.state_file.empty()) {
      std::string bytes;
      std::uint32_t version = 0;
      auto loaded = read_strategy_state(cfg.strategy.state_file, bytes, version);
      if (!loaded) {
        FASTMM_LOG_ERROR("standby: {}", std::string_view(loaded.error()));
        return kExitConfig;
      }
      if (const std::string bad =
              state_version_error(*runner, cfg.strategy.state_file, bytes.size(), version);
          !bad.empty()) {
        FASTMM_LOG_ERROR("standby: {}", bad);
        return kExitConfig;
      }
      runner->stage_strategy_state(std::move(bytes));
    }
    ControlMsg tm{};
    init_header(tm, EventType::Control, InstrumentId{}, VenueId::invalid());
    tm.command = ControlCommand::TakeOver;
    tm.arg = static_cast<std::uint64_t>(kill_state.carry().raw);
    tm.hdr.recv_ts = wall_now();
    if (!control_ring.try_push(&tm, tm.hdr.len)) {
      FASTMM_LOG_ERROR("standby: control ring full; not taking over");
      return kExitRuntime;
    }
    feed.notify();
    // The previous sessions' positions and each venue's execution replay start, on the venue's own
    // network thread (it produces into the order ring and owns the connector).
    if (previous && cfg.engine.restore_position) {
      restore_positions(
          *previous,
          instruments,
          rv,
          [&](std::size_t i, const ReconcileMsg& m) {
            VenueSlot* sl = slots[i].get();
            sl->reactor->post([sl, m] { static_cast<void>(sl->order_sink.push(m.hdr)); });
          },
          [&](std::size_t i, const ResumePlan& plan) {
            venues::Venue* v = slots[i]->venue.get();
            slots[i]->reactor->post([v, plan] {
              v->resume_executions(plan.since_ms, plan.known);
              if (!plan.next_ids.empty()) v->resume_trade_ids(plan.next_ids);
              if (!plan.known_after.empty()) v->resume_known_trade_ids(plan.known_after);
            });
          });
    }
    if (const int rc = make_store(); rc != 0) return rc;
    if (const int rc = start_store(); rc != 0) return rc;
    owner = true;
    if (sentinel) sentinel->start();
    overrides_sent = 0;
    publish_overrides();
    open_status();
    open_control();
    for (auto& sl : slots) {
      venues::Venue* v = sl->venue.get();
      sl->reactor->post([v] { v->enable_private(); });
      sl->reactor->wake();
    }
    if (treasury) {
      if (auto r = treasury->reload(); !r) {
        FASTMM_LOG_ERROR("standby: treasury: {}; no transfers this session", r.error());
      } else {
        treasury->start();
      }
    }
    if (auditor) auditor->start();
    FASTMM_LOG_WARN("standby: took over after {} ms warm; opening the private channels",
                    (steady_now().ns - warm_start) / 1'000'000);
    static_cast<void>(systemd.notify("STATUS=trading" + planned_end.text()));
    return 0;
  };
  if (warm)
    FASTMM_LOG_WARN(
        "standby: process {} holds {}; connected to market data only, orders refused until the "
        "lock is taken over{}",
        InstanceLock::holder_pid(lock_path),
        lock_path,
        opts.takeover ? " (the handoff is asked for once the books are synced)"
                      : std::string_view(" (fastmm-ctl handoff to the running session)"));
  int standby_rc = 0;  // why a warm standby gave up before taking over
  // The sentinel's lease as the engine was last told (it starts lost), and when a lease still
  // missing was last logged.
  bool lease_held = false;
  std::int64_t next_lease_reminder = steady_now().ns + kLeaseReminderNs;
  if (sentinel && owner) sentinel->start();

  // The loop's period bounds how late it notices what nobody announces (a kill switch the engine
  // tripped, a failed journal, the standby's lock); a command on the control socket and a signal
  // wake it at once.
  std::vector<pollfd> wait_fds;
  static_cast<void>(
      systemd.notify((owner ? "READY=1\nSTATUS=trading"
                            : "READY=1\nSTATUS=standby: warm, waiting for the instance lock") +
                     planned_end.text()));
  while (reason == StopReason::None) {
    wait_fds.clear();
    wait_fds.push_back(pollfd{signal_wake_fd(), POLLIN, 0});
    control_socket.add_poll_fds(wait_fds);
    if (::poll(wait_fds.data(), wait_fds.size(), owner ? 50 : 10) > 0 &&
        (wait_fds[0].revents & POLLIN) != 0)
      signal_wake_drain();
    if (!owner && g_signal == 0) {
      const std::int64_t t = steady_now().ns;
      start_follow(t);
      if (opts.takeover && !handoff_sent && (books_synced() || t - warm_start >= 30'000'000'000)) {
        handoff_sent = true;
        std::string reply;
        const ControlReply r = ask_handoff(ctl_path, cfg.engine.succession == "adopt", reply);
        if (r != ControlReply::Answered || !reply.starts_with("ok")) {
          FASTMM_LOG_ERROR("takeover: the session holding {} did not accept the handoff on {}: {}",
                           lock_path,
                           ctl_path,
                           std::string_view(reply));
          standby_rc = kExitLocked;
        } else {
          handoff_deadline = t + std::int64_t{cfg.engine.handoff_timeout_ms} * 1'000'000;
          FASTMM_LOG_WARN("takeover: handoff accepted after {} ms warm ({}); waiting for {}",
                          (t - warm_start) / 1'000'000,
                          std::string_view(reply),
                          lock_path);
        }
      }
      if (standby_rc == 0 && handoff_deadline != 0 && t >= handoff_deadline) {
        FASTMM_LOG_ERROR("takeover: {} still held {} ms after the handoff was accepted",
                         lock_path,
                         cfg.engine.handoff_timeout_ms);
        standby_rc = kExitLocked;
      }
      if (standby_rc == 0) {
        std::string err;
        const InstanceLock::Status st = instance_lock.try_acquire(lock_path, &err);
        if (st == InstanceLock::Status::Error) {
          FASTMM_LOG_ERROR("standby: {}", std::string_view(err));
          standby_rc = kExitConfig;
        } else if (st == InstanceLock::Status::Acquired) {
          FASTMM_LOG_WARN("standby: instance lock {} taken over", lock_path);
          standby_rc = take_over();
        }
      }
      if (standby_rc != 0) reason = StopReason::Standby;
    }
    control_socket.poll(plane);
    // A full control ring leaves the rest of the overrides or a block change to the next turn.
    if (owner) publish_overrides();
    if (ab && owner && overrides_sent == overrides.size()) static_cast<void>(ab->poll(wall_now()));
    if (g_signal != 0) reason = StopReason::Signal;
    const std::int64_t now = steady_now().ns;
    systemd.keep_alive(now);
    if (planned_end.due(now) && reason == StopReason::None) reason = StopReason::Duration;
    planned_end.remind(now);
    for (auto& s : slots) {
      if (s->order_overflows.load(std::memory_order_relaxed) != 0 && reason == StopReason::None) {
        FASTMM_LOG_ERROR("order ring overflow on {}: tripping the kill switch", s->venue->name());
        reason = StopReason::RingOverflow;
      }
    }
    if (reason == StopReason::None && inline_ctx.unsupported.load()) reason = StopReason::NotInline;
    // An engine that never came back from a step (a strategy hook in an endless loop, a deadlock)
    // leaves its orders resting with nobody to move or cancel them, while the network threads keep
    // the connections and the venues' dead man's switches alive. Before its first turn (warm-up,
    // on_start) the heartbeat is 0 and nothing is counted.
    if (stall_ns > 0) {
      const std::uint64_t beat = runner->heartbeat();
      const std::int64_t turn = std::min(now - last_turn_ns, kStallTurnCapNs);
      last_turn_ns = now;
      if (beat != last_beat || beat == 0) {
        last_beat = beat;
        beat_still_ns = 0;
      } else {
        beat_still_ns += turn;
        if (beat_still_ns >= stall_ns && reason == StopReason::None) reason = StopReason::Stalled;
      }
    }
    // The gateway exited or dropped this attachment: nothing reaches the venues any more.
    if (reason == StopReason::None && gateway && !gateway->connected()) {
      FASTMM_LOG_ERROR("the gateway closed the attachment: no market data, no orders");
      reason = StopReason::GatewayGone;
    }
    // A journal that cannot be written (a full filesystem, an I/O error) means the session is no
    // longer recoverable: stop trading rather than keep going blind.
    if (reason == StopReason::None && journal && journal->failed()) {
      FASTMM_LOG_ERROR("journal write failed ({}): tripping the kill switch and shutting down",
                       to_string(journal->error()));
      reason = StopReason::Journal;
    }
    if (reason == StopReason::None && opts.watchdog) {
      watchdog_cause = opts.watchdog();
      if (!watchdog_cause.empty()) {
        FASTMM_LOG_ERROR("fastmm-live: {}", std::string_view(watchdog_cause));
        reason = StopReason::SlowTier;
      }
    }
    // The engine publishes its kill-switch state as soon as a flag changes.
    const EngineLiveStats live = runner->live_stats();
    // The sentinel's lease, held or lost, reaches the engine through the control ring (journaled).
    // fm-lease decides; this loop's period (50 ms) is part of the sentinel's grace.
    if (sentinel && owner) {
      const bool held = sentinel->held(now);
      if (held != lease_held &&
          push_control(control_ring, ControlCommand::Lease, VenueId::invalid(), held ? 1 : 0)) {
        feed.notify();
        lease_held = held;
        if (held) {
          FASTMM_LOG_WARN("sentinel {}: lease granted: quoting allowed", cfg.engine.sentinel);
        } else {
          FASTMM_LOG_ERROR(
              "sentinel {}: lease lost (no grant for {} ms): quotes pulled and orders cancelled; "
              "the sentinel cancels whatever is left after its grace",
              cfg.engine.sentinel,
              cfg.engine.sentinel_lease_ms);
        }
        next_lease_reminder = now + kLeaseReminderNs;
      } else if (!lease_held && now >= next_lease_reminder) {
        next_lease_reminder = now + kLeaseReminderNs;
        const SentinelClient::Counters c = sentinel->counters();
        FASTMM_LOG_ERROR(
            "sentinel {}: no lease ({} renewals sent, {} granted, {} pending, {} dropped): not "
            "quoting",
            cfg.engine.sentinel,
            c.sent,
            c.granted,
            c.pending,
            c.dropped);
      }
    }
    if (const std::uint64_t new_venue_kills =
            live.kill_flags & ~std::uint64_t{1} & ~reported_venue_kills;
        new_venue_kills != 0) {
      reported_venue_kills |= new_venue_kills;
      std::size_t trading = 0;
      for (std::size_t i = 0; i < venue_names.size(); ++i) {
        if ((live.kill_flags & RiskEngine::venue_bit(VenueId{static_cast<std::uint8_t>(i)})) == 0)
          ++trading;
      }
      for (std::size_t i = 0; i < venue_names.size(); ++i) {
        const VenueId vid{static_cast<std::uint8_t>(i)};
        if ((new_venue_kills & RiskEngine::venue_bit(vid)) == 0) continue;
        FASTMM_LOG_ERROR(
            "[{}] venue kill switch engaged ({}): its quotes are pulled and new orders to it are "
            "refused; {} of {} venue(s) still trading",
            venue_names[i],
            live.venue_kill_reasons[RiskEngine::venue_slot(vid)],
            trading,
            venue_names.size());
      }
    }
    if ((live.kill_flags & 1U) != 0 && live.kill_reason != KillReason::Requested) {
      if (engine_kill == KillReason::None) {
        engine_kill = live.kill_reason;
        next_kill_reminder = now;
        if (exit_on_kill && reason == StopReason::None) reason = StopReason::Killed;
      }
      if (!exit_on_kill && now >= next_kill_reminder) {
        next_kill_reminder = now + kKilledReminderNs;
        FASTMM_LOG_ERROR(
            "fastmm-live: kill switch engaged ({}, flags={:#x}) and [engine] on_kill = \"stay\": "
            "quoting is off and only fastmm-ctl flatten sends orders; stop the process "
            "(SIGINT/SIGTERM) to cancel all and exit",
            engine_kill,
            live.kill_flags);
      }
    }
    if (g_hup != 0) {
      g_hup = 0;
      FASTMM_LOG_WARN("SIGHUP: clearing the kill switch and resuming quoting");
      if (!clear_kill()) FASTMM_LOG_ERROR("control ring full: kill reset message dropped");
    }
    if (now >= next_status) {
      next_status = now + 250'000'000;
      check_store(live);
      roll_loss_period(live);
      persist_kill(live);
      publish_status(StatusRunState::Running, live);
      save_strategy_state();
    }
    if (recalibrate_ns > 0 && last_tsc.use_tsc && now >= next_recalibration) {
      recalibrate_tsc(tsc_calibrator, tsc_pub, last_tsc);
      next_recalibration = steady_now().ns + recalibrate_ns;
    }
    if (now >= next_tick) {
      next_tick += 1'000'000'000;
      ++ticks;
      tick_venues(slots, status_every > 0 && ticks % status_every == 0);
      if (paper && ticks % kPaperReportTicks == 0) log_paper_quotes(slots, instruments);
    }
  }
  shutdown_watchdog.stop_requested();  // --duration, a kill switch, fastmm-ctl stop, ...
  static_cast<void>(systemd.notify("STOPPING=1"));
  if (reason == StopReason::Stalled) {
    // Nothing that waits for the engine can finish: no kill switch it would take, no join. Every
    // venue cancels all over its own REST connection, the PnL ledger and the status file get their
    // last word, and the process exits; the kernel closes the connections (an attached gateway
    // cancels this strategy's orders then) and drops the instance lock. The journal and the store
    // end as after a crash, which the next start recovers from.
    FASTMM_LOG_ERROR(
        "fastmm-live: the engine thread has not come round its loop for {} ms ([engine] "
        "stall_ms): cancelling every order and exiting without it",
        cfg.engine.stall_ms);
    control_socket.close();
    bool stall_cancel_ok = true;
    if (owner && !opts.dry_run && !gateway) stall_cancel_ok = cancel_all_venues(slots, cfg);
    const EngineLiveStats stalled = runner->live_stats();
    persist_kill(stalled);
    publish_status(StatusRunState::Stopped, stalled);
    FASTMM_LOG_ERROR("fastmm-live: engine stalled; cancel_all {}, exit code {}",
                     stall_cancel_ok ? "ok" : "FAILED",
                     kExitRuntime);
    Logger::instance().flush();  // the lines above reach the log before the process ends
    Logger::instance().stop();
    std::fflush(nullptr);
    ::_exit(kExitRuntime);
  }
  if (auditor) auditor->stop();            // an audit waiting for a venue gives up
  if (treasury) treasury->request_stop();  // no new transfer; one under way finishes
  control_socket.close();                  // no command can reach a session that is shutting down
  const std::int64_t shutdown_start = steady_now().ns;
  persist_kill(runner->live_stats());
  publish_status(StatusRunState::Stopping, runner->live_stats());
  if (reason == StopReason::Killed) {
    FASTMM_LOG_ERROR("fastmm-live: shutting down (kill switch: {}; [engine] on_kill = \"exit\")",
                     engine_kill);
  } else if (reason == StopReason::Journal) {
    FASTMM_LOG_ERROR("fastmm-live: shutting down (the journal cannot be written: {})",
                     to_string(journal->error()));
  } else if (planned_stop(reason)) {
    FASTMM_LOG_INFO("fastmm-live: shutting down ({})", to_string(reason));
  } else {
    FASTMM_LOG_ERROR("fastmm-live: shutting down ({})", to_string(reason));
  }

  // Kill switch: the engine pulls quotes and queues cancels (it already did when it tripped the
  // switch itself); independently every venue cancels all open orders over its own REST
  // connection (6.7).
  if (publisher) publisher->close();
  if (paper) log_paper_quotes(slots, instruments);  // the quotes as they stood
  // A stop that was asked for (the duration, a signal, fastmm-ctl stop or handoff) is no emergency.
  const bool planned = planned_stop(reason);
  // `handoff keep`: the orders on the venues that can keep them stay for the successor. The engine
  // stops sending (ControlCommand::HandOver) instead of tripping the kill switch; the venues that
  // cannot keep theirs are cancelled as for any stop. An engine that does not take it in time gets
  // the kill switch after all.
  bool keep =
      reason == StopReason::Handoff && handover_kept != 0 && owner && !gateway && !opts.dry_run;
  if (keep) {
    keep = push_control(control_ring, ControlCommand::HandOver, VenueId::invalid(), handover_kept);
    const std::int64_t until = steady_now().ns + kKillTakenWaitNs;
    while (keep && runner->handover_settling() == kUnknownOpenOrders && steady_now().ns < until) {
      feed.notify();
      sleep_for(milliseconds(1));
    }
    if (!keep || runner->handover_settling() == kUnknownOpenOrders) {
      FASTMM_LOG_ERROR(
          "fastmm-live: the engine did not take the hand-over: cancelling every order instead");
      keep = false;
    }
  }
  if (!keep && reason != StopReason::Killed &&
      !push_control(control_ring,
                    ControlCommand::TripKill,
                    VenueId::invalid(),
                    planned ? kTripKillPlannedStop : 0))
    FASTMM_LOG_ERROR("control ring full: kill switch message dropped");
  feed.notify();
  bool cancel_ok = true;
  if (keep) {
    cancel_ok = cancel_all_venues(slots, cfg, handover_kept);
  } else if (gateway) {
    FASTMM_LOG_WARN(
        "fastmm-live: no venue cancel_all here: the gateway cancels every open order when this "
        "attachment closes");
  } else if (!owner) {
    FASTMM_LOG_WARN(
        "fastmm-live: no venue cancel_all: this standby never took over, and the orders on the "
        "account are another session's");
  } else if (!opts.dry_run) {
    // The cancel-all sweeps what rests at the venue when it arrives, and the engine quotes until
    // it reads the kill switch: an order it sent after the sweep stayed open after the session
    // (integration.handoff, a stop 45 ms after the standby took over, its engine 150 ms behind on
    // a loaded machine). The sweep waits for the engine to have taken the switch; from then on it
    // sends nothing new, and an order still in flight is cancelled on its ack (the quotes are
    // pulled). Bounded: an engine that does not answer does not hold the shutdown.
    const std::int64_t until = steady_now().ns + kKillTakenWaitNs;
    while ((runner->live_stats().kill_flags & 1U) == 0 && steady_now().ns < until) {
      feed.notify();
      sleep_for(milliseconds(1));
    }
    cancel_ok = cancel_all_venues(slots, cfg);
  }
  if (keep) {
    // What was in flight when the engine stopped sending is acknowledged (so the successor's
    // snapshot shows it as it is) and the other venues' cancels are confirmed, within a bound.
    // The sentinel keeps the lease until the successor has settled the orders (below).
    const std::int64_t until = steady_now().ns + kHandoverSettleWaitNs;
    std::uint32_t settling = runner->handover_settling();
    while (settling != 0 && steady_now().ns < until) {
      feed.notify();
      sleep_for(microseconds(200));
      settling = runner->handover_settling();
    }
    if (settling != 0)
      FASTMM_LOG_WARN("fastmm-live: {} order(s) not settled {} ms into the hand-over",
                      settling,
                      kHandoverSettleWaitNs / 1'000'000);
  } else {
    // The engine's own cancels and the acks of orders still in flight when the kill tripped come
    // back through it: it runs until no order is open (or kSettleWaitNs), then stops, and the
    // network threads after it.
    const std::int64_t until = steady_now().ns + kSettleWaitNs;
    std::uint32_t open = runner->killed_open_orders();
    while (open != 0 && steady_now().ns < until) {
      feed.notify();
      sleep_for(microseconds(200));
      open = runner->killed_open_orders();
    }
    if (open != 0 && open != kUnknownOpenOrders)
      FASTMM_LOG_WARN("fastmm-live: {} order(s) still open {} ms after the cancel-all",
                      open,
                      kSettleWaitNs / 1'000'000);
    // The sentinel goes idle without a sweep only when nothing is left for it: every venue's
    // cancel_all succeeded and no order is open. Otherwise the lease runs out and it sweeps.
    if (sentinel) {
      const bool clean = owner && cancel_ok && open == 0;
      const bool released = sentinel->stop(clean);
      if (clean)
        FASTMM_LOG_INFO("sentinel {}: lease {}",
                        cfg.engine.sentinel,
                        released ? std::string_view("released")
                                 : std::string_view("release not confirmed: it sweeps"));
      else if (owner)
        FASTMM_LOG_WARN("sentinel {}: lease not released: the sentinel sweeps after its grace",
                        cfg.engine.sentinel);
    }
  }
  runner->stop();
  engine_thread.join();
  if (input_reader) {
    input_reader->stop();
    const live::InputReaderStats is = input_reader->stats();
    FASTMM_LOG_INFO(
        "fastmm-live: inputs records={} unknown_key={} bad={} conflated={} dropped={} gaps={}",
        is.records,
        is.unknown_key,
        is.bad_record,
        is.conflated,
        is.dropped,
        is.gaps);
  }
  save_strategy_state();  // the state finish() captured, after on_stop
  if (custom != nullptr && custom->finished) custom->finished(*runner);
  if (gateway) {
    gateway->close();  // the detach: the gateway cancels what rests
    FASTMM_LOG_INFO("gateway: detached");
  }
  // Single: the engine thread ran the network loop and has flushed it.
  stop_venues(slots, &copy_threads);
  if (const LaneStatus l = runner->live_stats().lanes; l.pools != 0) {
    FASTMM_LOG_INFO(
        "fastmm-live: transfers requested={} planned={} done={} by_flows={} failed={} unknown={} "
        "late={} trips={} in_flight={}",
        l.requested,
        l.planned,
        l.done,
        l.done_by_flows,
        l.failed,
        l.unknown,
        l.late,
        l.trips,
        l.in_flight);
  }
  if (treasury) {
    treasury->join();
    const StatusTreasury t = treasury->stats();
    FASTMM_LOG_INFO(
        "fastmm-live: treasury sent={} done={} failed={} timed_out={} in_flight={} "
        "dry_run_plans={}",
        t.sent,
        t.done,
        t.failed,
        t.timed_out,
        t.in_flight,
        t.dry_run_plans);
  }
  if (archiver) archiver->stop();  // a compression in progress is abandoned, not finished
  if (journal) journal->stop();

  const RunnerStats rs = runner->stats();
  // Numeric arguments: string arguments are capped at kLogMaxStrBytes, which used to cut the PnL.
  FASTMM_LOG_INFO(
      "fastmm-live: events={} book_updates={} orders={} cancels={} replaces={} fills={} "
      "risk_rejects={} venue_rejects={}",
      rs.events,
      rs.book_updates,
      rs.orders_sent,
      rs.cancels_sent,
      rs.replaces_sent,
      rs.fills,
      rs.risk_rejects,
      rs.venue_rejects);
  {
    const EngineLiveStats final_live = runner->live_stats();
    if (final_live.quoting_elapsed_ns > 0) {
      // Summed over the instruments that quoted, each from its first resting order.
      FASTMM_LOG_INFO("fastmm-live: quoting two_sided={:.1f}% of {:.2f} instrument-seconds",
                      100.0 * static_cast<double>(final_live.quoting_two_sided_ns) /
                          static_cast<double>(final_live.quoting_elapsed_ns),
                      static_cast<double>(final_live.quoting_elapsed_ns) / 1e9);
    }
  }
  if (paper) {
    PaperTotals t;
    for (const auto& s : slots) {
      if (s->paper == nullptr) continue;
      const PaperTotals v = s->paper->totals();
      t.news += v.news;
      t.cancels += v.cancels;
      t.replaces += v.replaces;
    }
    FASTMM_LOG_INFO(
        "fastmm-live: dry run: would have sent {} orders, {} cancels, {} replaces (none was sent)",
        t.news,
        t.cancels,
        t.replaces);
  }
  log_reject_breakdown("risk_rejects", rs.risk_rejects_by_reason);
  log_reject_breakdown("venue_rejects", rs.venue_rejects_by_reason);
  if (rs.balance_withheld > 0)
    FASTMM_LOG_INFO("fastmm-live: balance_withheld={} (quote orders the balance no longer covered)",
                    rs.balance_withheld);
  if (rs.capacity_priced_out > 0 || rs.capacity_observed > 0)
    FASTMM_LOG_INFO(
        "fastmm-live: capacity priced_out={} observed={} (orders and moves below the "
        "price of their order slot)",
        rs.capacity_priced_out,
        rs.capacity_observed);
  if (rs.estimated_fills > 0)
    FASTMM_LOG_WARN(
        "fastmm-live: estimated_fills={} pending={} forgotten={} (fills booked from a cumulative "
        "quantity at the order's price; pending: no execution has named them yet, forgotten: an "
        "execution replayed for them later would be booked again)",
        rs.estimated_fills,
        rs.estimates_pending,
        rs.estimates_forgotten);
  FASTMM_LOG_INFO(
      "fastmm-live: realized_pnl={} unrealized_pnl={} fees={} tick_to_trade p50={} ns p99={} ns",
      Notional::from_raw(rs.realized_pnl_raw),
      Notional::from_raw(rs.unrealized_pnl_raw),
      Notional::from_raw(rs.fees_raw),
      rs.tick_to_trade_p50_ns,
      rs.tick_to_trade_p99_ns);
  if (rs.funding_raw != 0)
    FASTMM_LOG_INFO("fastmm-live: funding={} (part of realized_pnl)",
                    Notional::from_raw(rs.funding_raw));
  if (fx_plan.active())
    FASTMM_LOG_INFO("fastmm-live: the PnL totals are in {} ([accounting])", fx_plan.reporting());
  log_venues_final(slots);
  // The engine thread has stopped, so its clock can be read here.
  FASTMM_LOG_INFO("fastmm-live: tsc clock re-anchors={} steps={} last_offset_ns={}",
                  clock.reanchors(),
                  clock.steps(),
                  clock.last_offset_ns());
  const EngineLiveStats final_live = runner->live_stats();  // published by the engine's finish()
  const bool unrequested_kill =
      final_live.kill_reason != KillReason::None && final_live.kill_reason != KillReason::Requested;
  if (unrequested_kill || final_live.venue_kills != 0) {
    FASTMM_LOG_ERROR("fastmm-live: kill switch flags={:#x} reason={} kills={} venue_kills={}",
                     final_live.kill_flags,
                     final_live.kill_reason,
                     final_live.kills,
                     final_live.venue_kills);
  }
  const std::int64_t shutdown_ms = (steady_now().ns - shutdown_start) / 1'000'000;
  FASTMM_LOG_INFO(
      "fastmm-live: shutdown took {} ms (cancel_all {})", shutdown_ms, cancel_ok ? "ok" : "FAILED");
  persist_kill(final_live);
  // The file stays: monitors show the final numbers and the kill reason.
  publish_status(StatusRunState::Stopped, final_live);
  const int rc = cancel_ok ? exit_code(reason, standby_rc) : kExitRuntime;
  if (store_thread) {
    store_thread->stop();  // drains and commits everything the ring still holds
    store::SessionClose sc;
    sc.session_id = deps.engine.session_id;
    sc.stopped_ns = wall_now().ns;
    sc.exit_code = rc;
    sc.kill_reason = final_live.kill_reason;
    sc.kill_latched = kill_writer.last().latched;
    sc.stats = final_live.stats;
    if (journal) {
      sc.journal_complete = !journal->failed();
      sc.journal_bytes = journal->bytes_written();
      sc.journal_paths = journal->part_paths();
    }
    store::Backend& store_backend = store_thread->backend();
    if (auto r = store_backend.session_close(sc); !r)
      FASTMM_LOG_ERROR("store: {}", std::string_view(r.error()));
    const store::StoreThreadStats ss = store_thread->stats();
    FASTMM_LOG_INFO("store: {} record(s) in {} batch(es), {} row(s), {} error(s), {} dropped",
                    ss.records,
                    ss.batches,
                    store_backend.rows(),
                    store_backend.errors(),
                    final_live.stats.records_dropped);
    if (store_backend.errors() != 0)
      FASTMM_LOG_ERROR("store: last error: {}", std::string_view(store_backend.last_error()));
    store_backend.close();
  }
  // Everything this session wrote is closed and the venues have its cancels: a successor waiting
  // on the lock may start now.
  if (instance_lock.held()) {
    instance_lock.release();
    FASTMM_LOG_INFO("instance lock {} released", lock_path);
  }
  shutdown_watchdog.done();
  int exit_rc = rc;
  if (keep) {
    // `handoff keep`: the successor takes the lock now and reports the orders settled once each
    // venue's first reconciliation has ended (every order adopted, or cancelled as unknown). One
    // that does not within succession_timeout_ms (it failed to start, it cannot reach a venue)
    // leaves them to this process, which cancels them as a stop would have; a successor that was
    // only slow loses what it adopted and quotes again. The sentinel's lease is renewed meanwhile.
    const std::int64_t deadline =
        steady_now().ns + std::int64_t{cfg.engine.succession_timeout_ms} * 1'000'000;
    std::string answer;
    bool settled = false;
    while (!settled && steady_now().ns < deadline) {
      answer.clear();
      settled = control_request(ctl_path, "succession", 200, answer) == ControlReply::Answered &&
                answer.starts_with("ok settled");
      if (!settled) sleep_for(nanoseconds(kSuccessionPollNs));
    }
    while (!answer.empty() && (answer.back() == '\n' || answer.back() == '\r')) answer.pop_back();
    if (settled) {
      FASTMM_LOG_INFO("succession: the successor settled the orders ({})",
                      std::string_view(answer));
    } else {
      FASTMM_LOG_ERROR(
          "succession: no successor settled the orders within {} ms ([engine] "
          "succession_timeout_ms): cancelling them",
          cfg.engine.succession_timeout_ms);
      // The kept venues' orders: the others were cancelled at the hand-over.
      const bool swept = cancel_all_venues(slots, cfg, ~handover_kept);
      if (!swept) exit_rc = kExitRuntime;
      FASTMM_LOG_WARN("succession: cancel_all {}", swept ? "ok" : "FAILED");
    }
    if (sentinel) {
      static_cast<void>(sentinel->stop(false));
      FASTMM_LOG_INFO("sentinel {}: lease left to the successor", cfg.engine.sentinel);
    }
  }
  FASTMM_LOG_INFO("fastmm-live: exit code {}", exit_rc);
  return exit_rc;
}

}  // namespace

}  // namespace fastmm::live
