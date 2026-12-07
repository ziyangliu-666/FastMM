#include "fastmm/live/venue_slot.hpp"

#include "fastmm/core/log.hpp"
#include "fastmm/live/session.hpp"
#include "fastmm/net/endpoint_selector.hpp"
#include "fastmm/venues/registry.hpp"

#include <fmt/format.h>

#include <x86intrin.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <exception>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fastmm::live {

namespace {

void on_order_overflow(void* ctx, const venues::EventSink&) noexcept {
  static_cast<VenueSlot*>(ctx)->order_overflows.fetch_add(1, std::memory_order_relaxed);
}

// Adaptive spin: after the last activity the network thread keeps polling for this long before it
// blocks in the reactor (for at most kNetMaxBlockMs, the cadence of Venue::poll()), so the engine's
// reaction to an event it just delivered finds the thread awake. Not on a shared CPU (net_loop).
constexpr std::int64_t kNetSpinNs = 200'000;
constexpr int kNetMaxBlockMs = 1;

const char* short_state(venues::ChannelState s) {
  switch (s) {
    case venues::ChannelState::Down:
      return "down";
    case venues::ChannelState::Connecting:
      return "conn";
    case venues::ChannelState::Live:
      return "live";
    case venues::ChannelState::Stale:
      return "stale";
  }
  return "?";
}

template <class Tag>
std::string decimal(Fixed<Tag> v) {
  char buf[kMaxDecimalChars];
  return {buf, v.to_decimal(buf)};
}

}  // namespace

std::string settle_venue_rules(const Config& cfg,
                               const InstrumentTable& configured,
                               InstrumentTable& loaded) {
  std::string refused;
  for (std::uint32_t k = 0; k < loaded.size() && k < configured.size(); ++k) {
    Instrument& now = loaded.get(InstrumentId{k});
    const Instrument& conf = configured.get(InstrumentId{k});
    if (now.venue.value >= cfg.venues.size()) continue;
    const VenueSection& v = cfg.venues[now.venue.value];
    const auto section =
        std::find_if(cfg.instruments.begin(), cfg.instruments.end(), [&](const auto& i) {
          return i.venue == v.name && i.symbol == now.symbol.view();
        });
    if (section == cfg.instruments.end()) continue;
    // One field the configuration sets, whose venue value differs.
    const auto settle =
        [&](const std::string& set, const char* field, auto& venue_value, auto conf_value) {
          if (set.empty() || venue_value == conf_value) return;
          const std::string line =
              fmt::format("venues.{}: {} {} is {} in [[instruments]], {} on the venue",
                          v.name,
                          now.symbol.view(),
                          field,
                          decimal(conf_value),
                          decimal(venue_value));
          if (v.rules_mismatch == "refuse") {
            refused += line + "\n";
          } else if (v.rules_mismatch == "warn") {
            FASTMM_LOG_WARN("{}: keeping the configured value (rules_mismatch = \"warn\")", line);
            venue_value = conf_value;
          } else {
            FASTMM_LOG_WARN("{}: using the venue's", line);
          }
        };
    settle(section->tick, "tick", now.tick, conf.tick);
    settle(section->lot, "lot", now.lot, conf.lot);
    settle(section->min_qty, "min_qty", now.min_qty, conf.min_qty);
    settle(section->max_qty, "max_qty", now.max_qty, conf.max_qty);
    settle(section->min_notional, "min_notional", now.min_notional, conf.min_notional);
  }
  if (!refused.empty())
    refused +=
        "the venue's trading rules differ from the configuration and rules_mismatch = "
        "\"refuse\": correct [[instruments]] or set rules_mismatch = \"adopt\"";
  return refused;
}

std::size_t ring_size(std::size_t bytes) {
  return std::bit_ceil(std::max<std::size_t>(bytes, 1U << 16));
}

int make_venue_slots(const Config& cfg,
                     const venues::VenueFactoryOptions& vopts,
                     InstrumentTable& instruments,
                     const char* prog,
                     VenueSlots& slots,
                     bool paper) {
  // Before any connector makes a connection: endpoint selection is read when one is made.
  const net::EndpointSelectConfig endpoints = venues::endpoint_select_config(cfg.engine);
  net::EndpointSelector::instance().configure(endpoints);
  for (const VenueSection& v : cfg.venues) {
    if (!v.endpoint_select.value_or(endpoints.enabled)) continue;
    FASTMM_LOG_INFO(
        "{}: endpoint selection on: {} connects per address, probed again every {} s, moves when "
        "{} us slower",
        v.name,
        endpoints.samples,
        endpoints.probe_interval_s,
        endpoints.switch_us);
  }
  const InstrumentTable configured = instruments;  // before the venues' reference data
  for (std::size_t i = 0; i < cfg.venues.size(); ++i) {
    auto slot = std::make_unique<VenueSlot>();
    // The source address must be one this host has: a bind to another fails every connect.
    if (const std::string e = net::check_source(venues::source_address(cfg.venues[i]));
        !e.empty()) {
      std::fprintf(stderr, "%s: venues.%s: %s\n", prog, cfg.venues[i].name.c_str(), e.c_str());
      return kExitConfig;
    }
    try {
      venues::VenueFactoryOptions vo = vopts;
      vo.dry_run = vopts.dry_run || cfg.venues[i].public_only;  // a price leader runs public-only
      vo.pool_of = cfg.venue_id(cfg.venues[i].pool_of);  // a member: orders for the primary's
      vo.pooled = !cfg.venues[i].pool_of.empty() ||
                  std::any_of(cfg.venues.begin(), cfg.venues.end(), [&](const auto& v) {
                    return v.pool_of == cfg.venues[i].name;
                  });
      slot->venue = venues::make_venue(VenueId{static_cast<std::uint8_t>(i)}, cfg.venues[i], vo);
      const venues::VenueEntry* entry = venues::VenueRegistry::instance().find(cfg.venues[i].kind);
      if (paper && !cfg.venues[i].public_only && entry != nullptr && entry->caps.order_entry) {
        auto p = std::make_unique<PaperVenue>(std::move(slot->venue), entry->caps.replace);
        slot->paper = p.get();
        slot->venue = std::move(p);
      }
    } catch (const std::exception& e) {
      std::fprintf(stderr, "%s: %s\n", prog, e.what());
      return kExitConfig;
    }
    // [[universe]]: the rules naming this venue (a pool's rules name its primary).
    std::vector<UniverseRule> rules;
    for (const UniverseRule& u : cfg.universe) {
      if (u.venue == cfg.venues[i].name) rules.push_back(u);
    }
    if (!rules.empty()) {
      if (!slot->venue->caps().discovery) {
        std::fprintf(stderr,
                     "%s: [[universe]] venue = \"%s\": kind \"%s\" does not list instruments "
                     "while the session runs\n",
                     prog,
                     cfg.venues[i].name.c_str(),
                     cfg.venues[i].kind.c_str());
        return kExitConfig;
      }
      if (cfg.engine.max_instruments <= static_cast<std::int64_t>(cfg.instruments.size())) {
        std::fprintf(stderr,
                     "%s: [[universe]] lists instruments while the session runs: [engine] "
                     "max_instruments (%lld) must leave room above the %zu configured\n",
                     prog,
                     static_cast<long long>(cfg.engine.max_instruments),
                     cfg.instruments.size());
        return kExitConfig;
      }
      FASTMM_LOG_INFO("{}: [[universe]]: {} rule(s), the instrument list read every {} s",
                      cfg.venues[i].name,
                      rules.size(),
                      std::min_element(rules.begin(),
                                       rules.end(),
                                       [](const UniverseRule& a, const UniverseRule& b) {
                                         return a.refresh_s < b.refresh_s;
                                       })
                          ->refresh_s);
      slot->venue->set_universe(std::move(rules));
    }
    if (auto r = slot->venue->load_reference_data(instruments); !r) {
      std::fprintf(stderr, "%s: %s\n", prog, r.error().c_str());
      return slot->venue->refused_account_settings() ? kExitConfig : kExitVenue;
    }
    slots.push_back(std::move(slot));
  }
  // After every venue: a pool member's reference data rewrites its primary's instruments.
  if (const std::string refused = settle_venue_rules(cfg, configured, instruments);
      !refused.empty()) {
    std::fprintf(stderr, "%s: %s\n", prog, refused.c_str());
    return kExitConfig;
  }
  return 0;
}

net::ReactorBackend resolve_net_backend(const Config& cfg) {
  net::ReactorBackend backend = net::ReactorBackend::Epoll;
  static_cast<void>(net::parse_reactor_backend(cfg.engine.net_backend, backend));  // validated
  if (net::Reactor::resolve_backend(backend) != backend) {
    FASTMM_LOG_WARN(
        "[engine] net_backend = \"io_uring\" but io_uring is not available (kernel too "
        "old, disabled or not permitted); falling back to epoll");
    backend = net::ReactorBackend::Epoll;
  }
  return backend;
}

void wire_venue_slot(VenueSlot& s,
                     VenueId vid,
                     const Config& cfg,
                     net::ReactorBackend backend,
                     const venues::SymbolTable& symbols,
                     const InstrumentTable& instruments,
                     const Seqlocked<TscCalibration>* tsc) {
  s.reactor = std::make_unique<net::Reactor>(backend);
  s.md_ring = std::make_unique<MsgRing>(ring_size(cfg.engine.md_ring_bytes));
  s.order_ring = std::make_unique<MsgRing>(ring_size(cfg.engine.order_ring_bytes));
  s.outbound = std::make_unique<MsgRing>(ring_size(cfg.engine.order_ring_bytes));
  s.md_sink.attach(s.md_ring.get(), venues::SinkPolicy::Drop);
  s.order_sink.attach(s.order_ring.get(), venues::SinkPolicy::Spin);
  s.order_sink.set_overflow_callback(&on_order_overflow, &s);
  s.venue->attach(symbols, instruments, s.md_sink, s.order_sink, s.outbound.get());
  s.venue->set_tsc_calibration_source(tsc);
  // A pool member trades its primary's instruments (the connector takes them for its order path
  // and opens no market data of its own).
  const VenueId owner = cfg.pool_plan().primary(vid);
  std::vector<InstrumentId> mine;
  for (const Instrument& inst : instruments) {
    if (inst.venue == owner) mine.push_back(inst.id);
  }
  s.venue->subscribe(mine);
}

// The flag is published after the messages (release; the network thread acquires it). The network
// thread polls it on every loop iteration, so the eventfd is written only while an adaptive one is
// blocked in the reactor.
void wake_venue(void* ctx, VenueId v) noexcept {
  auto* w = static_cast<Wake*>(ctx);
  if (v.value >= w->slots->size()) return;
  VenueSlot& s = *(*w->slots)[v.value];
  s.wake.store(true, std::memory_order_release);
  if (!w->busy && s.net_blocked.take()) s.reactor->wake();
}

namespace {

// Reactor::EventHook of a network thread: orders the engine queued while the thread handled one
// socket's event go out before the next socket's, not after the whole batch of the wait (a burst of
// market data on the depth and trade connections). The loop below still takes the flag after the
// batch, and when nothing came in.
void send_queued_orders(void* ctx) {
  auto& s = *static_cast<VenueSlot*>(ctx);
  if (s.wake.load(std::memory_order_relaxed) && s.wake.exchange(false, std::memory_order_acquire))
    s.venue->on_wake();
}

}  // namespace

bool net_cpu_shared(int engine_cpu, std::span<const int> net_cpus, std::size_t index) {
  if (index >= net_cpus.size() || net_cpus[index] < 0) return false;
  const int cpu = net_cpus[index];
  if (cpu == engine_cpu) return true;
  for (std::size_t i = 0; i < net_cpus.size(); ++i) {
    if (i != index && net_cpus[i] == cpu) return true;
  }
  return false;
}

bool net_never_blocks(SpinMode spin, int cpu, bool shared_cpu, bool spin_dedicated) noexcept {
  return spin == SpinMode::Busy || (spin_dedicated && cpu >= 0 && !shared_cpu);
}

std::vector<std::vector<std::size_t>> net_groups(int engine_cpu,
                                                 std::span<const int> net_cpus,
                                                 std::size_t venues,
                                                 SpinMode spin,
                                                 bool spin_dedicated) {
  std::vector<std::vector<std::size_t>> groups;
  const bool polls = spin == SpinMode::Busy || spin_dedicated;
  for (std::size_t i = 0; i < venues; ++i) {
    const int cpu = i < net_cpus.size() ? net_cpus[i] : -1;
    if (polls && cpu >= 0 && cpu != engine_cpu) {
      const auto same = [&](const std::vector<std::size_t>& g) { return net_cpus[g[0]] == cpu; };
      if (const auto it = std::find_if(groups.begin(), groups.end(), same); it != groups.end()) {
        it->push_back(i);
        continue;
      }
    }
    groups.push_back({i});
  }
  return groups;
}

namespace {

// One venue's turn of its network thread: its reactor (blocking for at most kNetMaxBlockMs when
// `block`), Venue::poll(), the orders the engine queued, the gateway's hook, and the engine's
// wake-up when events went out. True when anything happened. `pushed`: the sinks' count the last
// turn saw.
bool net_turn(VenueSlot& s, bool busy, bool block, std::uint64_t& pushed) {
  int wait_ms = 0;
  // A posted task may switch s.blocked during run_once(): clear the flag that was set.
  SleepFlag* const blocked = s.blocked;
  if (block) {
    // The engine takes the flag after it published (wake_venue, GatewayClient::wake_venue):
    // either this recheck sees the work or the engine writes the eventfd.
    blocked->set();
    if (!s.wake.load(std::memory_order_acquire) &&
        (s.pending == nullptr || !s.pending(s.hook_ctx)) && !s.stop.load(std::memory_order_acquire))
      wait_ms = kNetMaxBlockMs;
  }
  bool active = s.reactor->run_once(wait_ms) > 0;
  if (block) blocked->clear();
  s.venue->poll();
  if (s.wake.load(std::memory_order_relaxed) && s.wake.exchange(false, std::memory_order_acquire)) {
    s.venue->on_wake();
    active = true;
  }
  if (s.hook != nullptr && s.hook(s.hook_ctx) != 0) active = true;
  Waker* const consumer = s.consumer;
  if (busy && consumer == nullptr) return active;
  if (const std::uint64_t p = s.md_sink.pushed() + s.order_sink.pushed(); p != pushed) {
    pushed = p;
    if (consumer != nullptr) consumer->notify();
    active = true;
  }
  return active;
}

}  // namespace

// Events pushed to the engine notify its feed, which wakes the engine only while it is blocked
// (Engine::block_idle). A group's venues take their turns one after the other; net_groups makes a
// group only where its thread polls, so it never blocks.
void net_loop(std::span<VenueSlot* const> group,
              int cpu,
              std::size_t index,
              SpinMode spin,
              bool shared_cpu,
              bool spin_dedicated) {
  const std::string name = "fm-net-" + std::to_string(index);
  set_thread_name(name.c_str());
  pin_to_cpu(cpu);
  Logger::instance().attach_current_thread();
  for (VenueSlot* s : group) {
    s->venue->connect(*s->reactor);
    connect_md_copies(*s);
    s->reactor->set_after_event(&send_queued_orders, s);
  }
  const bool busy = spin == SpinMode::Busy;
  // Adaptive, alone on its core: polls like busy, and still notifies an adaptive engine.
  const bool never_block =
      group.size() > 1 || net_never_blocks(spin, cpu, shared_cpu, spin_dedicated);
  const std::int64_t spin_ns = shared_cpu ? 0 : kNetSpinNs;
  if (group.size() > 1)
    FASTMM_LOG_INFO("{}: CPU {} runs {} venues on this thread; polls without blocking",
                    name,
                    cpu,
                    group.size());
  else if (shared_cpu && !busy)
    FASTMM_LOG_INFO(
        "{}: CPU {} is shared with another pinned thread; blocks when idle, no spin", name, cpu);
  else if (never_block && !busy)
    FASTMM_LOG_INFO(
        "{}: CPU {} is its own; polls without blocking (net_spin_dedicated)", name, cpu);
  std::vector<std::uint64_t> pushed(group.size(), 0);
  std::int64_t idle_since = 0;  // 0 while active
  bool block = false;
  // The session stops every venue at once.
  const std::atomic<bool>& stop = group.front()->stop;
  while (!stop.load(std::memory_order_relaxed)) {
    bool active = false;
    for (std::size_t k = 0; k < group.size(); ++k) {
      if (net_turn(*group[k], busy, block, pushed[k])) active = true;
    }
    if (never_block) continue;
    block = false;
    if (active) {
      idle_since = 0;
    } else if (idle_since == 0) {
      idle_since = net::Reactor::now_ns();
    } else if (net::Reactor::now_ns() - idle_since >= spin_ns) {
      block = true;
    } else {
      _mm_pause();
    }
  }
  for (VenueSlot* s : group) s->venue->on_wake();  // flush cancels queued during shutdown
  // Writes the sockets did not take at once go out on their writable events: run the reactors
  // until a round of waits (5 ms, 1 ms each in a group) finds nothing to do, 100 ms at most.
  const std::int64_t linger_until = net::Reactor::now_ns() + 100'000'000;
  const int wait_ms = group.size() > 1 ? 1 : 5;
  for (bool busy_io = true; busy_io && net::Reactor::now_ns() < linger_until;) {
    busy_io = false;
    for (VenueSlot* s : group) {
      if (s->reactor->run_once(wait_ms) > 0) busy_io = true;
    }
  }
  for (VenueSlot* s : group) {
    disconnect_md_copies(*s);
    s->venue->disconnect();
    s->reactor->run_once(0);
  }
}

void net_loop(
    VenueSlot& s, int cpu, std::size_t index, SpinMode spin, bool shared_cpu, bool spin_dedicated) {
  VenueSlot* const one[] = {&s};
  net_loop(std::span<VenueSlot* const>(one), cpu, index, spin, shared_cpu, spin_dedicated);
}

std::vector<CopyCore> md_copy_cores(const Config& cfg, int engine_cpu) {
  std::vector<CopyCore> out;
  std::vector<int> seen;  // one entry per copy thread: (venue, core) pairs flattened to cores
  for (const VenueSection& v : cfg.venues) {
    std::vector<int> mine;
    for (const int c : v.md_copy_cpus) {
      if (c >= 0 && std::find(mine.begin(), mine.end(), c) == mine.end()) mine.push_back(c);
    }
    seen.insert(seen.end(), mine.begin(), mine.end());
  }
  const std::span<const int> net(cfg.engine.net_cpus);
  for (const int c : seen) {
    if (std::find_if(out.begin(), out.end(), [c](const CopyCore& k) { return k.cpu == c; }) !=
        out.end())
      continue;
    const bool shared = c == engine_cpu || std::find(net.begin(), net.end(), c) != net.end() ||
                        std::count(seen.begin(), seen.end(), c) > 1;
    out.push_back(
        {c, cfg.spin_mode() == SpinMode::Busy || (cfg.engine.net_spin_dedicated && !shared)});
  }
  return out;
}

void wire_md_copies(VenueSlot& s,
                    std::size_t index,
                    const Config& cfg,
                    net::ReactorBackend backend,
                    MdCopyThreads* threads) {
  const VenueSection& v = cfg.venues[index];
  const std::uint32_t asked = s.venue->md_copies_requested();
  const int n =
      std::max(v.md_copies, static_cast<int>(std::min<std::uint32_t>(asked, kMaxMdCopies)));
  if (n == 0) return;
  if (asked != 0 && v.md_copies != 0 && std::cmp_not_equal(asked, v.md_copies))
    FASTMM_LOG_WARN("{}: md_copies = {} and the connector's own key asks for {}; opening {}",
                    v.name,
                    v.md_copies,
                    asked,
                    n);
  if (threads == nullptr && !v.md_copy_cpus.empty())
    FASTMM_LOG_WARN("{}: md_copy_cpus is not used here; the copies run on the venue's thread",
                    v.name);
  const std::vector<CopyCore> cores = md_copy_cores(cfg, cfg.engine.cpu);
  s.md_filter = std::make_unique<venues::UpdateFilter>();
  for (int k = 0; k < n; ++k) {
    MdCopyThread* t = nullptr;
    bool made = false;
    if (threads != nullptr && std::cmp_less(k, v.md_copy_cpus.size())) {
      const int cpu = v.md_copy_cpus[static_cast<std::size_t>(k)];
      const std::string name =
          cpu >= 0 ? fmt::format("fm-mdc-{}-{}", index, cpu) : fmt::format("fm-mdc-{}-u", index);
      for (auto& x : *threads) {
        if (x->name == name) t = x.get();
      }
      if (t == nullptr) {
        auto nt = std::make_unique<MdCopyThread>();
        nt->name = name;
        nt->cpu = cpu;
        for (const CopyCore& c : cores) {
          if (c.cpu == cpu) nt->never_block = c.never_block;
        }
        nt->reactor = std::make_unique<net::Reactor>(backend);
        nt->ring = std::make_unique<MsgRing>(ring_size(cfg.engine.md_ring_bytes));
        nt->sink.attach(nt->ring.get(), venues::SinkPolicy::Drop);
        t = nt.get();
        threads->push_back(std::move(nt));
        made = true;
      }
    }
    std::unique_ptr<venues::MdCopy> copy =
        s.venue->make_md_copy(t != nullptr ? t->sink : s.md_sink, *s.md_filter);
    if (copy == nullptr) {
      if (made) threads->pop_back();
      if (k == 0) {
        FASTMM_LOG_WARN("{}: the connector opens no market-data copies here; md_copies ignored",
                        v.name);
        s.md_filter.reset();
      }
      return;
    }
    if (t != nullptr) {
      t->copies.push_back(std::move(copy));
    } else {
      s.md_copies.push_back(std::move(copy));
    }
  }
  FASTMM_LOG_INFO("{}: {} market-data cop{} ({} on the venue's thread)",
                  v.name,
                  n,
                  n == 1 ? "y" : "ies",
                  s.md_copies.size());
}

void connect_md_copies(VenueSlot& s) {
  for (auto& c : s.md_copies) c->connect(*s.reactor);
}

void disconnect_md_copies(VenueSlot& s) {
  for (auto& c : s.md_copies) c->disconnect();
}

namespace {

// fm-mdc-*: the copies' reactor, blocking for at most kNetMaxBlockMs between frames unless the
// thread never blocks; the engine is notified after anything was pushed.
void md_copy_loop(MdCopyThread& t) {
  set_thread_name(t.name.c_str());
  pin_to_cpu(t.cpu);
  Logger::instance().attach_current_thread();
  for (auto& c : t.copies) c->connect(*t.reactor);
  std::uint64_t pushed = 0;
  while (!t.stop.load(std::memory_order_relaxed)) {
    static_cast<void>(t.reactor->run_once(t.never_block ? 0 : kNetMaxBlockMs));
    if (Waker* const consumer = t.consumer; consumer != nullptr) {
      if (const std::uint64_t p = t.sink.pushed(); p != pushed) {
        pushed = p;
        consumer->notify();
      }
    }
  }
  for (auto& c : t.copies) c->disconnect();
  static_cast<void>(t.reactor->run_once(0));
}

}  // namespace

void start_md_copy_threads(MdCopyThreads& threads) {
  for (auto& t : threads) t->thread = std::thread([p = t.get()] { md_copy_loop(*p); });
}

void stop_md_copy_threads(MdCopyThreads& threads) {
  for (auto& t : threads) {
    t->stop.store(true, std::memory_order_relaxed);
    t->reactor->wake();
  }
  for (auto& t : threads) {
    if (t->thread.joinable()) t->thread.join();
    log_md_copies(t->copies);
  }
}

void log_md_copies(std::span<const std::unique_ptr<venues::MdCopy>> copies) {
  for (const auto& c : copies) {
    const venues::MdCopyStats st = c->stats();
    const std::uint64_t carried = st.first + st.late;
    FASTMM_LOG_INFO(
        "{}: {} frames, {:.1f} MB received; delivered {} of its {} updates first ({:.1f}%); "
        "dropped {}, "
        "malformed {}, released {}, reconnects {}",
        c->name(),
        st.messages,
        static_cast<double>(st.bytes) / 1e6,
        st.first,
        carried,
        carried == 0 ? 0.0 : 100.0 * static_cast<double>(st.first) / static_cast<double>(carried),
        st.dropped,
        st.malformed,
        st.released,
        st.reconnects);
  }
}

void start_net_threads(VenueSlots& slots, const Config& cfg, int engine_cpu) {
  const std::span<const int> cpus(cfg.engine.net_cpus);
  const SpinMode spin = cfg.spin_mode();
  const bool dedicated = cfg.engine.net_spin_dedicated;
  for (const std::vector<std::size_t>& g :
       net_groups(engine_cpu, cpus, slots.size(), spin, dedicated)) {
    const std::size_t i = g.front();
    const int cpu = i < cpus.size() ? cpus[i] : -1;
    if (g.size() == 1) {
      const bool shared = net_cpu_shared(engine_cpu, cpus, i);
      slots[i]->thread = std::thread([s = slots[i].get(), cpu, i, spin, shared, dedicated] {
        net_loop(*s, cpu, i, spin, shared, dedicated);
      });
      continue;
    }
    std::vector<VenueSlot*> members;
    members.reserve(g.size());
    for (const std::size_t k : g) members.push_back(slots[k].get());
    slots[i]->thread = std::thread([members = std::move(members), cpu, i, spin, dedicated] {
      net_loop(std::span<VenueSlot* const>(members), cpu, i, spin, false, dedicated);
    });
  }
}

void tick_venues(VenueSlots& slots, bool log_status) {
  for (auto& s : slots) {
    venues::Venue* v = s->venue.get();
    s->reactor->post([v] { v->on_timer(net::Reactor::now_ns()); });
    if (log_status) log_venue_status(*v);
  }
}

bool cancel_all_venues(VenueSlots& slots, const Config& cfg, VenueMask skip) {
  bool ok = true;
  for (std::size_t i = 0; i < slots.size(); ++i) {
    if (i < cfg.venues.size() && cfg.venues[i].public_only) continue;  // nothing to cancel
    if (i < 64 && ((skip >> i) & 1U) != 0) continue;
    ok = slots[i]->venue->cancel_all() && ok;
  }
  return ok;
}

void stop_venues(VenueSlots& slots, MdCopyThreads* copy_threads) {
  for (auto& s : slots) {
    s->stop.store(true);
    s->reactor->wake();
  }
  for (auto& s : slots) {
    if (s->thread.joinable()) s->thread.join();
  }
  if (copy_threads != nullptr) stop_md_copy_threads(*copy_threads);
  for (auto& s : slots) log_md_copies(s->md_copies);
}

void log_venues_final(const VenueSlots& slots) {
  for (const auto& s : slots) {
    const venues::VenueStatus st = s->venue->status();
    FASTMM_LOG_INFO(
        "[{}] final: books={}/{} md_msgs={} resyncs={} orders={} cancels={} order_events={} "
        "reconnects={}",
        s->venue->name(),
        st.books_synced,
        st.books_total,
        st.md_messages,
        st.resyncs,
        st.orders_sent,
        st.cancels_sent,
        st.order_events,
        st.reconnects);
    log_wire_latency(s->venue->name(), st, true);
    log_feed(s->venue->name(), st.feed, true);
  }
}

void log_venue_status(const venues::Venue& v) {
  const venues::VenueStatus st = v.status();
  FASTMM_LOG_INFO(
      "[{}] md={} user={} order={} books={}/{} md_msgs={} resyncs={} malformed={} dropped={} "
      "orders={} cancels={} order_events={} shadows={} swept={} refused={} rest={}/{}err "
      "reconnects={} clock_offset_ms={} rate_refused(weight/10s/1m/1d/paused)={}/{}/{}/{}/{}",
      v.name(),
      short_state(st.md),
      short_state(st.user),
      short_state(st.order),
      st.books_synced,
      st.books_total,
      st.md_messages,
      st.resyncs,
      st.md_malformed,
      st.md_dropped,
      st.orders_sent,
      st.cancels_sent,
      st.order_events,
      st.shadows,
      st.shadows_swept,
      st.shadows_refused,
      st.rest_requests,
      st.rest_errors,
      st.reconnects,
      st.clock_offset_ms,
      st.refused_weight,
      st.refused_orders_10s,
      st.refused_orders_1m,
      st.refused_orders_1d,
      st.refused_paused);
  if (st.books_released != 0 || st.md_bytes != 0)
    FASTMM_LOG_INFO("[{}] market data: {:.1f} MB received, {} books released",
                    v.name(),
                    static_cast<double>(st.md_bytes) / 1e6,
                    st.books_released);
  log_wire_latency(v.name(), st, false);
  log_feed(v.name(), st.feed, false);
}

void log_wire_latency(std::string_view venue, const venues::VenueStatus& st, bool final) {
  const std::string_view tag = final ? std::string_view("final ") : std::string_view();
  // The session's percentiles, then the last minute's and the last hour's: a long session's
  // totals hide a recent tail.
  const venues::WireLatencyWindow& m = st.wire_1m;
  const venues::WireLatencyWindow& h = st.wire_1h;
  if (st.wire_tick_to_trade.count != 0) {
    FASTMM_LOG_INFO(
        "[{}] {}order latency: wire_t2t p50={}ns p99={}ns n={} encode p50={}ns send p50={}ns n={}; "
        "last 1m: wire_t2t p50={}ns p99={}ns n={} send p99={}ns; "
        "last 1h: wire_t2t p50={}ns p99={}ns n={} send p99={}ns",
        venue,
        tag,
        st.wire_tick_to_trade.p50_ns,
        st.wire_tick_to_trade.p99_ns,
        st.wire_tick_to_trade.count,
        st.order_encode.p50_ns,
        st.order_send.p50_ns,
        st.order_send.count,
        m.tick_to_trade.p50_ns,
        m.tick_to_trade.p99_ns,
        m.tick_to_trade.count,
        m.send.p99_ns,
        h.tick_to_trade.p50_ns,
        h.tick_to_trade.p99_ns,
        h.tick_to_trade.count,
        h.send.p99_ns);
  } else if (st.order_send.count != 0) {
    FASTMM_LOG_INFO(
        "[{}] {}order latency: encode p50={}ns send p50={}ns n={}; last 1m: send p50={}ns "
        "p99={}ns n={}; last 1h: send p50={}ns p99={}ns n={}",
        venue,
        tag,
        st.order_encode.p50_ns,
        st.order_send.p50_ns,
        st.order_send.count,
        m.send.p50_ns,
        m.send.p99_ns,
        m.send.count,
        h.send.p50_ns,
        h.send.p99_ns,
        h.send.count);
  }
}

void log_feed(std::string_view venue, const venues::VenueFeedStatus& f, bool final) {
  if (f.state == venues::FeedState::None) return;
  FASTMM_LOG_INFO(
      "[{}] {}feed={} packets={} a={} b={} gaps={} recovered={} lost={} snapshots={} "
      "overflows={} book_errors={} book_recentres={} kernel_to_t0 p50={}ns p99={}ns",
      venue,
      final ? std::string_view("final ") : std::string_view(),
      to_string(f.state),
      f.packets,
      f.line_packets[0],
      f.line_packets[1],
      f.gaps,
      f.recovered,
      f.unrecovered,
      f.snapshot_recoveries,
      f.recovery_overflows,
      f.book_errors,
      f.book_recentres,
      f.kernel_to_t0.p50_ns,
      f.kernel_to_t0.p99_ns);
}

namespace {

StatusLatency wire_status_latency(const venues::WireLatencyStats& w) noexcept {
  return StatusLatency{w.count, w.p50_ns, w.p99_ns, w.p999_ns, w.max_ns};
}

void copy_feed_status(const venues::VenueFeedStatus& f, StatusFeed& out) noexcept {
  out.state = static_cast<std::uint8_t>(f.state);
  out.backend = f.backend;
  out.xdp_mode = f.xdp_mode;
  out.packets = f.packets;
  out.bytes = f.bytes;
  for (std::size_t l = 0; l < 2; ++l) {
    out.line_packets[l] = f.line_packets[l];
    out.line_duplicates[l] = f.line_duplicates[l];
    out.line_skew_mean_ns[l] = f.line_skew_mean_ns[l];
    out.line_skew_max_ns[l] = f.line_skew_max_ns[l];
  }
  out.gaps = f.gaps;
  out.recovered = f.recovered;
  out.unrecovered = f.unrecovered;
  out.snapshot_recoveries = f.snapshot_recoveries;
  out.recovery_overflows = f.recovery_overflows;
  out.reorder_high_water = f.reorder_high_water;
  out.requests = f.requests;
  out.malformed = f.malformed;
  out.book_errors = f.book_errors;
  out.book_recentres = f.book_recentres;
  out.book_recentre_failures = f.book_recentre_failures;
  out.kernel_to_t0 = wire_status_latency(f.kernel_to_t0);
  out.xdp_rx_dropped = f.xdp_rx_dropped;
  out.xdp_rx_invalid_descs = f.xdp_rx_invalid_descs;
  out.xdp_rx_ring_full = f.xdp_rx_ring_full;
  out.xdp_fill_ring_empty = f.xdp_fill_ring_empty;
  out.xdp_fallback = f.xdp_fallback;
}

}  // namespace

void fill_status_venue(const venues::VenueStatus& st, StatusVenue& sv) noexcept {
  sv.md = static_cast<std::uint8_t>(st.md);
  sv.user = static_cast<std::uint8_t>(st.user);
  sv.order = static_cast<std::uint8_t>(st.order);
  sv.books_synced = st.books_synced;
  sv.books_total = st.books_total;
  sv.md_messages = st.md_messages;
  sv.resyncs = st.resyncs;
  sv.orders_sent = st.orders_sent;
  sv.cancels_sent = st.cancels_sent;
  sv.replaces_sent = st.replaces_sent;
  sv.order_events = st.order_events;
  sv.reconnects = st.reconnects;
  sv.rest_errors = st.rest_errors;
  sv.rate_limit_cooldowns = st.rate_limit_cooldowns;
  sv.refused_weight = st.refused_weight;
  sv.refused_orders_10s = st.refused_orders_10s;
  sv.refused_orders_1m = st.refused_orders_1m;
  sv.refused_orders_1d = st.refused_orders_1d;
  sv.refused_paused = st.refused_paused;
  sv.clock_offset_ms = st.clock_offset_ms;
  sv.wire_tick_to_trade = wire_status_latency(st.wire_tick_to_trade);
  sv.wire_tick_to_trade_1m = wire_status_latency(st.wire_1m.tick_to_trade);
  sv.wire_tick_to_trade_1h = wire_status_latency(st.wire_1h.tick_to_trade);
  copy_feed_status(st.feed, sv.feed);
}

void fill_status_budget(const OrderBudget& b, StatusVenue& sv) noexcept {
  const auto window = [](const RateWindow& w) {
    StatusWindow out;
    out.window_ms = w.window_ms;
    out.used = w.used;
    out.admits = w.known() ? w.admits() : 0;
    out.limit = w.limit;
    return out;
  };
  sv.budget_known = b.venue_known ? 1 : 0;
  sv.budget_paused = b.venue_paused ? 1 : 0;
  sv.orders_10s = window(b.orders_10s);
  sv.orders_1m = window(b.orders_1m);
  sv.orders_1d = window(b.orders_1d);
  sv.weight = window(b.weight);
}

}  // namespace fastmm::live
