#pragma once
// fm-input: the thread that reads a live session's [[inputs]] rings (core/input.hpp) and hands
// their records to the engine.
//
// For each stream it makes the ring (source = "shm": /dev/shm/fastmm-<engine>.in.<name>, an earlier
// session's file removed first) or opens one another process makes (source = "shm:<path>", looked
// for again every second while it is missing or after it was made again). Each record's key,
// "venue:symbol", becomes the instrument through the session's symbol table, so an instrument
// listed while the session runs is found as soon as the engine has published it; a record whose
// key names none, or whose size is not the schema's, is dropped and counted. The record goes onto
// the engine's input ring as an InputMsg stamped with this thread's clock. When that ring is full,
// a stream with conflate keeps the newest record of each key until there is room (oldest key
// first); one without drops it. Gaps in a producer's sequence numbers are counted.
//
// Between records the thread spins a little and then sleeps 20 us at a time; the engine is woken
// after each batch.
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/input.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/msg_ring.hpp"
#include "fastmm/core/result.hpp"
#include "fastmm/core/shm_ring.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fastmm::venues {
class SymbolTable;
}

namespace fastmm::live {

struct InputReaderStats {
  std::uint64_t records = 0;      // handed to the engine
  std::uint64_t unknown_key = 0;  // a key that names no instrument
  std::uint64_t bad_record = 0;   // not a record of the stream's schema
  std::uint64_t conflated = 0;  // replaced by a newer record of the key before the engine had room
  std::uint64_t dropped = 0;    // the engine's ring was full (no conflate)
  std::uint64_t gaps = 0;       // records the producers' sequence numbers show were lost
};

class InputReader {
 public:
  using Wake = std::function<void()>;
  // `venue_names` by venue id. `engine` is the engine's input ring (this thread its only producer),
  // `wake` wakes the engine.
  InputReader(const InputsConfig& cfg,
              std::string engine_name,
              const venues::SymbolTable& symbols,
              std::vector<std::string> venue_names,
              MsgRing& engine,
              Wake wake);
  InputReader(const InputReader&) = delete;
  InputReader& operator=(const InputReader&) = delete;
  ~InputReader();

  // Makes the rings of the streams with source = "shm" and opens the others that exist already.
  // The error names the stream.
  [[nodiscard]] Result<void, std::string> open();
  void start();
  void stop() noexcept;

  // One pass over the rings (the thread's loop; tests drive it directly). True when it moved
  // anything.
  bool poll() noexcept;

  [[nodiscard]] InputReaderStats stats() const noexcept;
  [[nodiscard]] const std::string& path(std::size_t stream) const noexcept {
    return streams_[stream].path;
  }

 private:
  struct Pending {
    bool queued = false;
    InputMsg msg;
  };
  struct Stream {
    const InputStreamSpec* spec = nullptr;
    std::string path;
    bool owns = false;  // made by this session
    std::optional<ShmRing> ring;
    std::uint64_t ino = 0;
    std::uint32_t last_seq = 0;
    // conflate: the newest record of each key the engine had no room for, and the keys in the
    // order they first waited.
    FixedArray<Pending> pending;
    std::vector<std::uint32_t> waiting;
    std::size_t waiting_head = 0;
  };

  void run() noexcept;
  void look_for_rings() noexcept;
  bool take(std::size_t si, Stream& s, const InputWire& w) noexcept;
  bool flush_pending(Stream& s) noexcept;
  // The instrument of "venue:symbol"; invalid when none.
  [[nodiscard]] InstrumentId resolve(std::string_view key) const noexcept;

  const InputsConfig& cfg_;
  std::string engine_name_;
  const venues::SymbolTable& symbols_;
  std::vector<std::string> venue_names_;
  MsgRing& engine_;
  Wake wake_;
  std::vector<Stream> streams_;
  std::int64_t looked_ns_ = 0;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  // Written by the thread, read by stats().
  std::atomic<std::uint64_t> records_{0};
  std::atomic<std::uint64_t> unknown_key_{0};
  std::atomic<std::uint64_t> bad_record_{0};
  std::atomic<std::uint64_t> conflated_{0};
  std::atomic<std::uint64_t> dropped_{0};
  std::atomic<std::uint64_t> gaps_{0};
};

}  // namespace fastmm::live
