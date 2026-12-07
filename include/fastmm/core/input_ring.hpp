#pragma once
// The two ends of a stream's ring outside the engine (core/input.hpp): a producer that writes an
// [[inputs]] stream's records, and a reader that takes an [[outputs]] stream's.
//
//   auto w = fastmm::InputWriter::open(fastmm::input_ring_path("mm", "theo"));
//   struct Theo { fastmm::Price fair; fastmm::Price half; std::uint32_t conf; };
//   w->write("binance:BTCUSDT", Theo{...});
//
//   auto r = fastmm::OutputReader::open(fastmm::output_ring_path("mm", "fair"));
//   while (const fastmm::InputWire* rec = r->read()) use(rec->key_view(), rec->data, rec->size);
//
// A ring has one producer: InputWriter takes an exclusive lock on the file, so a second writer is
// refused. The session makes its rings when it starts, removing the ones an earlier session left;
// a writer that was attached to those finds the new file within a second (each write looks at most
// once a second) and writes there from then on. A record the ring has no room for is dropped and
// counted. The Python package wraps both (fastmm.InputWriter, fastmm.OutputReader).
#include "fastmm/core/input.hpp"
#include "fastmm/core/result.hpp"
#include "fastmm/core/shm_ring.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace fastmm {

class InputWriter {
 public:
  // The ring a session made at `path` (input_ring_path). Fails when there is none yet, it is not a
  // ring, or another writer holds it.
  [[nodiscard]] static Result<InputWriter, std::string> open(const std::string& path);
  // A new ring of `ring_bytes` (a power of two) at `path`, for a stream whose session reads it
  // with source = "shm:<path>". A ring already there is replaced unless a writer holds it.
  [[nodiscard]] static Result<InputWriter, std::string> create(const std::string& path,
                                                               std::size_t ring_bytes);

  InputWriter(InputWriter&& o) noexcept;
  InputWriter& operator=(InputWriter&& o) noexcept;
  InputWriter(const InputWriter&) = delete;
  InputWriter& operator=(const InputWriter&) = delete;
  ~InputWriter();

  // One record for `key` ("venue:symbol"; empty for a stream without keys), stamped with
  // `sent_ns` (UTC ns; the default is now). False when the key or the record is too long, or the
  // ring is full (counted in dropped()).
  bool write(std::string_view key, std::span<const std::byte> record, std::int64_t sent_ns = -1);
  template <class T>
  bool write(std::string_view key, const T& record, std::int64_t sent_ns = -1) {
    static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= kMaxInputBytes);
    return write(
        key, std::span<const std::byte>(std::as_bytes(std::span<const T, 1>(&record, 1))), sent_ns);
  }

  [[nodiscard]] const std::string& path() const noexcept { return path_; }
  [[nodiscard]] std::uint32_t written() const noexcept { return seq_; }
  [[nodiscard]] std::uint64_t dropped() const noexcept { return dropped_; }
  [[nodiscard]] std::uint64_t reopened() const noexcept { return reopened_; }

 private:
  InputWriter() = default;
  // The session made the ring again: write to the new one.
  void follow() noexcept;
  void close() noexcept;

  std::string path_;
  std::optional<ShmRing> ring_;
  int lock_fd_ = -1;
  std::uint64_t ino_ = 0;
  std::int64_t checked_ns_ = 0;
  std::uint32_t seq_ = 0;
  std::uint64_t dropped_ = 0;
  std::uint64_t reopened_ = 0;
};

class OutputReader {
 public:
  // The ring of an output a session made at `path` (output_ring_path).
  [[nodiscard]] static Result<OutputReader, std::string> open(const std::string& path);

  // The next record, nullptr when there is none; valid until the next read. A ring the session made
  // again (a restart) is followed within a second.
  [[nodiscard]] const InputWire* read() noexcept;

  [[nodiscard]] const std::string& path() const noexcept { return path_; }
  // Records the sequence numbers show were lost (a full ring, records written before the open).
  [[nodiscard]] std::uint64_t gaps() const noexcept { return gaps_; }

 private:
  OutputReader() = default;
  std::string path_;
  std::optional<ShmRing> ring_;
  std::uint64_t ino_ = 0;
  std::int64_t checked_ns_ = 0;
  std::uint32_t last_seq_ = 0;
  std::uint64_t gaps_ = 0;
  InputWire rec_{};
};

// The inode of `path`, 0 when there is no such file.
[[nodiscard]] std::uint64_t file_inode(const std::string& path) noexcept;

}  // namespace fastmm
