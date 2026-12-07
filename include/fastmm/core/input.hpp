#pragma once
// Input and output streams ([[inputs]], [[outputs]]): values computed outside the engine thread (a
// model in another process, a pricing service, another engine) come in as records of a named
// stream, and the strategy sends records of its own out.
//
// A stream's records have one layout, its schema: "fair:px, half:px, conf:u32" names each field and
// its type, and the fields sit in that order with their natural alignment, as a C struct of those
// members does (struct Theo { Price fair; Price half; std::uint32_t conf; } reads one). A record is
// at most kMaxInputBytes.
//
// An input record is an event (EventType::Input, InputMsg): the engine journals it, keeps the
// latest record of each key (an instrument, or the stream's one key) and calls on_input; a replay
// reads it back from the journal at the same point. Live, a producer writes InputWire records into
// the stream's shared ring (io/input_writer.hpp, fastmm.InputWriter), and the session's reader
// thread (live/input_reader.hpp) turns the key, "venue:symbol", into the instrument and hands the
// record to the engine. A key the engine has not heard from for max_age_ms is stale: the engine
// pulls or holds its quotes, or tells the strategy (core/input_service.hpp).
//
// An output record (ctx.emit) goes onto the output's ring as an InputWire, so another engine can
// take the ring as an input, and into the journal as an EventType::Output record.
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/result.hpp"
#include "fastmm/core/strong_id.hpp"
#include "fastmm/core/time.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace fastmm {

// An [[inputs]] or [[outputs]] table, by its position in the configuration.
using InputId = StrongId<struct InputTag, std::uint16_t>;
using OutputId = StrongId<struct OutputTag, std::uint16_t>;

inline constexpr std::size_t kMaxInputs = 32;
inline constexpr std::size_t kMaxOutputs = 32;
// One record's bytes: InputMsg and InputWire are 512 bytes each with them.
inline constexpr std::size_t kMaxInputBytes = 440;
// A record's key on a ring: "venue:symbol", NUL-padded; empty for a stream without keys.
inline constexpr std::size_t kInputKeyLen = 40;
// The default size of a stream's ring.
inline constexpr std::size_t kInputRingBytes = std::size_t{1} << 20;

// A field's type: px, qty, ratio and notional are int64 fixed point (1e-8, docs/reference/
// fixed-point.md), dur int64 nanoseconds.
enum class InputFieldType : std::uint8_t {
  kPx,
  kQty,
  kRatio,
  kNotional,
  kI64,
  kU64,
  kF64,
  kDur,
  kI32,
  kU32,
  kBool,
};

[[nodiscard]] constexpr std::string_view to_string(InputFieldType t) noexcept {
  switch (t) {
    case InputFieldType::kPx:
      return "px";
    case InputFieldType::kQty:
      return "qty";
    case InputFieldType::kRatio:
      return "ratio";
    case InputFieldType::kNotional:
      return "notional";
    case InputFieldType::kI64:
      return "i64";
    case InputFieldType::kU64:
      return "u64";
    case InputFieldType::kF64:
      return "f64";
    case InputFieldType::kDur:
      return "dur";
    case InputFieldType::kI32:
      return "i32";
    case InputFieldType::kU32:
      return "u32";
    case InputFieldType::kBool:
      return "bool";
  }
  return "?";
}
[[nodiscard]] constexpr std::size_t size_of(InputFieldType t) noexcept {
  switch (t) {
    case InputFieldType::kI32:
    case InputFieldType::kU32:
      return 4;
    case InputFieldType::kBool:
      return 1;
    default:
      return 8;
  }
}
// Fixed point at 1e-8: a float written to the field is scaled.
[[nodiscard]] constexpr bool is_fixed(InputFieldType t) noexcept {
  return t == InputFieldType::kPx || t == InputFieldType::kQty || t == InputFieldType::kRatio ||
         t == InputFieldType::kNotional;
}

struct InputField {
  std::string name;
  InputFieldType type = InputFieldType::kI64;
  std::uint16_t offset = 0;
};

struct InputSchema {
  std::string text;  // as written; to_text() is the canonical form
  std::vector<InputField> fields;
  std::uint16_t size = 0;  // a record's bytes: the fields with their padding, as sizeof a struct
  [[nodiscard]] const InputField* find(std::string_view name) const noexcept {
    for (const InputField& f : fields) {
      if (f.name == name) return &f;
    }
    return nullptr;
  }
  // "name:type, name:type".
  [[nodiscard]] std::string to_text() const;
};

// "fair:px, half:px, conf:u32": names of letters, digits and '_', at most 64 fields, at most
// kMaxInputBytes in all. The error says what is wrong.
[[nodiscard]] Result<InputSchema, std::string> parse_input_schema(std::string_view text);

// What a stale key does (on_stale).
enum class InputStale : std::uint8_t {
  Pull = 0,    // PermitHolder::Input holds Pull over the key's instrument (the session: no key)
  Hold = 1,    // ... Hold: what rests stays, nothing new
  Notify = 2,  // on_input with InputRecord::stale, nothing else
};
[[nodiscard]] constexpr std::string_view to_string(InputStale s) noexcept {
  return s == InputStale::Pull ? "pull" : s == InputStale::Hold ? "hold" : "notify";
}

struct InputStreamSpec {
  std::string name;
  InputSchema schema;
  bool keyed = true;     // key = "instrument"; else one key for the stream
  bool conflate = true;  // live: a full engine ring keeps the newest record of each key
  Duration max_age{};    // 0: never stale
  InputStale on_stale = InputStale::Pull;
  // sink = "loading:<factor>": each record's first field (a ratio) is the key's loading on the
  // factor (core/exposure.hpp), set before on_input. Empty: none.
  std::string loading_factor;
  // Live: "shm" (the session makes the ring, ring_path()), or "shm:<path>" (it opens a ring another
  // process made, such as another engine's output). A replay or a backtest does not read it.
  std::string source = "shm";
  std::size_t ring_bytes = kInputRingBytes;
};

struct OutputStreamSpec {
  std::string name;
  InputSchema schema;
  bool keyed = true;
  std::size_t ring_bytes = kInputRingBytes;
};

struct InputWire;

// Where an output's records go (live: its ring). Engine thread only; false when it took nothing.
struct OutputSink {
  void* ctx = nullptr;
  bool (*push)(void* ctx, const InputWire& w) noexcept = nullptr;
  [[nodiscard]] bool valid() const noexcept { return push != nullptr; }
};

struct InputsConfig {
  std::vector<InputStreamSpec> inputs;    // kMaxInputs at most
  std::vector<OutputStreamSpec> outputs;  // kMaxOutputs at most
  // By output index, set by the live session; an output without one is journaled only.
  std::vector<OutputSink> sinks;
  [[nodiscard]] bool any() const noexcept { return !inputs.empty() || !outputs.empty(); }
};

// The rings' paths a session makes: /dev/shm/fastmm-<engine>.in.<stream> and .out.<stream>.
[[nodiscard]] std::string input_ring_path(std::string_view engine, std::string_view stream);
[[nodiscard]] std::string output_ring_path(std::string_view engine, std::string_view stream);

// A record on a ring, from a producer to a session's reader or from an output to its consumer. Its
// first bytes are the ring's prefix (RingMsgPrefix: len, then type).
struct InputWire {
  static constexpr std::uint8_t kType = 35;  // EventType::Input
  static constexpr std::uint8_t kVersion = 1;
  std::uint32_t len;       // bytes on the ring, a multiple of 64
  std::uint8_t type;       // kType
  std::uint8_t version;    // kVersion
  std::uint16_t size;      // data bytes
  std::uint32_t seq;       // the producer's, from 1; a gap is counted
  std::uint32_t pad0_;     //
  std::int64_t sent_ns;    // the producer's clock when it wrote it (UTC ns; 0: none)
  char key[kInputKeyLen];  // "venue:symbol"
  std::byte data[kMaxInputBytes];
  std::byte pad1_[8];

  [[nodiscard]] static constexpr std::uint32_t length_for(std::size_t data_bytes) noexcept {
    return static_cast<std::uint32_t>((64 + data_bytes + 63) & ~std::size_t{63});
  }
  [[nodiscard]] std::string_view key_view() const noexcept {
    std::size_t n = 0;
    while (n < kInputKeyLen && key[n] != '\0') ++n;
    return {key, n};
  }
  // False when the key is longer than kInputKeyLen.
  bool set_key(std::string_view k) noexcept {
    if (k.size() > kInputKeyLen) return false;
    std::memset(key, 0, kInputKeyLen);
    if (!k.empty()) std::memcpy(key, k.data(), k.size());
    return true;
  }
  // Fills the header for `n` data bytes (at most kMaxInputBytes); the caller writes `data`.
  void begin(std::size_t n, std::uint32_t sequence, std::int64_t sent) noexcept {
    len = length_for(n);
    type = kType;
    version = kVersion;
    size = static_cast<std::uint16_t>(n);
    seq = sequence;
    pad0_ = 0;
    sent_ns = sent;
  }
};
static_assert(sizeof(InputWire) == 512 && offsetof(InputWire, data) == 64 &&
              std::is_trivially_copyable_v<InputWire>);
static_assert(offsetof(InputWire, len) == 0 && offsetof(InputWire, type) == 4);

// One record as the strategy sees it (on_input, ctx.input_record): valid until the next record of
// the same key. `stale`: the key went stale (on_stale = "notify"), `data` is its last record.
struct InputRecord {
  InputId stream;
  InstrumentId key;  // invalid for a stream without keys
  bool stale = false;
  std::uint64_t seq = 0;  // the producer's
  Timestamp sent{};       // the producer's clock when it wrote the record (0: none)
  Timestamp at{};         // the engine's clock when the record arrived
  std::span<const std::byte> data;

  [[nodiscard]] bool valid() const noexcept { return !data.empty(); }
  // The record as T (a struct of the schema's fields), nullptr when it is shorter than T.
  template <class T>
  [[nodiscard]] const T* as() const noexcept {
    static_assert(std::is_trivially_copyable_v<T> && alignof(T) <= 8);
    return sizeof(T) <= data.size() ? reinterpret_cast<const T*>(data.data()) : nullptr;
  }
};

}  // namespace fastmm
