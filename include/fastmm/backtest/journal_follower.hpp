#pragma once
// JournalFollower: a replay of a session's journal that follows it as the session writes it, so
// that its strategy's state is the session's at whatever moment the journal ends.
//
// A warm standby ([engine] standby_follow, src/live/session.cpp) runs one next to the session it
// stands by for. When that session dies, the journal ends where its writer stopped; the follower
// replays to there and hands over its strategy's state(), which the standby restores in place of
// the state file the dead session wrote up to state_interval_s before. The replay is the one
// fastmm-replay runs (replay.hpp): the same engine over the journal's inbound records, at the
// engine clock they carry, with the journal's own configuration, and every message it sends
// compared with the journal's outbound records. exact() says whether it sent what the session sent,
// which is what makes its state the session's.
//
//   JournalTail --records--> lookahead --JournalReader::set_pull--> JournalFeed --> engine
//                               |--outbound records--> ReplayTransport::expect
//                               |--the state after a TakeOver--> stage_strategy_state
//
// The records come off a JournalTail on the follower's own thread, which pulls up to the next
// inbound record before it hands one to the engine: what the session sent in answer to an event,
// and the state a take-over restored, are known before the event is replayed. At the live end of
// the journal the replay is therefore one inbound record behind the writer, a few microseconds of
// the session. The thread logs nothing of the replay (LogQuietScope): the session logged it.
#include "fastmm/backtest/replay.hpp"
#include "fastmm/core/time.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace fastmm::bt {

struct FollowerOptions {
  // Wall time between looks at the end of the file.
  Duration poll = milliseconds(1);
  // JournalTail: how long a trailer waits for a next part before it is the end.
  Duration trailer_grace = seconds(30);
};

// The follower's end: where the journal ended for it and the strategy's state there.
struct FollowerResult {
  std::string error;       // why the follow stopped short (empty: it reached the end)
  std::string state;       // the strategy's state() at the end; empty when it keeps none
  bool has_state = false;  // the strategy gave a state
  std::uint32_t state_version = 0;
  // Every message the replay sent was the journal's, in order, and it sent every one of them
  // (past the end of a journal cut short, it may have sent more).
  bool exact = false;
  std::string mismatch;        // the first that was not, described
  bool clean_end = false;      // the journal ends with the session's own finish
  std::uint64_t events = 0;    // inbound records replayed
  std::int64_t engine_ns = 0;  // the engine clock of the last of them
};

class JournalFollower {
 public:
  // `path`: the first part of the journal (it may not exist yet). `strategy`: the replayed one; an
  // empty `make` takes the registered strategy of that name. The journal's strategy must have the
  // same name.
  JournalFollower(std::string path, ReplayStrategy strategy, FollowerOptions options = {});
  ~JournalFollower();
  JournalFollower(const JournalFollower&) = delete;
  JournalFollower& operator=(const JournalFollower&) = delete;

  void start();
  // The journal's writer is gone (its process has exited, or died): what is written is the whole
  // session, and the replay ends at the end of it.
  void writer_gone() noexcept;
  // Waits up to `wait` for the replay to end; nothing when it has not. Ends it with writer_gone()
  // first. Once it has ended, the same result every time.
  [[nodiscard]] std::optional<FollowerResult> result(Duration wait);

  // The replay has ended by itself: the journal ended (its session stopped), or it could not be
  // followed. Any thread.
  [[nodiscard]] bool ended() noexcept;
  // The replay has reached the end of what is written at least once: it follows the writer rather
  // than catching up with it. Any thread.
  [[nodiscard]] bool caught_up() const noexcept {
    return caught_up_.load(std::memory_order_relaxed);
  }
  // Inbound records replayed so far. Any thread.
  [[nodiscard]] std::uint64_t events() const noexcept {
    return events_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] const std::string& path() const noexcept { return path_; }

 private:
  struct Puller;
  void run();
  void finish(FollowerResult r);

  std::string path_;
  ReplayStrategy strategy_;
  FollowerOptions opt_;
  std::thread thread_;
  std::atomic<bool> gone_{false};
  std::atomic<bool> stop_{false};
  std::atomic<bool> caught_up_{false};
  std::atomic<std::uint64_t> events_{0};
  std::mutex mu_;
  std::condition_variable cv_;
  std::optional<FollowerResult> result_;
};

}  // namespace fastmm::bt
