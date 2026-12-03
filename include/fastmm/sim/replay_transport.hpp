#pragma once
// ReplayTransport: TransportLike that records nothing but a SHA-256 of the normalized
// outbound stream and, optionally, verifies each message against the Out* records of the
// original journal (5.11). A replay passes when count and hash match and no mismatch index
// was recorded.
//
// Outbound copies the original transport did not accept (kDropped, format v2) are refused again
// at the same position, so the engine sees the same failure (and trips the same kill switch).
// Indices count send attempts, dropped ones included; the hash and count() cover accepted
// messages only, like the journal's recorded hash.
#include "fastmm/core/journal.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/transport.hpp"
#include "fastmm/sim/outbound_hash.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <span>
#include <string>
#include <vector>

namespace fastmm::sim {

class ReplayTransport {
 public:
  using Bytes = std::vector<std::byte>;

  ReplayTransport() = default;

  // Verification target: normalized outbound messages in journal order (dropped ones included).
  void set_expected(std::vector<Bytes> expected) { expected_ = std::move(expected); }
  // Attempt indices the original transport refused (from load_dropped()).
  void set_dropped(std::vector<std::uint64_t> dropped) { dropped_ = std::move(dropped); }
  // A journal read as it is written (backtest/journal_follower.hpp): its outbound records one at a
  // time, as the reader comes to them. Each is compared with the send of the same index, whichever
  // of the two comes first, and forgotten once compared; a dropped one makes the send of its index
  // refused when it is known before that send.
  void expect(const EventHeader& h) {
    streaming_ = true;
    const std::uint64_t i = expected_total_++;
    const bool dropped = (h.flags & EventHeader::kDropped) != 0;
    if (dropped) dropped_.push_back(i);
    Bytes b(h.len);
    OutboundHasher::normalized_copy(h, b.data());
    if (ahead_.empty()) {
      expected_.push_back(std::move(b));
      return;
    }
    // The engine sent it before the record came: compare now.
    if (first_mismatch_ < 0 && (ahead_.front() != b || dropped)) {
      first_mismatch_ = static_cast<std::int64_t>(i);
      mismatch_actual_ = ahead_.front();
    }
    ahead_.pop_front();
    ++expected_base_;
  }
  // The outbound records expect() has had.
  [[nodiscard]] std::uint64_t expected_total() const noexcept { return expected_total_; }
  void set_supports_replace(bool v) noexcept {
    for (bool& r : replace_) r = v;
  }
  void set_supports_replace(VenueId v, bool on) noexcept {
    if (v.value < kMaxVenues) replace_[v.value] = on;
  }
  // The recorded venues' public feed shows our orders (a live session): the engine follows its
  // own quantity in it as the live engine did.
  void set_own_in_feed(bool on) noexcept { own_in_feed_ = on; }
  static std::vector<Bytes> load_outbound(JournalReader& reader) {
    std::vector<Bytes> out;
    reader.for_each([&](const EventHeader* h) {
      if ((h->flags & EventHeader::kOutbound) == 0) return;
      Bytes b(h->len);
      OutboundHasher::normalized_copy(*h, b.data());
      out.push_back(std::move(b));
    });
    return out;
  }
  static std::vector<std::uint64_t> load_dropped(JournalReader& reader) {
    std::vector<std::uint64_t> out;
    std::uint64_t i = 0;
    reader.for_each([&](const EventHeader* h) {
      if ((h->flags & EventHeader::kOutbound) == 0) return;
      if ((h->flags & EventHeader::kDropped) != 0) out.push_back(i);
      ++i;
    });
    return out;
  }

  // ---- TransportLike ------------------------------------------------------------------------
  [[nodiscard]] bool send(const EventHeader& m) noexcept {
    const EventHeader* one[1] = {&m};
    return send(std::span<const EventHeader* const>(one, 1)) == 1;
  }
  // Like LiveTransport: the accepted messages are a prefix of the batch.
  [[nodiscard]] std::size_t send(std::span<const EventHeader* const> batch) noexcept {
    std::size_t accepted = 0;
    bool refusing = false;
    for (const EventHeader* m : batch) {
      const std::uint64_t i = attempts_++;
      verify(i, *m);
      if (!refusing && next_drop_ < dropped_.size() && dropped_[next_drop_] == i) refusing = true;
      while (next_drop_ < dropped_.size() && dropped_[next_drop_] <= i) ++next_drop_;
      if (refusing) continue;
      hasher_.add(*m);
      ++accepted;
    }
    return accepted;
  }
  [[nodiscard]] bool supports_replace(VenueId v) const noexcept {
    return v.value < kMaxVenues && replace_[v.value];
  }
  [[nodiscard]] bool own_in_feed(VenueId v) const noexcept {
    return own_in_feed_ && v.value < kMaxVenues;
  }

  // ---- results ------------------------------------------------------------------------------
  [[nodiscard]] std::string hash_hex() const { return hasher_.hex(); }
  [[nodiscard]] std::uint64_t count() const noexcept { return hasher_.count(); }
  [[nodiscard]] std::uint64_t attempts() const noexcept { return attempts_; }
  [[nodiscard]] std::int64_t first_mismatch() const noexcept { return first_mismatch_; }
  // The replayed message at first_mismatch() (normalized); empty when none differed.
  [[nodiscard]] const Bytes& mismatch_actual() const noexcept { return mismatch_actual_; }
  [[nodiscard]] const std::vector<Bytes>& expected() const noexcept { return expected_; }
  [[nodiscard]] std::size_t expected_count() const noexcept { return expected_.size(); }
  [[nodiscard]] bool verified_ok() const noexcept {
    return first_mismatch_ < 0 && (expected_.empty() || attempts_ == expected_.size());
  }

 private:
  void verify(std::uint64_t i, const EventHeader& m) {
    if ((expected_.empty() && !streaming_) || first_mismatch_ >= 0) return;
    alignas(64) std::byte buf[OutboundHasher::kMaxOutBytes];
    const std::uint32_t len = OutboundHasher::normalized_copy(m, buf);
    if (streaming_) {
      verify_streaming(i, buf, len);
      return;
    }
    if (i >= expected_.size() || expected_[i].size() != len ||
        std::memcmp(expected_[i].data(), buf, len) != 0) {
      first_mismatch_ = static_cast<std::int64_t>(i);
      mismatch_actual_.assign(buf, buf + len);
    }
  }
  void verify_streaming(std::uint64_t i, const std::byte* buf, std::uint32_t len) {
    const std::uint64_t k = i - expected_base_;
    if (k >= expected_.size()) {
      // Its record has not been read yet: expect() compares it. Every record before it has been
      // compared (the sends come in order).
      expected_base_ += expected_.size();
      expected_.clear();
      if (ahead_.size() >= kStreamAhead) {
        first_mismatch_ = static_cast<std::int64_t>(i);
        mismatch_actual_.assign(buf, buf + len);
        return;
      }
      ahead_.emplace_back(buf, buf + len);
      return;
    }
    if (expected_[k].size() != len || std::memcmp(expected_[k].data(), buf, len) != 0) {
      first_mismatch_ = static_cast<std::int64_t>(i);
      mismatch_actual_.assign(buf, buf + len);
      return;
    }
    if (k + 1 >= kStreamKeep) {
      expected_.erase(expected_.begin(), expected_.begin() + static_cast<std::ptrdiff_t>(k + 1));
      expected_base_ += k + 1;
    }
  }
  // Compared records kept before they are forgotten in a batch; sends ahead of their records
  // before the follow is taken to have diverged.
  static constexpr std::uint64_t kStreamKeep = 1024;
  static constexpr std::size_t kStreamAhead = 65536;

  OutboundHasher hasher_;
  std::vector<Bytes> expected_;
  std::uint64_t expected_base_ = 0;   // streaming: the attempt index of expected_[0] (or ahead_[0])
  std::deque<Bytes> ahead_;           // streaming: sends whose records have not come yet
  std::uint64_t expected_total_ = 0;  // expect()
  bool streaming_ = false;
  std::vector<std::uint64_t> dropped_;
  std::size_t next_drop_ = 0;
  std::uint64_t attempts_ = 0;
  std::int64_t first_mismatch_ = -1;
  Bytes mismatch_actual_;
  bool replace_[kMaxVenues] = {};
  bool own_in_feed_ = false;
};

static_assert(TransportLike<ReplayTransport>);

}  // namespace fastmm::sim
