// Succession without cancelling (docs/how-to/operations/hand-over-a-session.md): the engine of a
// session that hands its orders over (ControlCommand::HandOver) sends nothing new and leaves them
// resting, and the engine of the session after it adopts them at its first reconciliation
// (EngineConfig::adopt_venues) instead of cancelling them as unknown.
#include "test_support.hpp"

#include "fastmm/core/engine.hpp"

#include <memory>
#include <string>
#include <vector>

using namespace fastmm;

namespace {

Price px(const char* s) {
  return Price::from_decimal(s).value();
}
Qty qt(const char* s) {
  return Qty::from_decimal(s).value();
}

constexpr InstrumentId kA{0};  // venue 0
constexpr InstrumentId kB{1};  // venue 1
constexpr std::uint16_t kEpoch = 3;

InstrumentTable make_table() {
  InstrumentTable t;
  Instrument i{};
  i.symbol = "BTCUSDT";
  i.venue = VenueId{0};
  i.flags = Instrument::kEnabled;
  i.tick = px("0.01");
  i.lot = qt("0.001");
  i.min_qty = qt("0.001");
  REQUIRE(t.add(i));
  i.symbol = "ETHUSDT";
  i.venue = VenueId{1};
  REQUIRE(t.add(i));
  return t;
}

struct Transport {
  std::vector<std::vector<std::byte>> out;
  bool send(const EventHeader& m) noexcept {
    const auto* b = reinterpret_cast<const std::byte*>(&m);
    out.emplace_back(b, b + m.len);
    return true;
  }
  std::size_t send(std::span<const EventHeader* const> batch) noexcept {
    for (const EventHeader* m : batch) static_cast<void>(send(*m));
    return batch.size();
  }
  [[nodiscard]] bool supports_replace(VenueId) const noexcept { return false; }
  template <class M>
  [[nodiscard]] std::vector<M> all(EventType t) const {
    std::vector<M> v;
    for (const auto& m : out) {
      const auto* h = reinterpret_cast<const EventHeader*>(m.data());
      if (h->type == t) v.push_back(*reinterpret_cast<const M*>(h));
    }
    return v;
  }
  [[nodiscard]] std::vector<OutNewOrderMsg> news() const {
    return all<OutNewOrderMsg>(EventType::OutNewOrder);
  }
  [[nodiscard]] std::vector<OutCancelMsg> cancels() const {
    return all<OutCancelMsg>(EventType::OutCancel);
  }
};

// One bid and one ask of 0.010 at the touch whenever a book arrives.
struct Quoter {
  template <class Ctx, class Book>
  void on_book(Ctx& ctx, InstrumentId id, const Book& b) noexcept {
    if (!b.is_valid()) return;
    DesiredQuotes q;
    static_cast<void>(q.bids.push_back(Level{b.best_bid().price, qt("0.010")}));
    static_cast<void>(q.asks.push_back(Level{b.best_ask().price, qt("0.010")}));
    static_cast<void>(ctx.set_quotes(id, q));
  }
};
static_assert(verify_strategy<Quoter>());

struct Rig {
  using E = Engine<Quoter, SimClock, Transport, InlineFeed>;
  InstrumentTable table = make_table();
  SimClock clock{Timestamp{seconds(1000).ns}};
  Transport transport;
  InlineFeed feed{1 << 20};
  Quoter strategy;
  std::unique_ptr<E> engine;

  // Both venues wait for their first reconciliation; `adopt` adopts at venue 0's.
  explicit Rig(bool adopt, bool reduce_only = false) {
    EngineConfig cfg;
    cfg.reduce_only = reduce_only;
    cfg.risk.max_open_orders = 32;
    cfg.quotes.min_requote_interval = Duration{};
    cfg.session_epoch = kEpoch;
    cfg.await_reconcile = 0b11;
    cfg.adopt_venues = adopt ? 0b01 : 0;
    engine = std::make_unique<E>(cfg, table, clock, transport, feed, strategy);
    engine->warm_up();
    engine->start();
  }
  void drain() {
    while (engine->step() > 0) {
    }
  }
  template <class M>
  void push(M& m) {
    m.hdr.recv_ts = clock.now();
    REQUIRE(feed.push(m.hdr));
    drain();
  }
  struct Resting {
    ClientOrderId id;
    Side side;
    const char* price;
    const char* qty = "0.010";
    const char* cum = "0";
  };
  void reconcile(InstrumentId inst, VenueId venue, const std::vector<Resting>& orders) {
    ReconcileMsg m{};
    init_header(m, EventType::Reconcile, inst, venue);
    m.kind = ReconcileMsg::Kind::Begin;
    push(m);
    int n = 0;
    for (const Resting& r : orders) {
      m = ReconcileMsg{};
      init_header(m, EventType::Reconcile, inst, venue);
      m.kind = ReconcileMsg::Kind::OpenOrder;
      m.cl_ord_id = r.id;
      m.venue_order_id = std::to_string(++n).c_str();
      m.side = r.side;
      m.type = OrderType::PostOnly;
      m.price = px(r.price);
      m.orig_qty = qt(r.qty);
      m.cum_qty = qt(r.cum);
      push(m);
    }
    m = ReconcileMsg{};
    init_header(m, EventType::Reconcile, inst, venue);
    m.kind = ReconcileMsg::Kind::End;
    push(m);
  }
  void book(InstrumentId id, const char* bid, const char* ask) {
    std::byte* p = feed.reserve(BookDeltaMsg::size_for(1, 1));
    REQUIRE(p != nullptr);
    auto* d = reinterpret_cast<BookDeltaMsg*>(p);
    init_header(*d, EventType::BookSnapshot, id, table.get(id).venue, BookDeltaMsg::size_for(1, 1));
    d->hdr.flags |= EventHeader::kSnapshot;
    d->hdr.recv_ts = clock.now();
    d->bid_count = d->ask_count = 1;
    d->last_update_id = ++book_seq;
    d->levels()[0] = Level{px(bid), qt("5")};
    d->levels()[1] = Level{px(ask), qt("5")};
    feed.commit();
    drain();
  }
  std::uint64_t book_seq = 0;
  void ack_all() {
    for (const OutNewOrderMsg& n : transport.news()) {
      OrderAckMsg a{};
      init_header(a, EventType::OrderAck, n.hdr.instrument, n.hdr.venue);
      a.cl_ord_id = n.cl_ord_id;
      a.venue_order_id = std::to_string(n.cl_ord_id.value).c_str();
      push(a);
    }
  }
  void control(ControlCommand c, std::uint64_t arg) {
    ControlMsg m{};
    init_header(m, EventType::Control);
    m.command = c;
    m.arg = arg;
    push(m);
  }
};

const ClientOrderId kBid1 = make_cl_ord_id(kEpoch - 1, 10);
const ClientOrderId kBid2 = make_cl_ord_id(kEpoch - 1, 11);
const ClientOrderId kAsk1 = make_cl_ord_id(kEpoch - 1, 12);

}  // namespace

TEST_CASE("core.engine.succession: the first reconciliation adopts an earlier session's orders") {
  Rig r(/*adopt=*/true);
  r.book(kA, "99.50", "101.00");
  CHECK(r.transport.news().empty());  // nothing before the reconciliation
  r.reconcile(kA,
              VenueId{0},
              {{kBid1, Side::Buy, "99.00"},
               {kBid2, Side::Buy, "99.50", "0.014", "0.004"},
               {kAsk1, Side::Sell, "101.00"},
               {ClientOrderId{}, Side::Buy, "98.00"},               // not FastMM's
               {make_cl_ord_id(kEpoch, 99), Side::Buy, "97.00"}});  // this epoch: not left behind
  CHECK(r.engine->stats().orders_adopted == 3);
  CHECK(r.engine->oms().open_count() == 3);
  CHECK(r.engine->oms().stats().adopted == 3);
  // The two others are cancelled as before.
  REQUIRE(r.transport.cancels().size() == 2);
  CHECK(r.transport.cancels()[1].cl_ord_id == make_cl_ord_id(kEpoch, 99));
  CHECK(r.engine->succession() == 0);  // venue 1 has not reconciled yet

  // The ladder ranks them from the touch: the partly filled 99.50 is level 0.
  const Handle<Order> l0 = r.engine->quote_manager().slot_handle(kA, Side::Buy, 0);
  const Handle<Order> l1 = r.engine->quote_manager().slot_handle(kA, Side::Buy, 1);
  REQUIRE(l0.valid());
  REQUIRE(l1.valid());
  CHECK(r.engine->oms().get(l0).cl_ord_id == kBid2);
  CHECK(r.engine->oms().get(l0).cum_qty == qt("0.004"));
  CHECK(r.engine->oms().get(l0).state == OrderState::PartiallyFilled);
  CHECK(r.engine->oms().get(l1).cl_ord_id == kBid1);
  CHECK(r.engine->oms().get(l0).user_tag == QuoteManager::make_tag(Side::Buy, 0));
  CHECK(r.engine->oms().get(l0).type == OrderType::PostOnly);
  // An adopted order's cumulative quantity is no missed fill: the position is untouched.
  CHECK(r.engine->positions().get(kA).qty.is_zero());

  r.reconcile(kB, VenueId{1}, {});
  CHECK(r.engine->succession() == (kSuccessionSettled | 3));

  // The strategy's next quotes keep the orders at its prices and cancel the level it no longer
  // asks for; nothing is sent again for what rests.
  const std::size_t cancels = r.transport.cancels().size();
  r.book(kA, "99.50", "101.00");
  CHECK(r.transport.news().empty());
  REQUIRE(r.transport.cancels().size() == cancels + 1);
  CHECK(r.transport.cancels().back().cl_ord_id == kBid1);

  // A fill on an adopted order books the fill as for any order of the session.
  OrderFillMsg f{};
  init_header(f, EventType::OrderFill, kA, VenueId{0});
  f.cl_ord_id = kAsk1;
  f.side = Side::Sell;
  f.price = px("101.00");
  f.qty = qt("0.010");
  f.cum_qty = qt("0.010");
  f.exec_id = FixedString<40>("e1");
  r.push(f);
  CHECK(r.engine->positions().get(kA).qty == -qt("0.010"));
  CHECK(r.engine->oms().stats().unknown_ids == 2);  // the two cancelled at the reconciliation only
}

TEST_CASE(
    "core.engine.succession: without adopt_venues, and after the first reconciliation, "
    "they are cancelled") {
  Rig off(/*adopt=*/false);
  off.reconcile(kA, VenueId{0}, {{kBid1, Side::Buy, "99.00"}});
  CHECK(off.engine->stats().orders_adopted == 0);
  REQUIRE(off.transport.cancels().size() == 1);
  CHECK(off.transport.cancels()[0].cl_ord_id == kBid1);

  Rig on(/*adopt=*/true);
  on.reconcile(kB, VenueId{1}, {{kBid1, Side::Buy, "99.00"}});  // venue 1 does not adopt
  CHECK(on.transport.cancels().size() == 1);
  on.reconcile(kA, VenueId{0}, {{kBid2, Side::Buy, "99.00"}});
  CHECK(on.engine->stats().orders_adopted == 1);
  on.reconcile(kA, VenueId{0}, {{kBid2, Side::Buy, "99.00"}, {kAsk1, Side::Sell, "101.00"}});
  CHECK(on.engine->stats().orders_adopted == 1);  // a later reconciliation adopts nothing
  REQUIRE(on.transport.cancels().size() == 2);
  CHECK(on.transport.cancels()[1].cl_ord_id == kAsk1);
}

TEST_CASE("core.engine.succession: more orders than quote levels: the farthest is cancelled") {
  Rig r(/*adopt=*/true);
  std::vector<Rig::Resting> orders;
  const char* prices[] = {
      "90.00", "91.00", "92.00", "93.00", "94.00", "95.00", "96.00", "97.00", "98.00"};
  std::uint32_t seq = 1;
  for (const char* p : prices) orders.push_back({make_cl_ord_id(kEpoch - 1, seq++), Side::Buy, p});
  r.reconcile(kA, VenueId{0}, orders);
  CHECK(r.engine->stats().orders_adopted == 9);
  REQUIRE(r.transport.cancels().size() == 1);
  CHECK(r.transport.cancels()[0].cl_ord_id == make_cl_ord_id(kEpoch - 1, 1));  // 90.00
  CHECK(r.engine->oms().get(r.engine->quote_manager().slot_handle(kA, Side::Buy, 0)).price ==
        px("98.00"));
}

TEST_CASE("core.engine.succession: HandOver sends nothing new and keeps the kept venues' orders") {
  Rig r(/*adopt=*/false);
  r.reconcile(kA, VenueId{0}, {});
  r.reconcile(kB, VenueId{1}, {});
  CHECK(r.engine->succession() == kSuccessionSettled);
  r.book(kA, "99.50", "101.00");
  r.book(kB, "9.50", "10.10");
  REQUIRE(r.transport.news().size() == 4);
  r.ack_all();
  CHECK(r.engine->handover_settling() == kUnknownOpenOrders);

  r.control(ControlCommand::HandOver, 0b01);  // venue 0 keeps its orders
  CHECK(r.engine->handed_over());
  const std::vector<OutCancelMsg> cancels = r.transport.cancels();
  REQUIRE(cancels.size() == 2);
  for (const OutCancelMsg& c : cancels) CHECK(c.hdr.venue == VenueId{1});
  CHECK(r.engine->handover_settling() == 2);  // venue 1's two cancels are in flight

  // A new book asks for other prices: nothing moves.
  r.book(kA, "99.60", "100.90");
  CHECK(r.transport.news().size() == 4);
  CHECK(r.transport.cancels().size() == 2);
  CHECK(r.transport.all<OutReplaceMsg>(EventType::OutReplace).empty());
  const auto refused =
      r.engine->replace_order(r.transport.news()[0].cl_ord_id, px("99.40"), qt("0.010"));
  CHECK_FALSE(refused.has_value());

  // A reconciliation during the hand-over resumes nothing.
  const std::vector<OutNewOrderMsg> sent = r.transport.news();
  r.reconcile(
      kA,
      VenueId{0},
      {{sent[0].cl_ord_id, sent[0].side, "99.50"}, {sent[1].cl_ord_id, sent[1].side, "101.00"}});
  CHECK(r.transport.news().size() == 4);
  CHECK(r.engine->oms().open_count() == 4);
}

TEST_CASE("core.engine.succession: in reduce-only mode an adopted order that adds is cancelled") {
  Rig r(/*adopt=*/true, /*reduce_only=*/true);
  // Flat: both sides add.
  r.reconcile(kA, VenueId{0}, {{kBid1, Side::Buy, "99.00"}, {kAsk1, Side::Sell, "101.00"}});
  CHECK(r.engine->stats().orders_adopted == 2);
  const std::vector<OutCancelMsg> cancels = r.transport.cancels();
  REQUIRE(cancels.size() == 2);
  CHECK(cancels[0].cl_ord_id == kBid1);
  CHECK(cancels[1].cl_ord_id == kAsk1);
}
