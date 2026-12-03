#include "fastmm/backtest/journal_follower.hpp"

#include "fastmm/backtest/journal_state.hpp"
#include "fastmm/backtest/journal_tail.hpp"
#include "fastmm/core/journal.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/thread_utils.hpp"
#include "fastmm/sim/sim_backend.hpp"
#include "fastmm/sim/sim_driver.hpp"

#include <fmt/format.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <utility>
#include <vector>

namespace fastmm::bt {

namespace {

// A record the engine steps on: what JournalFeed hands it, less the strategy's states, which ride
// along with the record before them.
bool steps(const EventHeader& h) noexcept {
  return sim::JournalFeed::is_inbound(h) && h.type != EventType::StrategyState;
}

std::string header_strategy(const JournalFileHeader& h) {
  return std::string(h.strategy, strnlen(h.strategy, sizeof h.strategy));
}

}  // namespace

// The records between the tail and the feed. next() hands them over one at a time, and before it
// hands over a record the engine steps on it has read on to the next such record: the outbound
// records of the step go to the transport, the state a take-over restores is staged.
struct JournalFollower::Puller {
  JournalTail tail;
  JournalFollower& owner;
  std::deque<std::vector<std::uint64_t>> queue;
  std::size_t steps_queued = 0;  // records in `queue` the engine steps on
  bool handed = false;           // queue.front() went out with the last next()
  bool ended = false;            // the tail has nothing more to give
  StateAssembler states;
  std::optional<std::string> restored;
  std::uint32_t restored_version = 0;
  sim::ReplayTransport* transport = nullptr;
  IEngineRunner* runner = nullptr;
  std::string error;                  // a state the replay cannot restore
  std::array<char, 256> failed{};     // why a record could not be read (pull)
  std::optional<std::string> staged;  // a take-over's state read before the runner was there
  std::uint32_t staged_version = 0;

  Puller(std::string path, Duration grace, JournalFollower& o)
      : tail(std::move(path), grace), owner(o) {}

  [[nodiscard]] bool stopping() const noexcept {
    return owner.stop_.load(std::memory_order_relaxed);
  }

  // One record more from the tail into the queue; false at its end.
  bool fill() {
    while (!ended) {
      if (stopping()) {
        ended = true;
        break;
      }
      const EventHeader* h = nullptr;
      switch (tail.next(h)) {
        case JournalTail::Step::Record:
          take(*h);
          return true;
        case JournalTail::Step::End:
          ended = true;
          break;
        case JournalTail::Step::Wait:
          owner.caught_up_.store(true, std::memory_order_relaxed);
          if (owner.gone_.load(std::memory_order_acquire)) {
            tail.give_up();
            break;
          }
          sleep_for(owner.opt_.poll);
          break;
      }
    }
    return false;
  }

  void take(const EventHeader& h) {
    std::vector<std::uint64_t> words((h.len + 7) / 8);
    std::memcpy(words.data(), &h, h.len);
    queue.push_back(std::move(words));
    if (steps(h)) ++steps_queued;
    if ((h.flags & EventHeader::kOutbound) != 0 && transport != nullptr) transport->expect(h);
    if (const RecordedState* s = states.add(h)) on_state(*s);
  }

  void on_state(const RecordedState& s) {
    if (s.kind == StrategyStateMsg::Kind::Restored && !restored) {
      restored = s.strategy;
      restored_version = s.version;
      return;
    }
    if (!s.take_over) return;
    if (!s.strategy.empty() && runner != nullptr && runner->keeps_state() &&
        s.version != runner->strategy_state_version()) {
      error = fmt::format("the state taken over at {} ns has state_version {}, this build {}",
                          s.at.ns,
                          s.version,
                          runner->strategy_state_version());
      owner.stop_.store(true, std::memory_order_relaxed);
      return;
    }
    if (runner == nullptr) {
      staged = s.strategy;
      staged_version = s.version;
      return;
    }
    runner->stage_strategy_state(s.strategy);
  }

  // Up to the first record the engine steps on: the session's start, its restored state.
  void prime() {
    while (steps_queued == 0 && fill()) {
    }
  }

  [[nodiscard]] static const EventHeader* header_of(const std::vector<std::uint64_t>& w) noexcept {
    return reinterpret_cast<const EventHeader*>(w.data());
  }

  const EventHeader* next() {
    if (handed) {
      if (steps(*header_of(queue.front()))) --steps_queued;
      queue.pop_front();
      handed = false;
    }
    if (queue.empty() && !fill()) return nullptr;
    const EventHeader* h = header_of(queue.front());
    if (steps(*h)) {
      while (steps_queued < 2 && fill()) {
      }
      h = header_of(queue.front());
      owner.events_.fetch_add(1, std::memory_order_relaxed);
    }
    handed = true;
    return h;
  }

  // A record that cannot be read (a part that is not this session's, a torn one) ends the follow
  // with an error: the replay stops short of the journal's end, and its state is not the session's
  // there.
  static const EventHeader* pull(void* ctx) noexcept {
    auto* p = static_cast<Puller*>(ctx);
    try {
      return p->next();
    } catch (const std::exception& e) {
      std::snprintf(p->failed.data(), p->failed.size(), "%s", e.what());
    } catch (...) {
      std::snprintf(p->failed.data(), p->failed.size(), "%s", "the journal could not be read");
    }
    p->ended = true;
    return nullptr;
  }
};

JournalFollower::JournalFollower(std::string path, ReplayStrategy strategy, FollowerOptions options)
    : path_(std::move(path)), strategy_(std::move(strategy)), opt_(options) {}

JournalFollower::~JournalFollower() {
  stop_.store(true, std::memory_order_relaxed);
  if (thread_.joinable()) thread_.join();
}

void JournalFollower::start() {
  thread_ = std::thread([this] {
    set_thread_name("fm-follow");
    run();
  });
}

void JournalFollower::writer_gone() noexcept {
  gone_.store(true, std::memory_order_release);
}

std::optional<FollowerResult> JournalFollower::result(Duration wait) {
  writer_gone();
  std::unique_lock<std::mutex> lock(mu_);
  cv_.wait_for(lock, std::chrono::nanoseconds(wait.ns), [&] { return result_.has_value(); });
  return result_;
}

bool JournalFollower::ended() noexcept {
  const std::lock_guard<std::mutex> lock(mu_);
  return result_.has_value();
}

void JournalFollower::finish(FollowerResult r) {
  {
    const std::lock_guard<std::mutex> lock(mu_);
    result_ = std::move(r);
  }
  cv_.notify_all();
}

void JournalFollower::run() {
  FollowerResult r;
  try {
    Puller puller(path_, opt_.trailer_grace, *this);
    // The prologue: the tail opens it once the writer has put it down.
    JournalReader reader;
    for (;;) {
      if (stop_.load(std::memory_order_relaxed)) {
        r.error = "stopped before the journal had a prologue";
        finish(std::move(r));
        return;
      }
      if (puller.tail.open()) break;
      if (gone_.load(std::memory_order_acquire)) {
        r.error = "the journal was never written";
        finish(std::move(r));
        return;
      }
      sleep_for(opt_.poll);
    }
    if (auto o = reader.open_prologue(path_); !o)
      throw std::runtime_error("journal " + path_ + ": " + reader.describe(o.error()));
    const std::string recorded = header_strategy(reader.header());
    if (recorded != strategy_.name)
      throw std::runtime_error("the journal's strategy is '" + recorded + "', this one's '" +
                               strategy_.name + "'");
    BacktestConfig cfg = journal_config(reader, path_);
    puller.prime();
    if (puller.restored) cfg.engine.initial_state = *puller.restored;

    // The feed starts at the end of what the reader holds (nothing) and reads on once the
    // transport and the runner are there for what the records say.
    const LogQuietScope quiet;
    sim::ReplayBackend backend(reader, Timestamp{reader.header().start_ts_ns});
    ReplayRun run;
    run.strategy = strategy_.name;
    ReplayOptions opt;
    build_replay(reader, cfg, opt, strategy_.make ? &strategy_ : nullptr, backend, run);
    if (run.runner->keeps_state() && puller.restored && !puller.restored->empty() &&
        puller.restored_version != run.runner->strategy_state_version())
      throw std::runtime_error(
          fmt::format("the journal's restored state has state_version {}, this build {}",
                      puller.restored_version,
                      run.runner->strategy_state_version()));
    // What the queue holds already (the session's start) and what comes from here on.
    for (const auto& w : puller.queue) {
      const EventHeader& h = *Puller::header_of(w);
      if ((h.flags & EventHeader::kOutbound) != 0) backend.transport.expect(h);
    }
    puller.transport = &backend.transport;
    puller.runner = run.runner.get();
    if (puller.staged) {
      RecordedState s;
      s.take_over = true;
      s.strategy = std::move(*puller.staged);
      s.version = puller.staged_version;
      puller.staged.reset();
      puller.on_state(s);
    }
    reader.set_pull(&Puller::pull, &puller);
    backend.feed.read_on();
    sim::ReplayDriver driver(backend.clock, backend.feed, backend.hooks);
    {
      const LogClockScope log_clock(backend.clock);
      r.events = driver.run_all();
      // The session finished its engine (on_stop, the last cancels): so does the replay. One that
      // died did not, and the state is the one after its last event.
      r.clean_end = backend.feed.has_finish_ts();
      if (r.clean_end) driver.finish();
    }
    r.engine_ns = backend.clock.now().ns;
    r.error = puller.error;
    if (r.error.empty() && puller.failed[0] != '\0') r.error = puller.failed.data();
    if (r.error.empty() && stop_.load(std::memory_order_relaxed) &&
        !gone_.load(std::memory_order_acquire))
      r.error = "stopped";
    // A journal cut short (its writer died) can end between an event and what the session sent
    // in answer to it: the replay sends that once more than the journal holds.
    const std::int64_t mismatch = backend.transport.first_mismatch();
    const std::uint64_t sent = backend.transport.attempts();
    const std::uint64_t recorded_out = backend.transport.expected_total();
    r.exact = mismatch < 0 && (sent == recorded_out || (!r.clean_end && sent > recorded_out));
    if (mismatch >= 0) {
      const auto& act = backend.transport.mismatch_actual();
      r.mismatch = fmt::format(
          "message {} differs: the replay sent {}",
          mismatch,
          act.empty() ? std::string("nothing")
                      : describe_outbound(*reinterpret_cast<const EventHeader*>(act.data())));
    } else if (!r.exact) {
      r.mismatch =
          fmt::format("the replay sent {} message(s), the journal records {}", sent, recorded_out);
    }
    r.state_version = run.runner->strategy_state_version();
    r.has_state = run.runner->snapshot_strategy_state(r.state);
  } catch (const std::exception& e) {
    r.error = e.what();
  }
  finish(std::move(r));
}

}  // namespace fastmm::bt
