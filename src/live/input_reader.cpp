#include "fastmm/live/input_reader.hpp"

#include "fastmm/core/capacity.hpp"
#include "fastmm/core/input_ring.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/thread_utils.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/venues/symbology.hpp"

#include <immintrin.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace fastmm::live {

namespace {

constexpr std::int64_t kLookNs = 1'000'000'000;
constexpr int kSpins = 2000;
constexpr Duration kNap = microseconds(20);

}  // namespace

InputReader::InputReader(const InputsConfig& cfg,
                         std::string engine_name,
                         const venues::SymbolTable& symbols,
                         std::vector<std::string> venue_names,
                         MsgRing& engine,
                         Wake wake)
    : cfg_(cfg),
      engine_name_(std::move(engine_name)),
      symbols_(symbols),
      venue_names_(std::move(venue_names)),
      engine_(engine),
      wake_(std::move(wake)) {}

InputReader::~InputReader() {
  stop();
  for (const Stream& s : streams_) {
    if (s.owns) ::unlink(s.path.c_str());
  }
}

Result<void, std::string> InputReader::open() {
  streams_.clear();
  streams_.reserve(cfg_.inputs.size());
  for (const InputStreamSpec& spec : cfg_.inputs) {
    Stream& s = streams_.emplace_back();
    s.spec = &spec;
    s.pending = FixedArray<Pending>(spec.keyed ? max_instruments() : 1);
    s.waiting.reserve(s.pending.size());
    if (spec.source == "shm") {
      s.path = input_ring_path(engine_name_, spec.name);
      // A writer still attached to an earlier session's file moves to this one (InputWriter).
      ::unlink(s.path.c_str());
      auto r = ShmRing::create(s.path, spec.ring_bytes);
      if (!r) return fail("input " + spec.name + ": " + r.error());
      s.ring.emplace(std::move(*r));
      s.owns = true;
      s.ino = file_inode(s.path);
      FASTMM_LOG_INFO("input {}: ring {} ({} bytes, schema {})",
                      spec.name,
                      s.path,
                      spec.ring_bytes,
                      spec.schema.to_text());
    } else {
      s.path = spec.source.substr(4);
      if (auto r = ShmRing::open(s.path); r) {
        s.ring.emplace(std::move(*r));
        s.ino = file_inode(s.path);
        FASTMM_LOG_INFO("input {}: reads {}", spec.name, s.path);
      } else {
        FASTMM_LOG_WARN("input {}: {} not there yet ({}); looked for every second",
                        spec.name,
                        s.path,
                        r.error());
      }
    }
  }
  looked_ns_ = wall_now().ns;
  return {};
}

void InputReader::start() {
  if (streams_.empty() || thread_.joinable()) return;
  stop_.store(false, std::memory_order_relaxed);
  thread_ = std::thread([this] { run(); });
}

void InputReader::stop() noexcept {
  stop_.store(true, std::memory_order_relaxed);
  if (thread_.joinable()) thread_.join();
}

InputReaderStats InputReader::stats() const noexcept {
  InputReaderStats s;
  s.records = records_.load(std::memory_order_relaxed);
  s.unknown_key = unknown_key_.load(std::memory_order_relaxed);
  s.bad_record = bad_record_.load(std::memory_order_relaxed);
  s.conflated = conflated_.load(std::memory_order_relaxed);
  s.dropped = dropped_.load(std::memory_order_relaxed);
  s.gaps = gaps_.load(std::memory_order_relaxed);
  return s;
}

void InputReader::run() noexcept {
  set_thread_name("fm-input");
  int idle = 0;
  while (!stop_.load(std::memory_order_relaxed)) {
    if (poll()) {
      idle = 0;
      continue;
    }
    if (++idle < kSpins) {
      _mm_pause();
    } else {
      sleep_for(kNap);
    }
  }
}

void InputReader::look_for_rings() noexcept {
  for (Stream& s : streams_) {
    if (s.owns) continue;
    const std::uint64_t ino = file_inode(s.path);
    if (ino == 0 || ino == s.ino) continue;
    if (auto r = ShmRing::open(s.path); r) {
      s.ring.emplace(std::move(*r));
      s.ino = ino;
      s.last_seq = 0;
      FASTMM_LOG_INFO("input {}: reads {}", s.spec->name, s.path);
    }
  }
}

bool InputReader::poll() noexcept {
  const std::int64_t now = wall_now().ns;
  if (now - looked_ns_ >= kLookNs) {
    looked_ns_ = now;
    look_for_rings();
  }
  bool moved = false;
  bool pushed = false;
  for (std::size_t si = 0; si < streams_.size(); ++si) {
    Stream& s = streams_[si];
    if (s.waiting_head < s.waiting.size()) {
      moved = true;
      pushed = flush_pending(s) || pushed;
      // The engine still has no room: newer records of the same keys replace the waiting ones.
      if (s.waiting_head < s.waiting.size() && !s.spec->conflate) continue;
    }
    if (!s.ring) continue;
    ShmRing& ring = *s.ring;
    // A bounded batch per stream per pass, so one busy stream does not hold up the others.
    for (int n = 0; n < 64; ++n) {
      const std::byte* p = ring.try_peek();
      if (p == nullptr) break;
      moved = true;
      pushed = take(si, s, *reinterpret_cast<const InputWire*>(p)) || pushed;
      ring.release();
    }
  }
  if (pushed && wake_) wake_();
  return moved;
}

InstrumentId InputReader::resolve(std::string_view key) const noexcept {
  const std::size_t colon = key.find(':');
  if (colon == std::string_view::npos) {
    // A bare symbol: the one venue that lists it.
    InstrumentId found{};
    for (std::size_t v = 0; v < venue_names_.size(); ++v) {
      const InstrumentId id = symbols_.find(VenueId{static_cast<std::uint8_t>(v)}, key);
      if (!id.valid()) continue;
      if (found.valid()) return {};
      found = id;
    }
    return found;
  }
  const std::string_view venue = key.substr(0, colon);
  for (std::size_t v = 0; v < venue_names_.size(); ++v) {
    if (venue_names_[v] == venue)
      return symbols_.find(VenueId{static_cast<std::uint8_t>(v)}, key.substr(colon + 1));
  }
  return {};
}

bool InputReader::take(std::size_t si, Stream& s, const InputWire& w) noexcept {
  const InputStreamSpec& spec = *s.spec;
  if (w.type != InputWire::kType || w.version != InputWire::kVersion) {
    bad_record_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  if (s.last_seq != 0 && w.seq > s.last_seq + 1)
    gaps_.fetch_add(w.seq - s.last_seq - 1, std::memory_order_relaxed);
  s.last_seq = w.seq;
  if (w.size != spec.schema.size || w.len < InputWire::length_for(w.size)) {
    bad_record_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  InstrumentId id{};
  if (spec.keyed) {
    id = resolve(w.key_view());
    if (!id.valid() || id.value >= s.pending.size()) {
      unknown_key_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
  }
  const std::size_t slot = spec.keyed ? id.value : 0;
  // A key that waits already: this record replaces it, behind the others.
  Pending& p = s.pending[slot];
  InputMsg& m = p.msg;
  init_header(m, EventType::Input, id, VenueId{}, InputMsg::length_for(w.size));
  m.hdr.exch_ts = Timestamp{w.sent_ns};
  m.hdr.recv_ts = wall_now();
  m.hdr.t0_cycles = rdtsc();
  m.hdr.venue_seq = w.seq;
  m.stream = static_cast<std::uint16_t>(si);
  m.size = w.size;
  m.pad_ = 0;
  std::memcpy(m.data, w.data, w.size);
  std::memset(m.data + w.size, 0, m.hdr.len - offsetof(InputMsg, data) - w.size);
  if (p.queued) {
    conflated_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  if (s.waiting_head == s.waiting.size() && engine_.try_push(&m, m.hdr.len)) {
    records_.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  if (!spec.conflate) {
    dropped_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  p.queued = true;
  if (s.waiting_head == s.waiting.size()) {
    s.waiting.clear();
    s.waiting_head = 0;
  }
  s.waiting.push_back(static_cast<std::uint32_t>(slot));
  return false;
}

bool InputReader::flush_pending(Stream& s) noexcept {
  bool pushed = false;
  while (s.waiting_head < s.waiting.size()) {
    Pending& p = s.pending[s.waiting[s.waiting_head]];
    if (!engine_.try_push(&p.msg, p.msg.hdr.len)) break;
    p.queued = false;
    ++s.waiting_head;
    records_.fetch_add(1, std::memory_order_relaxed);
    pushed = true;
  }
  if (s.waiting_head == s.waiting.size()) {
    s.waiting.clear();
    s.waiting_head = 0;
  }
  return pushed;
}

}  // namespace fastmm::live
