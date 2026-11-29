// An instrument listed while the session runs ([engine] max_instruments) takes the room the engine
// made at start: the listing, its tier changes and the quotes and market data on it allocate
// nothing on the engine thread.
#include "alloc_counter.hpp"
#include "test_support.hpp"

#include "fastmm/core/engine.hpp"

#include <cstddef>
#include <memory>
#include <span>

using namespace fastmm;
using fastmm::test::NoAllocScope;

namespace {

Price px(const char* s) {
  return Price::from_decimal(s).value();
}
Qty qt(const char* s) {
  return Qty::from_decimal(s).value();
}

Instrument spot(const char* sym) {
  Instrument s{};
  s.symbol = sym;
  s.base = std::string_view(sym).substr(0, 3);
  s.quote = "USDT";
  s.venue = VenueId{0};
  s.asset_class = AssetClass::Spot;
  s.flags = Instrument::kEnabled;
  s.tick = px("0.01");
  s.lot = qt("0.001");
  s.min_qty = qt("0.001");
  return s;
}

struct Sink {
  std::size_t sent = 0;
  bool send(const EventHeader&) noexcept {
    ++sent;
    return true;
  }
  std::size_t send(std::span<const EventHeader* const> b) noexcept {
    sent += b.size();
    return b.size();
  }
  [[nodiscard]] bool supports_replace(VenueId) const noexcept { return true; }
};

// Quotes each instrument on every book.
struct Quoter {
  static std::string_view name() noexcept { return "quoter"; }
  template <class Ctx, class Book>
  void on_book(Ctx& ctx, InstrumentId id, const Book& b) noexcept {
    if (!b.is_valid()) return;
    DesiredQuotes q;
    q.bid(b.best_bid().price - px("0.01"), qt("0.01"));
    q.ask(b.best_ask().price + px("0.01"), qt("0.01"));
    static_cast<void>(ctx.set_quotes(id, q));
  }
};

}  // namespace

TEST_CASE("hotpath.noalloc: listing an instrument and changing its tier") {
  InstrumentTable table;
  REQUIRE(table.add(spot("BTCUSDT")));
  EngineConfig cfg;
  cfg.fees = FeeTable::from_bps(0, 0);
  cfg.risk.max_open_orders = 100;
  cfg.max_instruments = 16;
  SimClock clock{Timestamp{seconds(1'700'000'000).ns}};
  Sink transport;
  InlineFeed feed{1 << 20};
  Quoter strategy;
  using E = Engine<Quoter, SimClock, Sink, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy);
  engine->warm_up();
  engine->start();
  const auto push = [&](EventHeader& h) {
    h.recv_ts = clock.now();
    REQUIRE(feed.push(h));
    while (engine->step() > 0) {
    }
  };
  const auto list = [&](const char* sym) {
    InstrumentListMsg m{};
    init_header(m, EventType::InstrumentList, InstrumentId{}, VenueId{0});
    m.inst = spot(sym);
    m.tier = Tier::Watched;
    push(m.hdr);
  };
  const auto tier = [&](InstrumentId id, Tier t) {
    ControlMsg m{};
    init_header(m, EventType::Control, id, VenueId{0});
    m.command = ControlCommand::SetTier;
    m.arg = static_cast<std::uint64_t>(t);
    push(m.hdr);
  };
  const auto book = [&](InstrumentId id) {
    alignas(64) std::byte buf[BookDeltaMsg::size_for(1, 1)] = {};
    auto* d = reinterpret_cast<BookDeltaMsg*>(buf);
    init_header(*d, EventType::BookSnapshot, id, VenueId{0}, BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->bid_count = 1;
    d->ask_count = 1;
    d->levels()[0] = Level{px("100"), qt("1")};
    d->levels()[1] = Level{px("100.02"), qt("1")};
    push(d->hdr);
  };
  // Warm: the paths once, on an instrument of their own.
  list("ETHUSDT");
  tier(InstrumentId{1}, Tier::Quoted);
  book(InstrumentId{1});
  REQUIRE(engine->instruments().size() == 2);
  {
    NoAllocScope guard;
    list("SOLUSDT");
    tier(InstrumentId{2}, Tier::Quoted);
    book(InstrumentId{2});
    tier(InstrumentId{2}, Tier::Known);
    CHECK(guard.allocations_so_far() == 0);
  }
  CHECK(engine->instruments().size() == 3);
  CHECK(engine->stats().listings == 2);
  CHECK(engine->stats().orders_sent >= 2);
}

TEST_CASE("hotpath.noalloc: retiring an instrument and admitting it again") {
  InstrumentTable table;
  REQUIRE(table.add(spot("BTCUSDT")));
  REQUIRE(table.add(spot("ETHUSDT")));
  EngineConfig cfg;
  cfg.fees = FeeTable::from_bps(0, 0);
  cfg.risk.max_open_orders = 100;
  cfg.max_instruments = 4;
  SimClock clock{Timestamp{seconds(1'700'000'000).ns}};
  Sink transport;
  InlineFeed feed{1 << 20};
  Quoter strategy;
  using E = Engine<Quoter, SimClock, Sink, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy);
  engine->warm_up();
  engine->start();
  const auto drain = [&] {
    while (engine->step() > 0) {
    }
  };
  const auto retire_and_admit = [&](InstrumentId id) {
    auto& ctx = engine->context();
    CHECK(ctx.retire(id));
    clock.advance(milliseconds(300));
    drain();
    CHECK(ctx.tier(id) == Tier::Known);
    CHECK(ctx.admit(id, Tier::Quoted));
    ControlMsg m{};
    init_header(m, EventType::Control, id, VenueId{0});
    m.command = ControlCommand::Retire;
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
    drain();
    clock.advance(milliseconds(300));
    drain();
    CHECK(ctx.tier(id) == Tier::Known);
  };
  retire_and_admit(InstrumentId{0});  // warm
  {
    NoAllocScope guard;
    retire_and_admit(InstrumentId{1});
    CHECK(guard.allocations_so_far() == 0);
  }
  CHECK(engine->stats().retired == 4);
}

TEST_CASE("hotpath.noalloc: listing many spot instruments on a pool of accounts") {
  // Each listed spot instrument brings a base asset the balances have no row for, on the primary
  // and on every member of its pool: the rows the engine reserved at start must hold them all.
  InstrumentTable table;
  REQUIRE(table.add(spot("BTCUSDT")));
  EngineConfig cfg;
  cfg.fees = FeeTable::from_bps(0, 0);
  cfg.risk.max_open_orders = 100;
  cfg.max_instruments = 48;
  for (std::uint8_t m = 1; m < 4; ++m) REQUIRE(cfg.pools.add(VenueId{m}, VenueId{0}));
  SimClock clock{Timestamp{seconds(1'700'000'000).ns}};
  Sink transport;
  InlineFeed feed{1 << 20};
  Quoter strategy;
  using E = Engine<Quoter, SimClock, Sink, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy);
  engine->warm_up();
  engine->start();
  const auto list = [&](int k) {
    char sym[8] = {static_cast<char>('A' + (k / 26)),
                   static_cast<char>('A' + (k % 26)),
                   'Q',
                   'U',
                   'S',
                   'D',
                   'T',
                   '\0'};
    InstrumentListMsg m{};
    init_header(m, EventType::InstrumentList, InstrumentId{}, VenueId{0});
    m.inst = spot(sym);
    m.tier = Tier::Watched;
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
    while (engine->step() > 0) {
    }
  };
  list(0);  // warm
  {
    NoAllocScope guard;
    for (int k = 1; k < 47; ++k) list(k);
    CHECK(guard.allocations_so_far() == 0);
  }
  CHECK(engine->instruments().size() == 48);
  CHECK(engine->stats().listings == 47);
}
