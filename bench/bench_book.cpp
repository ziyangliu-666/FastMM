// Order book micro-benchmarks (plan 5.12 budget: L2 near-top update 15-30 ns, 20-level
// delta ~300 ns, L3 add/cancel/execute 30-60 ns).
#include "fastmm/core/book/book_features.hpp"
#include "fastmm/core/book/l2_book.hpp"
#include "fastmm/core/book/l3_book.hpp"
#include "fastmm/core/rng.hpp"

#include <benchmark/benchmark.h>

#include <memory>
#include <vector>

using namespace fastmm;

namespace {
const Price kTick = Price::from_decimal("0.01").value();
Price px(std::int64_t t) {
  return Price::from_raw(t * kTick.raw);
}

template <std::size_t D>
void fill_book(L2Book<D>& b, int levels) {
  for (int i = 0; i < levels; ++i) {
    b.apply_level(Side::Buy, px(10000 - i), Qty::from_int(1 + i));
    b.apply_level(Side::Sell, px(10001 + i), Qty::from_int(1 + i));
  }
  b.mark_snapshot();
}

std::vector<std::byte> make_delta(int levels_per_side, std::int64_t offset, Xoshiro256ss& rng) {
  const auto n = static_cast<std::uint32_t>(levels_per_side);
  std::vector<std::byte> buf(BookDeltaMsg::size_for(n, n));
  auto* d = reinterpret_cast<BookDeltaMsg*>(buf.data());
  init_header(*d,
              EventType::BookDelta,
              InstrumentId{0},
              VenueId{0},
              static_cast<std::uint32_t>(buf.size()));
  d->bid_count = d->ask_count = n;
  for (std::uint32_t i = 0; i < n; ++i) {
    d->levels()[i] = Level{px(10000 - offset - static_cast<std::int64_t>(i)),
                           Qty::from_int(static_cast<std::int64_t>(rng.uniform(50)))};
    d->levels()[n + i] = Level{px(10001 + offset + static_cast<std::int64_t>(i)),
                               Qty::from_int(static_cast<std::int64_t>(rng.uniform(50)))};
  }
  return buf;
}
}  // namespace

// Dependent latency: the level the next update touches is derived from the best bid this one
// produced, so one update cannot start before the previous one is visible. It measures the same
// 2.2 ns as the version without the chain, because ClobberMemory() already made each iteration
// reload the book; the chain is here so that stays true if the barrier goes.
static void BM_L2_UpdateNearTop(benchmark::State& state) {
  L2Book<256> b;
  fill_book(b, 100);
  benchmark::DoNotOptimize(&b);  // escape so ClobberMemory() applies to the book
  std::int64_t i = 0;
  for (auto _ : state) {
    // update one of the top 4 bid levels in place (no memmove), rotating the level
    b.apply_level(Side::Buy, px(10000 - (i & 3)), Qty::from_int(1 + (i & 7)));
    const Level top = b.best_bid();
    benchmark::ClobberMemory();  // the book's stores stay; DoNotOptimize(top) would add one
    i += 1 + (top.qty.raw & 1);
  }
  benchmark::DoNotOptimize(i);
}
BENCHMARK(BM_L2_UpdateNearTop);

static void BM_L2_InsertEraseTop(benchmark::State& state) {
  L2Book<256> b;
  fill_book(b, 100);
  bool in = false;
  for (auto _ : state) {
    b.apply_level(
        Side::Sell, px(10000), in ? Qty{} : Qty::from_int(3));  // new best ask then delete
    in = !in;
    benchmark::DoNotOptimize(b.best_ask());
  }
}
BENCHMARK(BM_L2_InsertEraseTop);

static void BM_L2_ApplyDelta(benchmark::State& state) {
  const int n = static_cast<int>(state.range(0));
  L2Book<256> b;
  fill_book(b, 150);
  Xoshiro256ss rng(1);
  std::vector<std::vector<std::byte>> deltas;
  for (int i = 0; i < 64; ++i) deltas.push_back(make_delta(n, 0, rng));
  std::size_t k = 0;
  for (auto _ : state) {
    b.apply_delta(*reinterpret_cast<const BookDeltaMsg*>(deltas[k & 63].data()));
    ++k;
    benchmark::DoNotOptimize(b.seq());
  }
  state.SetItemsProcessed(state.iterations() * n * 2);
}
BENCHMARK(BM_L2_ApplyDelta)->Arg(20)->Arg(100);

// Deltas as a full-depth feed sends them: 4096 different ones of 12 levels a side, spread over 600
// ticks. A side holds 256 levels, so about half the updates are behind the worst one, and they do
// not repeat soon enough for the branch predictor to learn where each one goes.
static void BM_L2_ApplyDeltaDeep(benchmark::State& state) {
  L2Book<256> b;
  fill_book(b, 256);
  Xoshiro256ss rng(1);
  constexpr std::uint32_t kLevels = 12;
  std::vector<std::vector<std::byte>> deltas;
  for (int i = 0; i < 4096; ++i) {
    deltas.push_back(make_delta(kLevels, 0, rng));
    auto* d = reinterpret_cast<BookDeltaMsg*>(deltas.back().data());
    for (std::uint32_t k = 0; k < kLevels; ++k) {
      d->levels()[k].price = px(10000 - static_cast<std::int64_t>(rng.uniform(600)));
      d->levels()[kLevels + k].price = px(10001 + static_cast<std::int64_t>(rng.uniform(600)));
    }
  }
  std::size_t k = 0;
  for (auto _ : state) {
    b.apply_delta(*reinterpret_cast<const BookDeltaMsg*>(deltas[k & 4095].data()));
    ++k;
    benchmark::DoNotOptimize(b.seq());
  }
  state.SetItemsProcessed(state.iterations() * kLevels * 2);
}
BENCHMARK(BM_L2_ApplyDeltaDeep);

static void BM_L2_PriceForQty(benchmark::State& state) {
  L2Book<256> b;
  fill_book(b, 100);
  for (auto _ : state) {
    benchmark::DoNotOptimize(b.price_for_qty(Side::Buy, Qty::from_int(100)));
  }
}
BENCHMARK(BM_L2_PriceForQty);

static void BM_L2_Features(benchmark::State& state) {
  L2Book<256> b;
  fill_book(b, 100);
  for (auto _ : state) {
    benchmark::DoNotOptimize(imbalance(b, 5));
    benchmark::DoNotOptimize(microprice(b));
  }
}
BENCHMARK(BM_L2_Features);

// A 1000-level snapshot per side, best first as the parsers send it, into the gateway's
// L2Book<1024>. Inserting the levels one at a time put each at the front of the array and moved
// everything stored: O(levels^2), about 8 MB moved per side.
static void BM_L2_Snapshot1000(benchmark::State& state) {
  auto b = std::make_unique<L2Book<1024>>();
  std::vector<Level> bids;
  std::vector<Level> asks;
  for (std::int64_t i = 0; i < 1000; ++i) {
    bids.push_back({px(10000 - i), Qty::from_int(1 + i % 7)});
    asks.push_back({px(10001 + i), Qty::from_int(1 + i % 5)});
  }
  std::uint64_t seq = 0;
  for (auto _ : state) {
    b->apply_snapshot(bids, asks, ++seq, Timestamp{1});
    benchmark::DoNotOptimize(b->best_bid());
  }
}
BENCHMARK(BM_L2_Snapshot1000);

// A level created and deleted behind the deepest of Arg levels in the gateway's L2Book<1024>: the
// sorted array keeps the best level at the back, so a level at the deep end moves every level
// stored (16 bytes each), twice.
static void BM_L2_DeepLevelAddDelete(benchmark::State& state) {
  auto b = std::make_unique<L2Book<1024>>();
  const std::int64_t n = state.range(0);
  for (std::int64_t i = 0; i < n; ++i) b->apply_level(Side::Buy, px(100000 - i), Qty::from_int(1));
  for (auto _ : state) {
    b->apply_level(Side::Buy, px(100000 - n - 5), Qty::from_int(1));
    b->apply_level(Side::Buy, px(100000 - n - 5), Qty{});
    benchmark::DoNotOptimize(b->best_bid());
  }
}
BENCHMARK(BM_L2_DeepLevelAddDelete)->Arg(20)->Arg(256)->Arg(1000);

static void BM_L3_AddCancelExecMix(benchmark::State& state) {
  auto b = std::make_unique<L3Book>(
      kTick, L3BookConfig{.price_window_ticks = 1U << 16, .max_orders = 1U << 20});
  Xoshiro256ss rng(7);
  std::vector<std::uint64_t> live;
  live.reserve(1 << 16);  // > kHigh + 1: no reallocation in the timed loop
  std::uint64_t next = 1;
  for (int i = 0; i < 20000; ++i) {
    const Side s = (i & 1) ? Side::Buy : Side::Sell;
    b->add(next,
           s,
           px(s == Side::Buy ? 10000 - static_cast<std::int64_t>(rng.uniform(50))
                             : 10001 + static_cast<std::int64_t>(rng.uniform(50))),
           Qty::from_int(1 + static_cast<std::int64_t>(rng.uniform(10))));
    live.push_back(next++);
  }
  // Keep the resting population inside a fixed band. An unconditional 1/3 add, 2/3 remove mix
  // drifts to an empty book on long runs (then `% live.size()` divides by zero), and growing
  // past the reserve would allocate inside the timed loop.
  static constexpr std::size_t kLow = 10'000;
  static constexpr std::size_t kHigh = 30'000;
  for (auto _ : state) {
    const std::uint64_t r = rng.next();
    std::uint64_t op = r % 3;
    if (live.size() < kLow) {
      op = 0;
    } else if (live.size() > kHigh) {
      op = 1;
    }
    switch (op) {
      case 0: {
        const Side s = (r & 8) ? Side::Buy : Side::Sell;
        b->add(next,
               s,
               px(s == Side::Buy ? 10000 - static_cast<std::int64_t>((r >> 8) % 50)
                                 : 10001 + static_cast<std::int64_t>((r >> 8) % 50)),
               Qty::from_int(1 + static_cast<std::int64_t>((r >> 16) % 10)));
        live.push_back(next++);
        break;
      }
      case 1: {
        const std::size_t k = (r >> 8) % live.size();
        b->cancel(live[k]);
        live[k] = live.back();
        live.pop_back();
        break;
      }
      default: {
        const std::size_t k = (r >> 8) % live.size();
        const L3Order* o = b->order(live[k]);
        if (o != nullptr && o->qty > Qty::from_int(1)) {
          b->execute(live[k], Qty::from_int(1));
        } else {
          b->execute(live[k], Qty::from_int(1));
          live[k] = live.back();
          live.pop_back();
        }
        break;
      }
    }
    benchmark::DoNotOptimize(b->best_bid());
  }
}
BENCHMARK(BM_L3_AddCancelExecMix);

// Add and cancel stub quotes far outside the price window (overflow store) while 20 000 orders
// rest near the touch and 64 stub levels per side stay in the store.
static void BM_L3_OverflowAddCancel(benchmark::State& state) {
  auto b = std::make_unique<L3Book>(
      kTick, L3BookConfig{.price_window_ticks = 1U << 12, .max_orders = 1U << 16});
  Xoshiro256ss rng(9);
  std::uint64_t next = 1;
  for (int i = 0; i < 20000; ++i) {
    const Side s = (i & 1) ? Side::Buy : Side::Sell;
    const auto off = static_cast<std::int64_t>(rng.uniform(50));
    b->add(next++, s, px(s == Side::Buy ? 10000 - off : 10001 + off), Qty::from_int(1));
  }
  for (std::int64_t i = 0; i < 64; ++i) {
    b->add(next++, Side::Buy, px(100 + i * 10), Qty::from_int(1));
    b->add(next++, Side::Sell, px(90000 + i * 10), Qty::from_int(1));
  }
  for (auto _ : state) {
    const std::uint64_t r = rng.next();
    const Side s = (r & 1) ? Side::Buy : Side::Sell;
    const auto off = static_cast<std::int64_t>((r >> 8) % 640);
    b->add(next, s, px(s == Side::Buy ? 100 + off : 90000 + off), Qty::from_int(1));
    b->cancel(next++);
    benchmark::DoNotOptimize(b->best_bid());
  }
}
BENCHMARK(BM_L3_OverflowAddCancel);

// A deep book: Arg levels per side rest outside the window, spread over 4 x Arg ticks, the way a
// large-cap stock's book spreads over dollars at the open. Each iteration adds an order at a
// random price of that range, mostly a new level somewhere inside the overflow store, and
// cancels it.
static void BM_L3_DeepOverflowAddCancel(benchmark::State& state) {
  const std::int64_t levels = state.range(0);
  auto b = std::make_unique<L3Book>(
      kTick,
      L3BookConfig{
          .price_window_ticks = 1U << 12, .max_orders = 1U << 16, .max_overflow_levels = 16384});
  Xoshiro256ss rng(5);
  std::uint64_t next = 1;
  for (int i = 0; i < 2000; ++i) {
    const Side s = (i & 1) ? Side::Buy : Side::Sell;
    const auto off = static_cast<std::int64_t>(rng.uniform(50));
    b->add(next++, s, px(s == Side::Buy ? 100000 - off : 100001 + off), Qty::from_int(1));
  }
  for (std::int64_t i = 0; i < levels; ++i) {
    b->add(next++, Side::Buy, px(90000 - 4 * i), Qty::from_int(1));
    b->add(next++, Side::Sell, px(110000 + 4 * i), Qty::from_int(1));
  }
  for (auto _ : state) {
    const std::uint64_t r = rng.next();
    const Side s = (r & 1) ? Side::Buy : Side::Sell;
    const auto off = static_cast<std::int64_t>((r >> 8) % static_cast<std::uint64_t>(4 * levels));
    b->add(next, s, px(s == Side::Buy ? 90000 - off : 110000 + off), Qty::from_int(1));
    b->cancel(next++);
    benchmark::DoNotOptimize(b->best_bid());
  }
  if (b->recentre_count() != 0) state.SkipWithError("the window moved");
}
BENCHMARK(BM_L3_DeepOverflowAddCancel)->Arg(256)->Arg(2048)->Arg(8192);

// Worst case for the window, per operation: a one-sided book (8 levels) whose touch jumps three
// windows away and back, with 8 orders added and cancelled at each place, so the window follows
// every few operations. Arg: log2 of the window. The time must not grow with the window; before
// the window was a ring it did, linearly (a recentre moved the whole window).
static void BM_L3_RecentreStorm(benchmark::State& state) {
  const std::int64_t window = std::int64_t{1} << state.range(0);
  auto b = std::make_unique<L3Book>(
      kTick,
      L3BookConfig{.price_window_ticks = static_cast<std::size_t>(window), .max_orders = 1U << 12});
  std::uint64_t ref = 1;
  for (std::int64_t i = 0; i < 8; ++i) b->add(ref++, Side::Buy, px(100000 - i), Qty::from_int(1));
  std::int64_t j = 0;
  for (auto _ : state) {
    const std::int64_t at = 100001 + ((j++ & 1) == 0 ? 3 * window : 0);
    const std::uint64_t first = ref;
    for (int k = 0; k < 8; ++k) b->add(ref++, Side::Buy, px(at), Qty::from_int(1));
    for (std::uint64_t r = first; r < ref; ++r) b->cancel(r);
    benchmark::DoNotOptimize(b->best_bid());
  }
  state.SetItemsProcessed(state.iterations() * 16);
  state.counters["recentres_per_iter"] =
      static_cast<double>(b->recentre_count()) / static_cast<double>(state.iterations());
}
BENCHMARK(BM_L3_RecentreStorm)->Arg(12)->Arg(16)->Arg(18);

// 2,000 levels in a 2^12 window and an order placed beyond the touch (out of the window, on
// either side) then cancelled: the touch steps out and straight back, which moves nothing.
static void BM_L3_TouchExcursion(benchmark::State& state) {
  auto b = std::make_unique<L3Book>(
      kTick, L3BookConfig{.price_window_ticks = 1U << 12, .max_orders = 1U << 14});
  std::uint64_t ref = 1;
  for (std::int64_t i = 0; i < 1000; ++i) {
    b->add(ref++, Side::Buy, px(10000 - i), Qty::from_int(1));
    b->add(ref++, Side::Sell, px(10001 + i), Qty::from_int(1));
  }
  bool buy = true;
  for (auto _ : state) {
    b->add(ref, buy ? Side::Buy : Side::Sell, px(buy ? 20000 : 1000), Qty::from_int(1));
    b->cancel(ref++);
    buy = !buy;
    benchmark::DoNotOptimize(b->best_bid());
  }
  if (b->recentre_count() != 0) state.SkipWithError("the window moved");
}
BENCHMARK(BM_L3_TouchExcursion);

// Resync: clear() of the default book (2^16-tick window, 2^20 orders) holding 200 orders.
static void BM_L3_ClearDefaultBook(benchmark::State& state) {
  auto b = std::make_unique<L3Book>(kTick, L3BookConfig{});
  for (auto _ : state) {
    state.PauseTiming();
    for (std::uint64_t r = 1; r <= 200; ++r)
      b->add(r,
             r % 2 == 0 ? Side::Buy : Side::Sell,
             px(r % 2 == 0 ? 10000 - static_cast<std::int64_t>(r % 50)
                           : 10001 + static_cast<std::int64_t>(r % 50)),
             Qty::from_int(1));
    state.ResumeTiming();
    b->clear();
  }
}
BENCHMARK(BM_L3_ClearDefaultBook);
