#pragma once
// State that survives a process restart: the session epoch (client order ids) and the latched risk
// state (kill switch and cumulative PnL). Both are text files next to the journal, written through
// a temporary file + fsync + rename, so a crash leaves the old file or the new one, never a
// truncated one. Both stores fail closed: a session that cannot read or bump them must not trade.
#include "fastmm/core/enums.hpp"
#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/result.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace fastmm {

// Writes `contents` to `path` atomically: <path>.tmp, fsync, rename, fsync of the directory.
[[nodiscard]] Result<void, std::string> write_file_atomic(const std::string& path,
                                                          std::string_view contents);

// The strategy state file ([strategy] state_file, written by write_file_atomic): its bytes, true
// when it exists, false when there is no such file (a first start); an error when it cannot be
// read. The bytes are the strategy's own: whether they are its is for restore() to say.
[[nodiscard]] Result<bool, std::string> load_strategy_state(const std::string& path,
                                                            std::string& out);

// The [strategy] state_file as the engine's state() bytes go into it: a 16-byte head ("FMSTATE1",
// the strategy's state_version as a little-endian u32, 4 zero bytes), then the bytes. A file
// without the head, from before it was written, is read whole as version 0.
[[nodiscard]] Result<void, std::string> write_strategy_state(const std::string& path,
                                                             std::string_view bytes,
                                                             std::uint32_t version);
[[nodiscard]] Result<bool, std::string> read_strategy_state(const std::string& path,
                                                            std::string& out,
                                                            std::uint32_t& version);

// The 16-bit session epoch is the high half of every ClientOrderId, so two sessions that share one
// would let a venue's late message from the earlier session match an order of the later one.
class SessionEpochStore {
 public:
  // Reads the durable counter, increments it, writes it back and returns the epoch to use
  // (1..65535, never 0). Fails when the file cannot be read or written; the caller must not trade.
  // Beyond 65535 sessions the epoch cycles and `wrapped` is set: ids of sessions that long ago
  // can repeat.
  [[nodiscard]] static Result<std::uint16_t, std::string> next_epoch(const std::string& path,
                                                                     bool* wrapped = nullptr);
};

// Cumulative risk state across sessions. `realized` and `fees` are the sum over every session since
// the file was last cleared, so [risk] max_loss is a budget for the deployment rather than per
// process. Unrealized PnL is not carried; it is remeasured from the venue's position after the
// restart.
struct KillState {
  bool latched = false;  // a max-loss trip is latched: refuse to start until an operator clears it
  KillReason reason = KillReason::None;
  Notional realized{};
  Notional fees{};
  std::uint64_t sessions = 0;
  std::int64_t updated_ns = 0;  // wall clock of the last write
  // [risk] max_loss_period = "utc_day": the 00:00 UTC (wall ns) `realized` and `fees` count from;
  // 0 for "total".
  std::int64_t period_start_ns = 0;

  // The carry [risk] max_loss is measured against, on top of the running session's PnL.
  [[nodiscard]] Notional carry() const noexcept { return realized - fees; }
};

// 00:00 UTC of the day `wall_ns` falls in.
[[nodiscard]] constexpr std::int64_t utc_day_start(std::int64_t wall_ns) noexcept {
  constexpr std::int64_t kDay = 86'400'000'000'000;
  return wall_ns - ((wall_ns % kDay) + kDay) % kDay;
}

// Starts the loss budget's period that holds `wall_ns` when the state counts an earlier one:
// `realized` and `fees` go back to zero, the latch stays. False: already that period.
inline bool start_loss_period(KillState& s, std::int64_t period_start_ns) noexcept {
  if (s.period_start_ns == period_start_ns) return false;
  s.realized = Notional{};
  s.fees = Notional{};
  s.period_start_ns = period_start_ns;
  return true;
}

class KillStateStore {
 public:
  // "<journal_dir>/<engine name>.kill".
  [[nodiscard]] static std::string default_path(std::string_view journal_dir,
                                                std::string_view engine_name);
  // A missing file is a cleared state; a file that cannot be read or parsed is an error.
  [[nodiscard]] static Result<KillState, std::string> load(const std::string& path);
  [[nodiscard]] static Result<void, std::string> store(const std::string& path, const KillState& s);
  // Removes the file (an operator clearing a latched trip and the loss budget with it).
  [[nodiscard]] static Result<void, std::string> clear(const std::string& path);
};

// Keeps a running process's kill file current: update() is called on every status turn and writes
// only what changed. A write that failed is tried again on the next call, so a trip that latched
// while the disk was full is on it once there is room; the first failure and the recovery are
// logged, with `who` in front ("fastmm-live: ").
class KillStateWriter {
 public:
  KillStateWriter(std::string path, std::string who)
      : path_(std::move(path)), who_(std::move(who)) {}

  void update(KillState s);
  // The file was removed: the next update() writes whatever it is given.
  void forget() noexcept { on_disk_ = false; }
  // The state of the last update().
  [[nodiscard]] const KillState& last() const noexcept { return last_; }

 private:
  std::string path_;
  std::string who_;
  KillState last_;
  bool on_disk_ = false;  // the file holds last_
  bool failing_ = false;
};

}  // namespace fastmm
