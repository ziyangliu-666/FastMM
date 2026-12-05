// fastmm::cli::sentinel: holds the leases of fastmm-live sessions on other hosts and cancels every
// order of a session's accounts when its lease runs out (live/sentinel.hpp).
#include "command_line.hpp"

#include "fastmm/cli/modules.hpp"
#include "fastmm/cli/sentinel.hpp"
#include "fastmm/config/config.hpp"
#include "fastmm/config/env_subst.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/live/sentinel.hpp"
#include "fastmm/live/session.hpp"
#include "fastmm/live/venue_slot.hpp"
#include "fastmm/venues/registry.hpp"

#include <signal.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace fastmm::cli {

namespace {

constexpr const char* kFooter =
    "Each --config is a session to guard, the same file its fastmm-live reads: [engine]\n"
    "name and sentinel_key, [venues.*] and [[instruments]]. The API keys come from the\n"
    "environment here, as there: give this host keys of the same accounts with trading\n"
    "permission, bound to its own address. A venue with public_only = true is left out.\n"
    "\n"
    "A session renews its lease every quarter of [engine] sentinel_lease_ms. When no renewal\n"
    "has come for the lease plus --grace-ms, every venue of the session cancels all its\n"
    "orders (the kill switch's cancel-all, each venue on a thread of its own), and again\n"
    "every --repeat-ms for --repeat-for-s or until a renewal comes back. A session that\n"
    "stops cleanly releases its lease: no cancel. The session stops quoting on its own when\n"
    "it cannot renew, at least --grace-ms before this cancels.\n"
    "\n"
    "SIGINT/SIGTERM stops the sentinel; it cancels nothing on the way out.\n"
    "\n"
    "Exit codes:\n"
    "  0  stopped by SIGINT/SIGTERM, or --check passed\n"
    "  2  bad command line, or a venue has no API keys\n"
    "  3  bad config, or the address cannot be bound\n"
    "  4  venue reference data failed to load";

std::atomic<int> g_sentinel_signal{0};  // the signal handler writes it, the watcher thread reads it
extern "C" void on_sentinel_signal(int sig) {
  g_sentinel_signal.store(sig, std::memory_order_relaxed);
}

// One guarded session: its configuration and venues, which outlive the sweeps.
struct Guarded {
  Config cfg;
  InstrumentTable instruments;
  venues::SymbolTable symbols;
  live::VenueSlots slots;
  std::vector<venues::Venue*> targets;  // the venues a sweep cancels on
};

bool sweep(const Guarded& g) {
  std::vector<std::thread> threads;
  std::vector<char> ok(g.targets.size(), 0);
  threads.reserve(g.targets.size());
  for (std::size_t i = 0; i < g.targets.size(); ++i) {
    threads.emplace_back([&g, &ok, i] {
      try {
        ok[i] = g.targets[i]->cancel_all() ? 1 : 0;
      } catch (const std::exception& e) {
        FASTMM_LOG_ERROR(
            "sentinel: {}: cancel_all: {}", g.targets[i]->name(), std::string_view(e.what()));
      }
    });
  }
  for (std::thread& t : threads) t.join();
  bool all = true;
  for (std::size_t i = 0; i < ok.size(); ++i) {
    if (ok[i] == 0) {
      all = false;
      FASTMM_LOG_ERROR(
          "sentinel: {}: {}: cancel_all failed", g.cfg.engine.name, g.targets[i]->name());
    }
  }
  return all;
}

}  // namespace

int sentinel(int argc, char** argv) {
  const std::string program = program_name(argc, argv, "fastmm-sentinel");
  const char* prog = program.c_str();
  std::vector<std::string> config_paths;
  std::vector<std::string> only_venues;
  std::string listen = "0.0.0.0:7400";
  std::string log_path;
  std::int64_t grace_ms = 500;
  std::int64_t repeat_ms = 1000;
  std::int64_t repeat_for_s = 30;
  bool allow_inline = false;
  bool check = false;

  CLI::App app("Cancels the orders of fastmm-live sessions whose lease has run out.", program);
  setup(app);
  app.footer(kFooter);
  app.add_option("--config", config_paths, "a session to guard (repeatable; at least one)")
      ->option_text("<file>");
  app.add_option("--listen", listen, "UDP address the sessions renew at (default 0.0.0.0:7400)")
      ->option_text("<host:port>");
  app.add_option("--grace-ms",
                 grace_ms,
                 "wait this long after a lease before the first cancel, ms (default 500)")
      ->option_text("<ms>");
  app.add_option("--repeat-ms", repeat_ms, "cancel again this often, ms (default 1000)")
      ->option_text("<ms>");
  app.add_option("--repeat-for-s",
                 repeat_for_s,
                 "and for this long after the lease ran out, s; 0: until renewed (default 30)")
      ->option_text("<s>");
  app.add_option(
         "--venue", only_venues, "cancel on this venue only (repeatable; default: every one)")
      ->option_text("<name>");
  app.add_option("--log", log_path, "write the log to a file (warnings are mirrored to stderr)")
      ->option_text("<path>");
  app.add_flag(
      "--allow-inline-secrets", allow_inline, "accept literal API secrets in the config files");
  app.add_flag("--check",
               check,
               "load the configurations and the venues' reference data, print what would be "
               "guarded and exit");
  if (const std::optional<int> rc = parse(app, argc, argv)) return *rc;
  if (config_paths.empty()) return usage_error(app, "--config is required");
  if (grace_ms < 0 || repeat_ms < 100 || repeat_for_s < 0)
    return usage_error(app, "--grace-ms >= 0, --repeat-ms >= 100 and --repeat-for-s >= 0");

  if (!log_path.empty() && !Logger::instance().start_file(log_path, LogLevel::Warn)) {
    std::fprintf(stderr, "%s: cannot open log file %s\n", prog, log_path.c_str());
    return live::kExitUsage;
  }
  if (log_path.empty()) Logger::instance().start(stderr, LogLevel::Warn);
  Logger::instance().set_level(LogLevel::Info);
  struct LogStop {
    LogStop() = default;
    LogStop(const LogStop&) = delete;
    LogStop& operator=(const LogStop&) = delete;
    ~LogStop() { Logger::instance().stop(); }
  } log_stop;

  std::vector<std::unique_ptr<Guarded>> guarded;
  std::vector<live::SentinelGuard> guards;
  for (const std::string& path : config_paths) {
    auto g = std::make_unique<Guarded>();
    try {
      Config::LoadOptions lo;
      lo.allow_inline_secrets = allow_inline;
      lo.substitute_env = false;
      g->cfg = Config::load(path, lo);
      venues::validate_venues(g->cfg);
      g->instruments = load_instruments(g->cfg);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "%s: %s: %s\n", prog, path.c_str(), e.what());
      return live::kExitConfig;
    }
    for (const auto& other : guarded) {
      if (other->cfg.engine.name == g->cfg.engine.name) {
        std::fprintf(
            stderr, "%s: two configurations of engine '%s'\n", prog, g->cfg.engine.name.c_str());
        return live::kExitConfig;
      }
    }
    if (!live::resolve_venue_env(g->cfg, /*dry_run=*/false, prog)) return live::kExitUsage;
    live::SentinelGuard sg;
    sg.name = g->cfg.engine.name;
    if (!g->cfg.engine.sentinel_key.empty()) {
      auto key = substitute_env(g->cfg.engine.sentinel_key);
      if (!key) {
        std::fprintf(stderr,
                     "%s: %s: [engine] sentinel_key: environment variable '%s' is not set\n",
                     prog,
                     path.c_str(),
                     key.error().c_str());
        return live::kExitUsage;
      }
      sg.key = std::move(*key);
    }
    venues::VenueFactoryOptions vopts;
    if (const int rc = live::make_venue_slots(g->cfg, vopts, g->instruments, prog, g->slots);
        rc != 0)
      return rc;
    if (!g->symbols.build(g->instruments)) {
      std::fprintf(stderr, "%s: %s: duplicate or empty instrument symbols\n", prog, path.c_str());
      return live::kExitConfig;
    }
    // The connectors are attached and know their instruments; none is connected: cancel_all
    // runs over a REST connection of its own.
    for (std::size_t i = 0; i < g->slots.size(); ++i) {
      live::wire_venue_slot(*g->slots[i],
                            VenueId{static_cast<std::uint8_t>(i)},
                            g->cfg,
                            net::ReactorBackend::Epoll,
                            g->symbols,
                            g->instruments,
                            nullptr);
      const VenueSection& v = g->cfg.venues[i];
      if (v.public_only) continue;
      if (!only_venues.empty() &&
          std::find(only_venues.begin(), only_venues.end(), v.name) == only_venues.end())
        continue;
      g->targets.push_back(g->slots[i]->venue.get());
    }
    std::string names;
    for (const venues::Venue* v : g->targets)
      names += (names.empty() ? "" : ", ") + std::string(v->name());
    if (g->targets.empty()) {
      std::fprintf(stderr, "%s: %s: no venue to cancel on\n", prog, path.c_str());
      return live::kExitConfig;
    }
    FASTMM_LOG_INFO("sentinel: guarding {} ({} instrument(s)) on {}{}",
                    g->cfg.engine.name,
                    g->instruments.size(),
                    names,
                    sg.key.empty() ? "; no sentinel_key: run it on a private network" : "");
    Guarded* raw = g.get();
    sg.sweep = [raw] { return sweep(*raw); };
    guards.push_back(std::move(sg));
    guarded.push_back(std::move(g));
  }
  if (check) {
    for (const auto& g : guarded)
      std::printf("%s: %zu venue(s), %zu instrument(s)\n",
                  g->cfg.engine.name.c_str(),
                  g->targets.size(),
                  g->instruments.size());
    return live::kExitOk;
  }

  live::LeaseTiming timing;
  timing.grace_ns = grace_ms * 1'000'000;
  timing.repeat_ns = repeat_ms * 1'000'000;
  timing.repeat_for_ns = repeat_for_s * 1'000'000'000;
  live::SentinelServer server(timing, std::move(guards));
  if (auto r = server.bind(listen); !r) {
    std::fprintf(stderr, "%s: %s\n", prog, r.error().c_str());
    return live::kExitConfig;
  }
  FASTMM_LOG_WARN("sentinel: listening on {} (port {}), grace {} ms, repeat every {} ms for {} s",
                  listen,
                  server.port(),
                  grace_ms,
                  repeat_ms,
                  repeat_for_s);

  struct sigaction sa {};
  sa.sa_handler = &on_sentinel_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  std::atomic<bool> stop{false};
  std::thread watcher([&stop] {
    while (!stop.load()) {
      if (g_sentinel_signal.load(std::memory_order_relaxed) != 0) stop.store(true);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  });
  server.run(stop);
  stop.store(true);
  watcher.join();
  const live::SentinelServer::Counters c = server.counters();
  FASTMM_LOG_WARN("sentinel: stopped; {} datagram(s), {} dropped, {} sweep(s), {} failed",
                  c.datagrams,
                  c.dropped,
                  c.sweeps,
                  c.sweeps_failed);
  return live::kExitOk;
}

}  // namespace fastmm::cli
