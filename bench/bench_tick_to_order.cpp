// Tick-to-order inside the simulator (5.9 / 5.12): Engine<BasicMM, SimClock, SimTransport,
// InlineFeed> fed pre-generated BookDeltaMsgs that alternately move the touch up and down
// by two ticks, so every event makes BasicMM requote both quotes.
//
//   BM_TickToOrder_Sim       one delta: bytes into the feed -> Engine::step() -> Out* serialized
//                            into SimTransport. Per-event rdtsc deltas go into a
//                            LogLinearHistogram; counters p50 / p99 / p999 (ns) cover the events
//                            that produced orders. Venue processing and ack delivery run outside
//                            the timed region, until nothing is in flight and both quotes are
//                            working, so each timed event starts from a settled state and sends a
//                            Cancel per side. The benchmark fails when fewer than
//                            kMinOrderEventsPct of the events sent orders.
//   BM_TickToOrder_SimHash   the same with the simulator's outbound SHA-256 on. The difference is
//                            what the hash costs; it is a determinism check of the simulator, not
//                            engine work, so the headline benchmark runs without it.
//   BM_EngineStep_Sim        Engine::step() throughput on a 32-event batch (items_per_second), from
//                            the same settled state. Only the batch's first event can requote: its
//                            orders are still in flight for the other 31. Counter
//                            out_msgs_per_step.
//   BM_TickToOrder_SimCold/<KiB>
//                            the same event after the core did something else: before each timed
//                            event a buffer of <KiB> is written (one store per cache line) and 4096
//                            data-dependent indirect calls through 512 targets run. 64 KiB clears
//                            L1, 2048 KiB L2, 262144 KiB L3 and the branch predictors too. A live
//                            event meets the caches this way: between two ticks the core decrypts,
//                            logs and serves other instruments for tens of microseconds.
//   BM_TickToOrder_SimQueue, BM_EngineStep_SimQueue
//                            the same with the engine's queue position estimate on (the strategy
//                            called ctx.queue_ahead once): both resting quotes are tracked through
//                            every book update.
//
// What the timed region includes: the feed push, the L2 book apply, the strategy, the quote
// manager, risk, the OMS, message serialisation, and SimTransport::send -- which copies the message
// into a 192-byte scheduler slot and pushes it on the arrival heap (the simulator's stand-in for
// the live engine's outbound ring push). It excludes the venue, acks and the settle loop below.
//
// Timing is manual (UseManualTime): the reported time per iteration is the rdtsc interval above and
// nothing else. The benchmarks used to wrap the settle loop in PauseTiming/ResumeTiming and report
// Google Benchmark's own per-iteration time, which added about 600 ns of pause/resume overhead to a
// ~300 ns operation.
//
// Why settle fully: QuoteManager never touches a Pending* order, it records the target and applies
// it on the ack. A tick that meets an order still in flight therefore sends nothing, and with a
// single 1 ms venue pass per event every timed tick met one (order_events_pct 0).
#include "fastmm/core/engine.hpp"
#include "fastmm/core/latency.hpp"
#include "fastmm/core/time.hpp"
#include "fastmm/sim/sim_transport.hpp"
#include "fastmm/strategies/basic_mm.hpp"

#include <benchmark/benchmark.h>

#include <array>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

using namespace fastmm;
using namespace fastmm::sim;

namespace {

using SimEngine = Engine<BasicMM, SimClock, SimTransport, InlineFeed>;

// Below this share of events with outbound orders the timings describe something else.
constexpr double kMinOrderEventsPct = 50.0;

const TscClock& tsc() {
  static const TscClock c = [] {
    TscClock t;
    t.calibrate(milliseconds(20));
    return t;
  }();
  return c;
}

// One message of a pre-generated tape, stored in a 64-aligned buffer of size_for() bytes.
struct TapeMsg {
  alignas(64) std::byte bytes[BookDeltaMsg::size_for(16, 16)];
  [[nodiscard]] const EventHeader& hdr() const noexcept {
    return *reinterpret_cast<const EventHeader*>(bytes);
  }
};

class Rig {
 public:
  // `underlying`: [risk.underlying.BTC] max_net set (far from the position), so every order also
  // runs the net check over the underlying's instruments.
  // `replace`: the venue takes cancel-replace, so the tick sends each side's new price itself.
  // `journal`: the engine records into a journal ring, which settle() drains.
  explicit Rig(bool hash_outbound,
               bool track_queue = false,
               bool underlying = false,
               bool replace = false,
               bool journal = false) {
    Instrument inst{};
    inst.symbol = "BTCUSDT";
    inst.base = "BTC";
    inst.flags = Instrument::kEnabled;
    inst.tick = Price::from_decimal("0.01").value();
    inst.lot = Qty::from_decimal("0.00001").value();
    inst.min_qty = inst.lot;
    static_cast<void>(table_.add(inst));
    tick_ = inst.tick.raw;
    SimTransportConfig tc;
    tc.order_out = LatencyParams{microseconds(100), Duration{}};
    tc.ack_in = LatencyParams{microseconds(100), Duration{}};
    tc.seed = 1;
    tc.hash_outbound = hash_outbound;
    tc.supports_replace = replace;
    if (journal) journal_ = std::make_unique<MsgRing>(1U << 24);
    clock_ = std::make_unique<SimClock>(Timestamp{seconds(1'700'000'000).ns});
    transport_ = std::make_unique<SimTransport>(*clock_, table_, tc);
    feed_ = std::make_unique<InlineFeed>(1U << 22);
    // Half spread 0.005 bps = 3 ticks at 60000: quotes m-3 / m+3, then m-1 / m+6 after the up
    // tick. Cancel-then-new sends each side's New when its cancel ack arrives, while the other side
    // may still rest at its old price; at 0 bps (one tick wide) that New crossed the old opposite
    // quote and risk rejected it (self-trade prevention), leaving the slot empty.
    static_cast<void>(strategy_.configure({{"half_spread_bps", "0.005"},
                                           {"skew_bps_per_unit", "0"},
                                           {"quote_qty", "0.002"},
                                           {"max_inventory", "0"},
                                           {"requote_threshold_ticks", "1"},
                                           {"pull_on_stale_ms", "0"}}));
    EngineConfig ec;
    ec.max_events_per_step = 64;
    ec.quotes.min_requote_interval = Duration{};
    if (underlying) {
      UnderlyingSpec spec;
      spec.max_net["BTC"] = "1000";
      if (auto plan = build_factor_plan(table_, FactorsSpec{}, spec)) ec.factors = *plan;
    }
    engine_ = std::make_unique<SimEngine>(
        ec, table_, *clock_, *transport_, *feed_, strategy_, journal_.get());
    engine_->warm_up();
    engine_->start();
    if (track_queue) static_cast<void>(engine_->queue_ahead(ClientOrderId{}));
    build_tape();
    push(snapshot_);
    engine_->step();
    settled_ = settle();
  }

  // Venue side + acks, untimed: 1 ms passes of virtual time that deliver orders to the venue and
  // acks to the engine, repeated until nothing is in flight (a cancel ack sends the New of a
  // cancel-then-new, which needs another pass). True when the venue is quiet and both quotes are
  // working, so the next tick can requote them.
  [[nodiscard]] bool settle() noexcept {
    if (journal_) {
      while (journal_->try_peek() != nullptr) journal_->release();
    }
    for (int pass = 0; pass < kMaxSettlePasses; ++pass) {
      clock_->advance(milliseconds(1));
      const Timestamp now = clock_->now();
      while (transport_->next_order_arrival() <= now) transport_->process_order_arrival();
      while (transport_->next_inbound_ts() <= now) {
        static_cast<void>(transport_->deliver_next_inbound(*feed_));
        engine_->step();
      }
      if (transport_->next_order_arrival() == Timestamp::max() && !transport_->inbound_pending())
        return quotes_working();
    }
    return false;
  }
  void push(const TapeMsg& m) noexcept { static_cast<void>(feed_->push(m.hdr())); }
  [[nodiscard]] const TapeMsg& tick_msg(std::size_t i) const noexcept {
    return tape_[i % tape_.size()];
  }
  [[nodiscard]] SimEngine& engine() noexcept { return *engine_; }
  [[nodiscard]] SimTransport& transport() noexcept { return *transport_; }
  [[nodiscard]] bool settled() const noexcept { return settled_; }
  // Outbound messages so far. Counted by SimTransport itself, so it is the same with and without
  // the outbound hash (whose message counter the benchmark used to read).
  [[nodiscard]] std::uint64_t sent() const noexcept {
    const SimTransportStats& s = transport_->stats();
    return s.orders_sent + s.cancels_sent + s.replaces_sent;
  }

 private:
  static constexpr int kMaxSettlePasses = 16;

  [[nodiscard]] bool quotes_working() const noexcept {
    const Oms& oms = engine_->oms();
    for (const Side s : {Side::Buy, Side::Sell}) {
      const Handle<Order> h = engine_->quote_manager().slot_handle(InstrumentId{0}, s, 0);
      if (!h.valid() || !oms.is_live(h) || !oms.get(h).is_working()) return false;
    }
    return true;
  }
  void level_msg(TapeMsg& m,
                 bool snapshot,
                 std::initializer_list<Level> bids,
                 std::initializer_list<Level> asks) {
    auto* d = reinterpret_cast<BookDeltaMsg*>(m.bytes);
    const auto nb = static_cast<std::uint32_t>(bids.size());
    const auto na = static_cast<std::uint32_t>(asks.size());
    init_header(*d,
                snapshot ? EventType::BookSnapshot : EventType::BookDelta,
                InstrumentId{0},
                VenueId{0},
                BookDeltaMsg::size_for(nb, na));
    if (snapshot) d->hdr.flags |= EventHeader::kSnapshot;
    d->bid_count = nb;
    d->ask_count = na;
    std::size_t k = 0;
    for (const Level& l : bids) d->levels()[k++] = l;
    for (const Level& l : asks) d->levels()[k++] = l;
  }
  Price p(std::int64_t ticks) const noexcept { return Price::from_raw(ticks * tick_); }
  void build_tape() {
    const Qty q = Qty::from_decimal("0.01").value();
    const std::int64_t m = 6'000'000;  // 60000.00 in ticks
    level_msg(snapshot_,
              true,
              {{p(m - 1), q}, {p(m - 2), q}, {p(m - 3), q}, {p(m - 4), q}},
              {{p(m + 1), q}, {p(m + 2), q}, {p(m + 3), q}, {p(m + 4), q}});
    tape_.resize(2);
    // up: new bid at m+2 lifts both asks at or below it; mid 60000.00 -> 60000.025
    level_msg(tape_[0], false, {{p(m + 2), q}}, {{p(m + 1), Qty{}}, {p(m + 2), Qty{}}});
    // down: restore
    level_msg(tape_[1], false, {{p(m + 2), Qty{}}}, {{p(m + 1), q}, {p(m + 2), q}});
  }

  InstrumentTable table_;
  std::int64_t tick_ = 0;
  std::unique_ptr<SimClock> clock_;
  std::unique_ptr<SimTransport> transport_;
  std::unique_ptr<InlineFeed> feed_;
  std::unique_ptr<MsgRing> journal_;
  BasicMM strategy_;
  std::unique_ptr<SimEngine> engine_;
  TapeMsg snapshot_{};
  std::vector<TapeMsg> tape_;
  bool settled_ = false;
};

}  // namespace

namespace {

// Cache and predictor eviction of BM_TickToOrder_SimCold.
using ScrambleFn = std::uint64_t (*)(std::uint64_t);
template <int N>
[[gnu::noinline]] std::uint64_t scramble(std::uint64_t x) {
  return (x ^ (x >> (N % 13 + 1))) * (0x9E3779B97F4A7C15ULL + 2 * N);
}
template <std::size_t... I>
constexpr std::array<ScrambleFn, sizeof...(I)> scramble_table(std::index_sequence<I...>) {
  return {&scramble<static_cast<int>(I)>...};
}
constexpr auto kScramble = scramble_table(std::make_index_sequence<512>{});

[[gnu::noinline]] std::uint64_t evict(std::vector<std::uint8_t>& buf, std::uint64_t seed) {
  std::uint64_t x = seed | 1U;
  for (std::size_t i = 0; i < buf.size(); i += 64) x += ++buf[i];
  for (int k = 0; k < 4096; ++k) {
    x = kScramble[x >> 55U](x);
    if ((x & 0x10U) != 0) x ^= x << 7U;
  }
  return x;
}

}  // namespace

static void tick_to_order(benchmark::State& state,
                          bool hash_outbound,
                          bool track_queue = false,
                          bool underlying = false,
                          std::size_t evict_bytes = 0,
                          bool replace = false,
                          bool journal = false) {
  auto rig = std::make_unique<Rig>(hash_outbound, track_queue, underlying, replace, journal);
  if (!rig->settled()) {
    state.SkipWithError("rig did not settle after the snapshot");
    return;
  }
  LogLinearHistogram with_orders;
  LogLinearHistogram all;
  std::vector<std::uint8_t> evict_buf(evict_bytes, 1);
  std::size_t i = 0;
  bool settled = true;
  for (auto _ : state) {
    const std::uint64_t sent_before = rig->sent();
    const TapeMsg& m = rig->tick_msg(i++);
    if (evict_bytes != 0) benchmark::DoNotOptimize(evict(evict_buf, i));
    const Cycles t0 = rdtsc();
    rig->push(m);
    rig->engine().step();
    const Cycles t1 = rdtsc();
    const auto ns = static_cast<double>(tsc().cycles_to_ns(t1 - t0));
    state.SetIterationTime(ns / 1e9);
    all.record(static_cast<std::uint64_t>(ns));
    if (rig->sent() != sent_before) with_orders.record(static_cast<std::uint64_t>(ns));
    settled = rig->settle() && settled;
  }
  const double order_events_pct =
      all.count() == 0
          ? 0.0
          : 100.0 * static_cast<double>(with_orders.count()) / static_cast<double>(all.count());
  state.counters["p50"] = static_cast<double>(with_orders.percentile(0.50));
  state.counters["p99"] = static_cast<double>(with_orders.percentile(0.99));
  state.counters["p999"] = static_cast<double>(with_orders.percentile(0.999));
  state.counters["all_p50"] = static_cast<double>(all.percentile(0.50));
  state.counters["order_events_pct"] = order_events_pct;
  state.counters["kills"] = static_cast<double>(rig->engine().stats().kills);
  if (!settled) {
    state.SkipWithError("venue did not settle between timed events");
  } else if (order_events_pct < kMinOrderEventsPct) {
    state.SkipWithError("fewer than 50% of the timed events sent orders; p50/p99 are meaningless");
  }
}

static void BM_TickToOrder_Sim(benchmark::State& state) {
  tick_to_order(state, false);
}
BENCHMARK(BM_TickToOrder_Sim)->UseManualTime();

static void BM_TickToOrder_SimCold(benchmark::State& state) {
  tick_to_order(state, false, false, false, static_cast<std::size_t>(state.range(0)) << 10U);
}
BENCHMARK(BM_TickToOrder_SimCold)->UseManualTime()->Arg(64)->Arg(2048)->Arg(262144)->MinTime(0.002);

static void BM_TickToOrder_SimHash(benchmark::State& state) {
  tick_to_order(state, true);
}
BENCHMARK(BM_TickToOrder_SimHash)->UseManualTime();

static void BM_TickToOrder_SimQueue(benchmark::State& state) {
  tick_to_order(state, false, true);
}
BENCHMARK(BM_TickToOrder_SimQueue)->UseManualTime();

// BM_TickToOrder_Sim with a [risk.underlying] limit: the cost of the net check per order.
static void BM_TickToOrder_SimUnderlying(benchmark::State& state) {
  tick_to_order(state, false, false, true);
}
BENCHMARK(BM_TickToOrder_SimUnderlying)->UseManualTime();

// The venue takes cancel-replace: the tick sends a Replace per side, which carries the new price,
// where BM_TickToOrder_Sim's tick sends a Cancel per side and the New follows the venue's ack.
static void BM_TickToOrder_SimReplace(benchmark::State& state) {
  tick_to_order(state, false, false, false, 0, true);
}
BENCHMARK(BM_TickToOrder_SimReplace)->UseManualTime();

// The same with the journal on, as a live session runs: the event and both orders are recorded.
static void BM_TickToOrder_SimReplaceJournal(benchmark::State& state) {
  tick_to_order(state, false, false, false, 0, true, true);
}
BENCHMARK(BM_TickToOrder_SimReplaceJournal)->UseManualTime();

static void engine_step(benchmark::State& state, bool track_queue) {
  static constexpr std::int64_t kBatch = 32;
  auto rig = std::make_unique<Rig>(false, track_queue);
  if (!rig->settled()) {
    state.SkipWithError("rig did not settle after the snapshot");
    return;
  }
  std::size_t i = 0;
  bool settled = true;
  std::uint64_t out_msgs = 0;
  for (auto _ : state) {
    for (std::int64_t k = 0; k < kBatch; ++k) rig->push(rig->tick_msg(i++));
    const std::uint64_t sent_before = rig->sent();
    const Cycles t0 = rdtsc();
    benchmark::DoNotOptimize(rig->engine().step());
    const Cycles t1 = rdtsc();
    state.SetIterationTime(static_cast<double>(tsc().cycles_to_ns(t1 - t0)) / 1e9);
    out_msgs += rig->sent() - sent_before;
    settled = rig->settle() && settled;
  }
  state.SetItemsProcessed(state.iterations() * kBatch);
  state.counters["out_msgs_per_step"] =
      state.iterations() == 0
          ? 0.0
          : static_cast<double>(out_msgs) / static_cast<double>(state.iterations());
  if (!settled) state.SkipWithError("venue did not settle between steps");
}

static void BM_EngineStep_Sim(benchmark::State& state) {
  engine_step(state, false);
}
BENCHMARK(BM_EngineStep_Sim)->UseManualTime();

static void BM_EngineStep_SimQueue(benchmark::State& state) {
  engine_step(state, true);
}
BENCHMARK(BM_EngineStep_SimQueue)->UseManualTime();
