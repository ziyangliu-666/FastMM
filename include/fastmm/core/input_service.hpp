#pragma once
// [[inputs]] as an engine service (core/service.hpp): the latest record of each key of each stream,
// and what a key that goes stale does (core/input.hpp).
//
// Every record the engine takes (Engine::on_input) is stored over its key's last one, with the
// engine's clock at its arrival; ctx.input reads it. A stream with max_age_ms has a deadline per
// key, its last arrival plus max_age_ms. A one-shot timer at the earliest deadline looks at the
// keys (on_timer): one past its deadline is stale. on_stale = "pull" holds PermitHolder::Input at
// Pull over the key's instrument (over the session for a stream without keys), "hold" at Hold,
// "notify" calls on_input with InputRecord::stale. The key's next record releases it. Several
// streams may hold one instrument; the permit is the tightest of theirs.
//
// The look runs at the timer only (no compare before each event): a key goes stale at most
// max_age_ms / 16 (1 ms at least) after its deadline. The timer is journaled like the engine's
// others, so a replay finds the same keys stale at the same event. A key that never had a record is
// not stale: the strategy sees no record (ctx.input returns nullptr).
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/containers/fixed_array.hpp"
#include "fastmm/core/input.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/permit.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/core/timer_wheel.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace fastmm {

class InputService {
 public:
  static constexpr std::uint8_t kTimerCode = 12;  // TimerMsg::engine (Engine::kInputTimer)
  static constexpr Duration kMinGap = milliseconds(1);

  InputService(const InputsConfig& cfg, std::size_t instruments) : instruments_(instruments) {
    Duration gap{std::numeric_limits<std::int64_t>::max()};
    for (std::size_t i = 0; i < cfg.inputs.size() && i < kMaxInputs; ++i) {
      const InputStreamSpec& spec = cfg.inputs[i];
      Stream s;
      s.spec = &spec;
      s.stride = (static_cast<std::uint32_t>(spec.schema.size) + 7U) & ~7U;
      if (s.stride == 0) s.stride = 8;
      s.keys = spec.keyed ? instruments : 1;
      s.words = FixedArray<std::uint64_t>(s.keys * s.stride / 8);
      s.meta = FixedArray<Key>(s.keys);
      if (spec.max_age.ns > 0) {
        gap = std::min(gap, Duration{spec.max_age.ns / 16});
        if (spec.on_stale != InputStale::Notify) {
          if (spec.keyed) {
            keyed_permits_ = true;
          } else {
            session_permits_ = true;
          }
        }
      }
      streams_.push_back(std::move(s));
    }
    gap_ = std::max(gap, kMinGap);
    if (keyed_permits_) {
      pull_ = FixedArray<std::uint32_t>(instruments);
      hold_ = FixedArray<std::uint32_t>(instruments);
    }
  }

  [[nodiscard]] std::size_t streams() const noexcept { return streams_.size(); }
  [[nodiscard]] bool owns(TimerId id) const noexcept { return timer_.valid() && id == timer_; }
  template <class K>
  void on_timer(K& k, TimerId id) noexcept {
    if (!timer_.valid() || id != timer_) return;
    timer_ = TimerId{};
    armed_at_ = Timestamp::max();
    scan(k);
  }

  // The record of `m`'s key is `m` from now on; the key is fresh again. An invalid record when the
  // stream or the key is not one of the table's.
  template <class K>
  InputRecord on_record(K& k, const InputMsg& m) noexcept {
    if (m.stream >= streams_.size()) return {};
    Stream& s = streams_[m.stream];
    const std::size_t i = s.spec->keyed ? m.hdr.instrument.value : 0;
    if (i >= s.keys) return {};
    Key& key = s.meta[i];
    std::byte* dst = slot(s, i);
    const std::size_t n = std::min<std::size_t>(m.size, s.stride);
    std::memcpy(dst, m.data, n);
    if (n < s.stride) std::memset(dst + n, 0, s.stride - n);
    key.at = k.now();
    key.sent = m.hdr.exch_ts;
    key.seq = m.hdr.venue_seq;
    key.size = s.spec->schema.size;
    key.has = true;
    if (FASTMM_UNLIKELY(key.stale)) {
      key.stale = false;
      ++k.stats().inputs_fresh;
      release(k, m.stream, s, i);
    }
    // A deadline before the armed look (a stream with a shorter max_age) moves the look.
    if (s.spec->max_age.ns > 0) {
      const Timestamp due = k.now() + s.spec->max_age;
      if (due < armed_at_) arm(k, due);
    }
    return record(InputId{m.stream}, s.spec->keyed ? m.hdr.instrument : InstrumentId{});
  }

  // The key's last record; invalid when it has none.
  [[nodiscard]] InputRecord record(InputId stream, InstrumentId key) const noexcept {
    if (stream.value >= streams_.size()) return {};
    const Stream& s = streams_[stream.value];
    const std::size_t i = s.spec->keyed ? key.value : 0;
    if (i >= s.keys || !s.meta[i].has) return {};
    const Key& m = s.meta[i];
    InputRecord r;
    r.stream = stream;
    r.key = s.spec->keyed ? key : InstrumentId{};
    r.stale = m.stale;
    r.seq = m.seq;
    r.sent = m.sent;
    r.at = m.at;
    r.data = {slot(s, i), m.size};
    return r;
  }
  [[nodiscard]] const std::byte* data(InputId stream, InstrumentId key) const noexcept {
    if (stream.value >= streams_.size()) return nullptr;
    const Stream& s = streams_[stream.value];
    const std::size_t i = s.spec->keyed ? key.value : 0;
    return i < s.keys && s.meta[i].has ? slot(s, i) : nullptr;
  }
  [[nodiscard]] std::size_t record_size(InputId stream) const noexcept {
    return stream.value < streams_.size() ? streams_[stream.value].spec->schema.size : 0;
  }
  // The engine's clock when the key's last record arrived (Timestamp{} when none has).
  [[nodiscard]] Timestamp arrived(InputId stream, InstrumentId key) const noexcept {
    if (stream.value >= streams_.size()) return {};
    const Stream& s = streams_[stream.value];
    const std::size_t i = s.spec->keyed ? key.value : 0;
    return i < s.keys && s.meta[i].has ? s.meta[i].at : Timestamp{};
  }
  [[nodiscard]] bool stale(InputId stream, InstrumentId key) const noexcept {
    if (stream.value >= streams_.size()) return false;
    const Stream& s = streams_[stream.value];
    const std::size_t i = s.spec->keyed ? key.value : 0;
    return i < s.keys && s.meta[i].stale;
  }
  // Keys of the stream that are stale now.
  [[nodiscard]] std::uint32_t stale_keys(InputId stream) const noexcept {
    return stream.value < streams_.size() ? streams_[stream.value].stale : 0;
  }

 private:
  struct Key {
    Timestamp at{};    // engine clock at its arrival
    Timestamp sent{};  // the producer's
    std::uint64_t seq = 0;
    std::uint16_t size = 0;
    bool has = false;
    bool stale = false;
  };
  struct Stream {
    const InputStreamSpec* spec = nullptr;
    std::uint32_t stride = 8;  // bytes per key, a multiple of 8
    std::size_t keys = 0;
    std::uint32_t stale = 0;  // keys stale now
    FixedArray<std::uint64_t> words;
    FixedArray<Key> meta;
  };

  [[nodiscard]] static std::byte* slot(const Stream& s, std::size_t i) noexcept {
    return reinterpret_cast<std::byte*>(const_cast<std::uint64_t*>(s.words.data())) + i * s.stride;
  }

  template <class K>
  FASTMM_NOINLINE void scan(K& k) noexcept {
    const Timestamp now = k.now();
    Timestamp next = Timestamp::max();
    for (std::size_t si = 0; si < streams_.size(); ++si) {
      Stream& s = streams_[si];
      const Duration age = s.spec->max_age;
      if (age.ns <= 0) continue;
      // Keys of instruments in the table: the table's size, not its capacity.
      const std::size_t n = s.spec->keyed ? std::min(s.keys, k.instruments().size()) : s.keys;
      for (std::size_t i = 0; i < n; ++i) {
        Key& key = s.meta[i];
        if (!key.has || key.stale) continue;
        const Timestamp due = key.at + age;
        if (now < due) {
          next = std::min(next, due);
          continue;
        }
        key.stale = true;
        ++s.stale;
        ++k.stats().inputs_stale;
        hold(k, static_cast<std::uint16_t>(si), s, i);
      }
    }
    if (next != Timestamp::max()) arm(k, next);
  }

  template <class K>
  void arm(K& k, Timestamp due) noexcept {
    if (timer_.valid()) k.cancel_timer(timer_);
    const Timestamp now = k.now();
    const Timestamp at = std::max(due, now + gap_);
    // An invalid id (timer pool full): the next record arms it again.
    timer_ = k.add_timer(Duration{at.ns - now.ns});
    armed_at_ = timer_.valid() ? at : Timestamp::max();
  }

  template <class K>
  void hold(K& k, std::uint16_t si, Stream& s, std::size_t i) noexcept {
    const InputStreamSpec& spec = *s.spec;
    const InstrumentId id =
        spec.keyed ? InstrumentId{static_cast<std::uint32_t>(i)} : InstrumentId{};
    if (spec.on_stale == InputStale::Notify) {
      k.input_stale(record(InputId{si}, id));
      return;
    }
    const std::uint32_t bit = 1U << si;
    if (spec.keyed) {
      (spec.on_stale == InputStale::Pull ? pull_ : hold_)[i] |= bit;
      k.set_permit(PermitHolder::Input, level(pull_[i], hold_[i]), id);
      FASTMM_LOG_DEBUG("input {}: {} stale", std::string_view(spec.name), i);
    } else {
      (spec.on_stale == InputStale::Pull ? session_pull_ : session_hold_) |= bit;
      k.set_session_permit(PermitHolder::Input, level(session_pull_, session_hold_));
      FASTMM_LOG_WARN("input {}: no record for {} ms, the session's quotes {}",
                      std::string_view(spec.name),
                      spec.max_age.millis(),
                      spec.on_stale == InputStale::Pull ? "are pulled" : "hold");
    }
  }
  template <class K>
  void release(K& k, std::uint16_t si, Stream& s, std::size_t i) noexcept {
    const InputStreamSpec& spec = *s.spec;
    --s.stale;
    if (spec.on_stale == InputStale::Notify || spec.max_age.ns <= 0) return;
    const std::uint32_t bit = ~(1U << si);
    if (spec.keyed) {
      pull_[i] &= bit;
      hold_[i] &= bit;
      k.set_permit(PermitHolder::Input,
                   level(pull_[i], hold_[i]),
                   InstrumentId{static_cast<std::uint32_t>(i)});
    } else {
      session_pull_ &= bit;
      session_hold_ &= bit;
      k.set_session_permit(PermitHolder::Input, level(session_pull_, session_hold_));
      FASTMM_LOG_INFO("input {}: records again", std::string_view(spec.name));
    }
  }
  [[nodiscard]] static Permit level(std::uint32_t pull, std::uint32_t hold) noexcept {
    return pull != 0 ? Permit::Pull : hold != 0 ? Permit::Hold : Permit::Quote;
  }

  std::size_t instruments_ = 0;
  std::vector<Stream> streams_;
  Duration gap_ = kMinGap;
  TimerId timer_{};
  Timestamp armed_at_ = Timestamp::max();
  bool keyed_permits_ = false;
  bool session_permits_ = false;
  // Per instrument, a bit per stream whose key holds it at Pull (or at Hold); the session's.
  FixedArray<std::uint32_t> pull_;
  FixedArray<std::uint32_t> hold_;
  std::uint32_t session_pull_ = 0;
  std::uint32_t session_hold_ = 0;
};

}  // namespace fastmm
