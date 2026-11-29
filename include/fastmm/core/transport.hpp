#pragma once
// The two seams that make the same Engine template run live, in the simulator and in
// replay (5.11):
//
//   FeedLike       - where consumed events come from   (RingFeed / InlineFeed / JournalFeed)
//   TransportLike  - where outbound messages go        (LiveTransport / SimTransport / Replay)
//
// A transport may also answer own_in_feed(VenueId): whether that venue's public market data shows
// our own resting orders (a live venue does, the simulator's historical feed does not). Without
// the member the engine takes it as false.
//
// ClockLike lives in time.hpp. All three are concepts; no virtual calls in the loop.
#include "fastmm/core/config_macros.hpp"
#include "fastmm/core/messages.hpp"
#include "fastmm/core/msg_ring.hpp"
#include "fastmm/core/order_budget.hpp"
#include "fastmm/core/seqlock.hpp"
#include "fastmm/core/shm_ring.hpp"
#include "fastmm/core/thread_utils.hpp"
#include "fastmm/core/time.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace fastmm {

inline constexpr std::size_t kMaxVenues = 8;
inline constexpr std::size_t kMaxFeedRings = 16;
inline constexpr std::uint32_t kFeedBudgetPerRing = 64;  // anti-starvation (5.1), the default

template <class F>
concept FeedLike = requires(F& f) {
  { f.next() } noexcept -> std::same_as<const EventHeader*>;  // nullptr when nothing is ready
  { f.release() } noexcept;                                   // done with the last next()
};

template <class T>
concept TransportLike =
    requires(T& t, const EventHeader& m, std::span<const EventHeader* const> batch, VenueId v) {
      { t.send(m) } noexcept -> std::same_as<bool>;  // one Out*Msg; false == queue full
      // Accepts a prefix of the batch and returns its length (the rest was not sent).
      { t.send(batch) } noexcept -> std::same_as<std::size_t>;
      { t.supports_replace(v) } noexcept -> std::same_as<bool>;
    };

// A ring the engine reads or writes: in-process (MsgRing) or shared with a gateway process
// (ShmRing). One of the two pointers is set; the branch is taken the same way every time.
struct RingRef {
  MsgRing* local = nullptr;
  ShmRing* shared = nullptr;
  [[nodiscard]] bool valid() const noexcept { return local != nullptr || shared != nullptr; }
  [[nodiscard]] FASTMM_FORCE_INLINE const std::byte* try_peek() noexcept {
    return FASTMM_LIKELY(local != nullptr) ? local->try_peek() : shared->try_peek();
  }
  FASTMM_FORCE_INLINE void release() noexcept {
    if (FASTMM_LIKELY(local != nullptr)) {
      local->release();
    } else {
      shared->release();
    }
  }
  [[nodiscard]] FASTMM_FORCE_INLINE bool try_push(const void* msg, std::uint32_t len) noexcept {
    return FASTMM_LIKELY(local != nullptr) ? local->try_push(msg, len) : shared->try_push(msg, len);
  }
  [[nodiscard]] bool empty_approx() const noexcept {
    return local != nullptr ? local->empty_approx() : shared->empty_approx();
  }
};

// Polls N inbound MsgRings round-robin, at most budget_per_ring() messages per ring per visit
// (kFeedBudgetPerRing unless set_budget_per_ring) so a chatty venue cannot starve the others. A
// small budget interleaves the rings closely: with 1, a burst in one ring (an account's order
// events and balances) takes turns with the market data instead of going first. Consumption order
// is the canonical order that the journal records.
//
// With SpinMode::Adaptive the live engine blocks on waker() once its spin budget is used up.
// Producers call notify() after publishing into a ring; it costs a system call only while the
// engine is blocked. A producer that does not notify is picked up when the engine's idle wait times
// out (at most 1 ms).
class RingFeed {
 public:
  RingFeed() noexcept = default;
  RingFeed(const RingFeed&) = delete;
  RingFeed& operator=(const RingFeed&) = delete;
  bool add_ring(MsgRing* ring) noexcept { return add(RingRef{ring, nullptr}); }
  // A ring a gateway process writes (the engine attached to fastmm-gateway).
  bool add_ring(ShmRing* ring) noexcept { return add(RingRef{nullptr, ring}); }
  [[nodiscard]] std::size_t ring_count() const noexcept { return count_; }
  // Messages taken from a ring before the next one's turn; 0 is taken as 1. Set before the engine
  // runs.
  void set_budget_per_ring(std::uint32_t n) noexcept {
    budget_per_ring_ = n == 0 ? 1 : n;
    budget_ = budget_per_ring_;
  }
  [[nodiscard]] std::uint32_t budget_per_ring() const noexcept { return budget_per_ring_; }

  [[nodiscard]] const EventHeader* next() noexcept {
    if (count_ == 0) return nullptr;
    for (std::size_t visited = 0; visited < count_; ++visited) {
      if (budget_ == 0) advance();
      const std::byte* p = rings_[cur_].try_peek();
      if (p != nullptr) return reinterpret_cast<const EventHeader*>(p);
      advance();
    }
    return nullptr;
  }
  void release() noexcept {
    rings_[cur_].release();
    --budget_;
  }
  // Any ring holds a message: the consumer's recheck between Waker::prepare_wait() and wait().
  [[nodiscard]] bool pending() const noexcept {
    for (std::size_t i = 0; i < count_; ++i) {
      if (!rings_[i].empty_approx()) return true;
    }
    return false;
  }
  [[nodiscard]] Waker& waker() noexcept { return waker_; }
  // Producer side (any thread): call after publishing into one of the rings.
  FASTMM_FORCE_INLINE void notify() noexcept { waker_.notify(); }

 private:
  bool add(RingRef r) noexcept {
    if (count_ >= kMaxFeedRings || !r.valid()) return false;
    rings_[count_++] = r;
    return true;
  }
  void advance() noexcept {
    cur_ = (cur_ + 1) % count_;
    budget_ = budget_per_ring_;
  }
  RingRef rings_[kMaxFeedRings] = {};
  std::size_t count_ = 0;
  std::size_t cur_ = 0;
  std::uint32_t budget_per_ring_ = kFeedBudgetPerRing;
  std::uint32_t budget_ = kFeedBudgetPerRing;
  Waker waker_;
};

// Single-threaded queue the simulator/backtester pushes events into before calling
// Engine::step(). Backed by an owned MsgRing (no allocation after construction).
class InlineFeed {
 public:
  explicit InlineFeed(std::size_t bytes = 1U << 22, bool prefault = true)
      : ring_(bytes, prefault) {}
  // Copies the message; false if the queue is full.
  [[nodiscard]] bool push(const EventHeader& m) noexcept { return ring_.try_push(&m, m.len); }
  // In-place construction: reserve, fill, commit.
  [[nodiscard]] std::byte* reserve(std::uint32_t len) noexcept { return ring_.try_reserve(len); }
  void commit() noexcept { ring_.commit(); }
  [[nodiscard]] const EventHeader* next() noexcept {
    return reinterpret_cast<const EventHeader*>(ring_.try_peek());
  }
  void release() noexcept { ring_.release(); }
  [[nodiscard]] bool empty() const noexcept { return ring_.empty_approx(); }
  [[nodiscard]] MsgRing& ring() noexcept { return ring_; }

 private:
  MsgRing ring_;
};

// Writes Out*Msg into the per-venue outbound MsgRing consumed by that venue's net thread,
// then optionally pokes a wake hook (the net layer registers an eventfd writer) so a
// reactor blocked in epoll_wait picks it up immediately.
//
// Run-to-completion (fastmm-live [engine] threading = "single"): with set_direct() every batch
// goes to one function on the calling thread instead (the venue encodes and writes it), no ring.
class LiveTransport {
 public:
  using WakeFn = void (*)(void* ctx, VenueId venue) noexcept;
  // Returns how many messages of the batch it took (a prefix).
  using DirectFn = std::size_t (*)(void* ctx, std::span<const EventHeader* const> batch) noexcept;

  LiveTransport() noexcept = default;

  bool set_venue(VenueId v, MsgRing* ring, bool supports_replace) noexcept {
    return set(v, RingRef{ring, nullptr}, supports_replace);
  }
  // The venue's outbound ring in a gateway process (the engine attached to fastmm-gateway).
  bool set_venue(VenueId v, ShmRing* ring, bool supports_replace) noexcept {
    return set(v, RingRef{nullptr, ring}, supports_replace);
  }
  void set_wake_hook(WakeFn fn, void* ctx) noexcept {
    wake_ = fn;
    wake_ctx_ = ctx;
  }
  // An instrument the engine listed while the session runs goes into the tables the venue threads
  // and the control socket read (the session's), before the engine tells the venue about it.
  using PublishFn = void (*)(void* ctx, const Instrument& inst) noexcept;
  void set_publish_hook(PublishFn fn, void* ctx) noexcept {
    publish_ = fn;
    publish_ctx_ = ctx;
  }
  void publish_instrument(const Instrument& inst) noexcept {
    if (publish_ != nullptr) publish_(publish_ctx_, inst);
  }
  // Every venue's messages go to `fn` (single-venue sessions); the rings are not used.
  void set_direct(DirectFn fn, void* ctx) noexcept {
    direct_ = fn;
    direct_ctx_ = ctx;
  }

  [[nodiscard]] bool send(const EventHeader& m) noexcept {
    if (direct_ != nullptr) {
      const EventHeader* const one = &m;
      return send(std::span<const EventHeader* const>(&one, 1)) == 1;
    }
    RingRef* r = ring_for(m.venue);
    if (FASTMM_UNLIKELY(r == nullptr)) return false;
    if (FASTMM_UNLIKELY(!r->try_push(&m, m.len))) {
      ++full_;
      return false;
    }
    ++sent_;
    if (wake_ != nullptr) wake_(wake_ctx_, m.venue);
    return true;
  }
  // Batch: all messages are enqueued first, then each touched venue is woken once. Stops at the
  // first message a ring refuses, so the accepted messages are a prefix of the batch.
  [[nodiscard]] std::size_t send(std::span<const EventHeader* const> batch) noexcept {
    if (direct_ != nullptr) {
      const std::size_t taken = direct_(direct_ctx_, batch);
      sent_ += taken;
      full_ += batch.size() - taken;
      return taken;
    }
    std::size_t ok = 0;
    std::uint32_t touched = 0;
    for (const EventHeader* m : batch) {
      RingRef* r = ring_for(m->venue);
      if (r == nullptr || !r->try_push(m, m->len)) {
        full_ += batch.size() - ok;
        break;
      }
      ++ok;
      touched |= 1U << m->venue.value;
    }
    sent_ += ok;
    if (wake_ != nullptr) {
      for (std::uint32_t v = 0; v < kMaxVenues; ++v) {
        if ((touched & (1U << v)) != 0) wake_(wake_ctx_, VenueId{static_cast<std::uint8_t>(v)});
      }
    }
    return ok;
  }
  [[nodiscard]] bool supports_replace(VenueId v) const noexcept {
    return v.value < kMaxVenues && replace_[v.value];
  }
  // A live venue's depth and tickers include our resting orders.
  [[nodiscard]] bool own_in_feed(VenueId v) const noexcept { return v.value < kMaxVenues; }
  // The budget the venue's connector publishes (Venue::budget_source); none behind a gateway.
  void set_budget_source(VenueId v, const Seqlocked<OrderBudget>* src) noexcept {
    if (v.value < kMaxVenues) budgets_[v.value] = src;
  }
  // The venue's latest publication (ctx.order_budget); false when there is none, or the writer
  // is in the middle of one.
  [[nodiscard]] bool venue_budget(VenueId v, OrderBudget& out) const noexcept {
    if (v.value >= kMaxVenues || budgets_[v.value] == nullptr) return false;
    OrderBudget b;
    if (!budgets_[v.value]->try_load(b) || !b.venue_known) return false;
    out = b;
    return true;
  }
  [[nodiscard]] std::uint64_t sent() const noexcept { return sent_; }
  [[nodiscard]] std::uint64_t dropped_full() const noexcept { return full_; }

 private:
  bool set(VenueId v, RingRef r, bool supports_replace) noexcept {
    if (v.value >= kMaxVenues || !r.valid()) return false;
    rings_[v.value] = r;
    replace_[v.value] = supports_replace;
    return true;
  }
  [[nodiscard]] RingRef* ring_for(VenueId v) noexcept {
    return v.value < kMaxVenues && rings_[v.value].valid() ? &rings_[v.value] : nullptr;
  }
  RingRef rings_[kMaxVenues] = {};
  bool replace_[kMaxVenues] = {};
  const Seqlocked<OrderBudget>* budgets_[kMaxVenues] = {};
  PublishFn publish_ = nullptr;
  void* publish_ctx_ = nullptr;
  WakeFn wake_ = nullptr;
  void* wake_ctx_ = nullptr;
  DirectFn direct_ = nullptr;
  void* direct_ctx_ = nullptr;
  std::uint64_t sent_ = 0;
  std::uint64_t full_ = 0;
};

static_assert(FeedLike<RingFeed> && FeedLike<InlineFeed>);
static_assert(TransportLike<LiveTransport>);

}  // namespace fastmm
