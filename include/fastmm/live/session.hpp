#pragma once
// run_live(): wires venues, rings, the engine and the journal into the plan 5.1 thread model and
// runs a session (fastmm::live, src/live/session.cpp). fastmm::cli::live (cli/live.hpp) is the
// command line around it.
//
//   fm-net-<i>   one per venue: net::Reactor loop (connections, parsing into the venue's md and
//                order rings, draining the venue's outbound ring when the engine wakes it)
//   fm-engine    Engine<S, TscClock, LiveTransport, RingFeed>::run() (pinned / spin mode from
//                [engine] cpu / spin_mode)
//   fm-journal   JournalFileWriter drain thread (when journaling)
//   log sink     Logger::start(): formats and writes log records from every thread's ring
//   main thread  control: waits on the control socket and a signal eventfd (50 ms at most),
//                posts Venue::on_timer every second, prints stats, recalibrates the
//                TSC every [engine] tsc_recalibrate_s and publishes it (the engine and the
//                venues pick it up), handles SIGINT/SIGTERM and --duration: kill switch ->
//                cancel_all on every venue over an independent REST connection -> stop, all
//                within ~5 s. It also watches the engine's kill switch: a kill the engine trips
//                itself (risk limit, full ring, every venue killed) runs the same shutdown and
//                exits with kExitKilled when [engine] on_kill = "exit" (the default); with "stay"
//                the session keeps running and logs an ERROR line every 10 s. Venue kills are
//                logged once per venue. An engine whose heartbeat stands still for [engine]
//                stall_ms is given up: cancel_all on every venue, then the process exits
//                (kExitRuntime) without it.
//
// [engine] threading = "single" (one venue): no fm-net-0; fm-engine runs the venue's reactor
// iteration between engine steps (Engine::run_inline), takes each market-data event as the venue
// commits it (EventSink drain hook -> Engine::drain) and hands its orders to Venue::send_now.
//
// The thread set is fixed for the whole session (the logger keeps a ring per thread). The strategy
// is built by the StrategyRegistry's TransportKind::Live factory for [strategy] name; register it
// (register_builtin_strategies, a strategy module) before calling run_live, or pass a
// LiveStrategy (fastmm_live._live runs Python hot strategies that way). run_live installs
// process-wide SIGINT/SIGTERM handlers and restores the previous ones when it returns.
#include "fastmm/config/config.hpp"
#include "fastmm/core/strong_id.hpp"
#include "fastmm/strategies/param_publisher.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace fastmm {
class IEngineRunner;
class MsgRing;
class ParamSchema;
struct RunnerDeps;
}  // namespace fastmm

namespace fastmm::live {

// A strategy the caller builds instead of the registry's [strategy] name.
struct LiveStrategy {
  std::string name;                     // journal header, status file and log lines
  const ParamSchema* params = nullptr;  // the journal's parameter table
  std::string meta;                     // the journal's strategy metadata (`key=value` lines)
  // Rings the engine polls besides the venues' (parameter updates); the caller keeps them alive.
  std::vector<MsgRing*> inputs;
  // Called with a function that wakes the engine, before the session's threads start, and with an
  // empty one before the session returns. With spin_mode = "adaptive" an idle engine blocks; a
  // producer on `inputs` calls the function after each push, or its message waits up to 1 ms.
  std::function<void(std::function<void()> wake)> set_waker;
  // Builds the runner on `deps` (deps.backend is a LiveBackend) on the calling thread, after the
  // venues' reference data has loaded and before any session thread starts. An exception or
  // nullptr gives kExitConfig.
  std::function<std::unique_ptr<IEngineRunner>(RunnerDeps& deps)> make;
  // The same strategy on a replay of a journal (deps.backend is a sim::ReplayBackend), for a warm
  // standby that follows the running session's journal ([engine] standby_follow). Unset: it does
  // not follow.
  std::function<std::unique_ptr<IEngineRunner>(RunnerDeps& deps)> make_replay;
  // Called after the engine thread has stopped, before the runner is destroyed.
  std::function<void(IEngineRunner& runner)> finished;
  // The control socket's `param`: validates the (name, value) pairs against this strategy's schema
  // and publishes them onto one of `inputs` (the caller owns the publisher, so its copy of the
  // parameters stays the only one). Returns the error message, empty on success. Unset: the
  // session answers `param` with an error.
  std::function<std::string(const std::vector<std::pair<std::string, std::string>>&, InstrumentId)>
      set_params;
  // A publisher of the strategy's parameters onto `sink`, its copy starting from the values the
  // session starts with: [strategy.overrides], [ab] and the control socket's `param` go through
  // it, and set_params is not used. Unset: none.
  std::function<std::unique_ptr<ParamPublisher>(ParamSink sink)> publisher;
};

struct LiveOptions {
  std::string config_path;
  std::int64_t duration_ns = 0;  // 0 = until SIGINT/SIGTERM
  bool dry_run = false;
  std::string record_raw_dir;
  std::string journal_path;  // overrides [engine] journal_dir
  bool no_journal = false;
  std::string status_path;  // overrides the default /dev/shm/fastmm-<engine>.status
  bool no_status = false;
  // Control socket (live/control_socket.hpp); empty takes <journal_dir>/<engine name>.ctl.
  std::string control_path;
  bool no_control = false;
  // Removes the durable kill state before starting: clears a latched max-loss trip and arms the
  // whole [risk] max_loss budget again ([engine] kill_file).
  bool clear_kill = false;
  // Trade from the store's position even though its newest session booked executions more than
  // once (live/restart_check.hpp); without it such a start exits with kExitState.
  bool accept_position = false;
  // Waits for the instance lock (live/instance_lock.hpp) instead of refusing to start while another
  // process holds it; [engine] instance_lock is implied. Warm when every trading venue can hold its
  // private channels back (Venue::defer_private) and replays its executions before quoting, the
  // session is split-threaded and not attached to a gateway: market data, books and the strategy
  // run, orders are refused until the first reconciliation, and the kill file, the strategy state,
  // the store, the status file, the control socket and the private channels wait for the lock.
  // Otherwise cold: the reference data and account fees are loaded (attached: nothing), and
  // everything else waits for the lock.
  bool standby = false;
  // standby, and once ready send `handoff` to the control socket of the session holding the lock;
  // give up after [engine] handoff_timeout_ms without the lock (kExitLocked).
  bool takeover = false;
  std::string program = "fastmm-live";     // prefix of error messages (log lines keep fastmm-live:)
  const LiveStrategy* strategy = nullptr;  // nullptr: [strategy] name from the registry
  // Called by the control thread every 50 ms; must not block. A non-empty result stops the session
  // like SIGTERM (kill switch, cancel_all) with kExitSlowTier and is logged as the cause.
  std::function<std::string()> watchdog;
  // Attach to the fastmm-gateway listening here instead of connecting to the venues
  // (live/gateway.hpp): its instrument table, its rings, no venue keys in this process, and no
  // cancel_all on shutdown (the gateway cancels when the attachment closes).
  std::string gateway_path;
};

// Process exit codes (listed in fastmm-live --help and docs/how-to/operations/). A failed
// cancel-all wins over every other outcome: orders may still be resting.
inline constexpr int kExitOk = 0;       // --duration elapsed or SIGINT/SIGTERM, cancel_all ok
inline constexpr int kExitUsage = 2;    // bad command line, missing API keys
inline constexpr int kExitConfig = 3;   // bad config, strategy or parameters
inline constexpr int kExitVenue = 4;    // venue reference data failed
inline constexpr int kExitRuntime = 5;  // cancel_all failed, journal, ring overflow, stalled engine
inline constexpr int kExitKilled = 6;   // engine-tripped kill switch with [engine] on_kill = "exit"
inline constexpr int kExitSlowTier = 7;  // LiveOptions::watchdog (a Python slow tier failed)
// Another process holds the instance lock, or a takeover failed; nothing was traded.
inline constexpr int kExitLocked = 8;
// The state a restart carries over is gone or known to be wrong (live/restart_check.hpp): the epoch
// file is missing while the store holds sessions, or the store's newest session booked executions
// twice on a venue that does not report its own position. Nothing was traded.
inline constexpr int kExitState = 9;

// How often a session that stays up after a kill ([engine] on_kill = "stay") repeats its ERROR.
inline constexpr std::int64_t kKilledReminderNs = 10'000'000'000;

// Runs one session; returns the process exit code. `cfg` must already have its venue secrets
// resolved (or cleared for dry-run) and any command-line overrides applied: the journal embeds
// cfg.effective_toml() and hashes it.
int run_live(const Config& cfg, const LiveOptions& opts);

// Resolves ${VAR} in every venue string. With `dry_run`, an unset variable in api_key or api_secret
// clears the key; anything else unset, or a venue without keys outside a dry run, prints an error
// prefixed with `prog` to stderr and returns false (kExitUsage).
bool resolve_venue_env(Config& cfg, bool dry_run, const char* prog);

// A venue of `cfg` trades with real keys: it is not public_only and has an api_key (an OUCH login
// on a venue that takes no API key). Read after resolve_venue_env, which clears them in a dry run.
[[nodiscard]] bool trades_with_keys(const Config& cfg);

// Restores the SIGINT/SIGTERM handlers run_live replaced; a no-op when none are replaced. For a
// child forked during a session, whose control thread does not exist.
void restore_signal_handlers() noexcept;

}  // namespace fastmm::live
