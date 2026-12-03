// Succession on the engine thread allocates nothing: adopting an earlier session's orders at the
// first reconciliation (ranking them into the quote ladder), handing the orders over
// (ControlCommand::HandOver) and losing and regaining the sentinel's lease (ControlCommand::Lease).
#include "alloc_counter.hpp"
#include "test_support.hpp"

#include "fastmm/core/engine.hpp"
#include "fastmm/core/log.hpp"
#include "fastmm/strategies/basic_mm.hpp"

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

struct NullTransport {
  std::size_t sent = 0;
  bool send(const EventHeader&) noexcept {
    ++sent;
    return true;
  }
  std::size_t send(std::span<const EventHeader* const> b) noexcept {
    sent += b.size();
    return b.size();
  }
  bool supports_replace(VenueId) const noexcept { return false; }
};

}  // namespace

TEST_CASE("hotpath.noalloc: engine adopts orders, hands them over and loses its lease") {
  InstrumentTable table;
  Instrument inst{};
  inst.symbol = "BTCUSDT";
  inst.venue = VenueId{0};
  inst.flags = Instrument::kEnabled;
  inst.tick = px("0.01");
  inst.lot = qt("0.001");
  inst.min_qty = qt("0.001");
  REQUIRE(table.add(inst));
  SimClock clock{Timestamp{seconds(1000).ns}};
  NullTransport transport;
  InlineFeed feed{1 << 20};
  BasicMM strategy;
  REQUIRE_FALSE(strategy.configure(
      {{"half_spread_bps", "10"}, {"quote_qty", "0.01"}, {"max_inventory", "0.05"}}));
  constexpr std::uint16_t kEpoch = 3;
  EngineConfig cfg;
  cfg.risk.max_order_qty = qt("1");
  cfg.risk.max_position = qt("1");
  cfg.risk.max_open_orders = 64;
  cfg.quotes.min_requote_interval = Duration{};
  cfg.session_epoch = kEpoch;
  cfg.await_reconcile = 1;
  cfg.adopt_venues = 1;
  using E = Engine<BasicMM, SimClock, NullTransport, InlineFeed>;
  auto engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy);
  engine->warm_up();
  engine->start();
  FASTMM_LOG_INFO("noalloc succession: the thread's log ring is attached before the scope");

  auto push_reconcile = [&](ReconcileMsg::Kind kind, ClientOrderId id, Side side, const char* p) {
    ReconcileMsg m{};
    init_header(m, EventType::Reconcile, InstrumentId{0}, VenueId{0});
    m.kind = kind;
    m.cl_ord_id = id;
    m.venue_order_id = "1";
    m.side = side;
    m.type = OrderType::PostOnly;
    if (p != nullptr) {
      m.price = px(p);
      m.orig_qty = qt("0.010");
    }
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  auto push_control = [&](ControlCommand c, std::uint64_t arg) {
    ControlMsg m{};
    init_header(m, EventType::Control);
    m.command = c;
    m.arg = arg;
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
  };
  auto push_book = [&](const char* bid, const char* ask, std::uint64_t seq) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(
        *d, EventType::BookSnapshot, InstrumentId{0}, VenueId{0}, BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
  };

  // More resting orders a side than the ladder has levels: each one ranks the ladder again, and
  // the farthest is cancelled.
  push_reconcile(ReconcileMsg::Kind::Begin, ClientOrderId{}, Side::Buy, nullptr);
  const char* bids[] = {
      "95.00", "99.00", "96.00", "98.00", "94.00", "97.00", "93.00", "92.00", "91.00", "90.00"};
  const char* asks[] = {"105.00",
                        "101.00",
                        "104.00",
                        "102.00",
                        "103.00",
                        "106.00",
                        "107.00",
                        "108.00",
                        "109.00",
                        "110.00"};
  std::uint32_t seq = 1;
  for (const char* b : bids)
    push_reconcile(ReconcileMsg::Kind::OpenOrder, make_cl_ord_id(kEpoch - 1, seq++), Side::Buy, b);
  for (const char* a : asks)
    push_reconcile(ReconcileMsg::Kind::OpenOrder, make_cl_ord_id(kEpoch - 1, seq++), Side::Sell, a);
  push_reconcile(ReconcileMsg::Kind::End, ClientOrderId{}, Side::Buy, nullptr);
  push_book("99.50", "100.50", 1);
  push_control(ControlCommand::Lease, 0);
  push_control(ControlCommand::Lease, 1);
  push_book("99.60", "100.40", 2);
  push_control(ControlCommand::HandOver, 1);
  push_book("99.70", "100.30", 3);
  {
    NoAllocScope guard(true);
    std::size_t n = 0;
    while (engine->step() > 0) ++n;
    CHECK(n > 0);
  }
  CHECK(engine->stats().orders_adopted == 20);
  CHECK(engine->succession() != 0);
  CHECK(engine->lease_lost() == false);
  CHECK(engine->handed_over());
  CHECK(transport.sent > 0);
}
