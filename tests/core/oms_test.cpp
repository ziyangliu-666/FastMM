#include "fastmm/core/oms.hpp"

#include "test_support.hpp"

#include "fastmm/core/session_state.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace fastmm;
using fastmm::test::tmp_dir;

namespace {
Price px(std::int64_t v) {
  return Price::from_int(v);
}
Qty qt(std::int64_t v) {
  return Qty::from_int(v);
}

NewOrderRequest req(Side s, std::int64_t p, std::int64_t q, InstrumentId inst = InstrumentId{0}) {
  NewOrderRequest r{};
  r.instrument = inst;
  r.venue = VenueId{0};
  r.side = s;
  r.price = px(p);
  r.qty = qt(q);
  return r;
}
OrderAckMsg ack(ClientOrderId id, const char* voi = "V1") {
  OrderAckMsg m{};
  init_header(m, EventType::OrderAck);
  m.cl_ord_id = id;
  m.venue_order_id = voi;
  return m;
}
OrderRejectMsg reject(ClientOrderId id, RejectReason r = RejectReason::VenueReject) {
  OrderRejectMsg m{};
  init_header(m, EventType::OrderReject);
  m.cl_ord_id = id;
  m.reason = r;
  return m;
}
OrderCancelAckMsg cancel_ack(ClientOrderId id, std::int64_t cum = 0) {
  OrderCancelAckMsg m{};
  init_header(m, EventType::OrderCancelAck);
  m.cl_ord_id = id;
  m.cum_qty = qt(cum);
  return m;
}
OrderCancelRejectMsg cancel_reject(ClientOrderId id, RejectReason r = RejectReason::VenueReject) {
  OrderCancelRejectMsg m{};
  init_header(m, EventType::OrderCancelReject);
  m.cl_ord_id = id;
  m.reason = r;
  return m;
}
OrderFillMsg fill(
    ClientOrderId id, std::int64_t p, std::int64_t q, std::int64_t cum, const char* exec) {
  OrderFillMsg m{};
  init_header(m, EventType::OrderFill);
  m.cl_ord_id = id;
  m.price = px(p);
  m.qty = qt(q);
  m.cum_qty = qt(cum);
  m.exec_id = exec;
  return m;
}
OrderExpiredMsg expired(ClientOrderId id) {
  OrderExpiredMsg m{};
  init_header(m, EventType::OrderExpired);
  m.cl_ord_id = id;
  return m;
}
}  // namespace

TEST_CASE("core.oms: cl_ord_id generation and session epoch store") {
  const auto path = (tmp_dir() / "epoch.txt").string();
  std::filesystem::remove(path);
  const auto e1 = SessionEpochStore::next_epoch(path);
  const auto e2 = SessionEpochStore::next_epoch(path);
  REQUIRE(e1.has_value());
  REQUIRE(e2.has_value());
  CHECK(*e1 == 1);
  CHECK(*e2 == 2);
  Oms oms(*e2);
  const ClientOrderId a = oms.next_cl_ord_id();
  const ClientOrderId b = oms.next_cl_ord_id();
  CHECK(cl_ord_id_epoch(a) == 2);
  CHECK(cl_ord_id_seq(a) == 1);
  CHECK(cl_ord_id_seq(b) == 2);
  CHECK(a != b);
  CHECK(encode_cl_ord_id(a).view() == "fm000200000001");
}

TEST_CASE("core.oms: happy path new -> ack -> partial fill -> fill") {
  Oms oms;
  const ClientOrderId id = oms.next_cl_ord_id();
  auto h = oms.submit(req(Side::Buy, 100, 10), id, Timestamp{1});
  REQUIRE(h);
  CHECK(oms.get(*h).state == OrderState::PendingNew);
  CHECK(oms.open_count() == 1);
  CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == qt(10));
  CHECK(oms.best_own_px(InstrumentId{0}, Side::Buy) == px(100));
  CHECK(oms.submit(req(Side::Buy, 100, 1), id, Timestamp{1}).error() == RejectReason::DuplicateId);

  auto u = oms.on_ack(ack(id));
  CHECK(u.changed);
  CHECK(u.prev == OrderState::PendingNew);
  CHECK(u.order.state == OrderState::Live);
  CHECK(u.order.venue_order_id == "V1");
  // duplicate ack ignored
  u = oms.on_ack(ack(id));
  CHECK(u.action == OmsAction::Ignored);
  CHECK_FALSE(u.changed);

  u = oms.on_fill(fill(id, 100, 4, 4, "e1"));
  CHECK(u.order.state == OrderState::PartiallyFilled);
  CHECK(u.order.cum_qty == qt(4));
  CHECK(u.fill_qty == qt(4));
  CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == qt(6));
  // duplicate exec id
  u = oms.on_fill(fill(id, 100, 4, 4, "e1"));
  CHECK(u.action == OmsAction::Duplicate);
  CHECK(oms.stats().duplicates == 1);
  u = oms.on_fill(fill(id, 100, 6, 10, "e2"));
  CHECK(u.terminal);
  CHECK(u.order.state == OrderState::Filled);
  CHECK_FALSE(u.handle.valid());
  CHECK(oms.open_count() == 0);
  CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == Qty{});
  CHECK(oms.best_own_px(InstrumentId{0}, Side::Buy) == Price{});
  CHECK(oms.classify(id) == OrderClass::RecentlyTerminal);
  CHECK(oms.classify(ClientOrderId{999}) == OrderClass::Unknown);
  CHECK(oms.stats().filled == 1);
  CHECK(oms.stats().fills == 2);
}

TEST_CASE("core.oms: transition table and races") {
  Oms oms;
  const InstrumentId inst{0};

  SUBCASE("reject terminates a pending new") {
    const ClientOrderId id = oms.next_cl_ord_id();
    auto h = *oms.submit(req(Side::Sell, 100, 1), id, {});
    auto u = oms.on_reject(reject(id, RejectReason::PostOnlyWouldCross));
    CHECK(u.terminal);
    CHECK(u.order.state == OrderState::Rejected);
    CHECK(u.order.reject_reason == RejectReason::PostOnlyWouldCross);
    CHECK_FALSE(oms.is_live(h));
    CHECK(oms.stats().rejected == 1);
  }
  SUBCASE("cancel request only from working states") {
    const ClientOrderId id = oms.next_cl_ord_id();
    auto h = *oms.submit(req(Side::Sell, 100, 1), id, {});
    CHECK(oms.request_cancel(h).error() == RejectReason::InvalidState);  // PendingNew
    oms.on_ack(ack(id));
    CHECK(oms.request_cancel(h));
    CHECK(oms.get(h).state == OrderState::PendingCancel);
    CHECK(oms.request_cancel(h).error() == RejectReason::InvalidState);  // already pending
    auto u = oms.on_cancel_ack(cancel_ack(id));
    CHECK(u.order.state == OrderState::Canceled);
    CHECK_FALSE(u.order.has(Order::kUnsolicitedCancel));
    CHECK(oms.request_cancel(h).error() == RejectReason::UnknownOrder);
  }
  SUBCASE("unsolicited cancel") {
    const ClientOrderId id = oms.next_cl_ord_id();
    static_cast<void>(oms.submit(req(Side::Sell, 100, 1), id, {}));
    oms.on_ack(ack(id));
    auto u = oms.on_cancel_ack(cancel_ack(id));
    CHECK(u.terminal);
    CHECK(u.order.has(Order::kUnsolicitedCancel));
    CHECK(oms.stats().unsolicited_cancels == 1);
  }
  SUBCASE("fill after cancel ack is a late fill") {
    const ClientOrderId id = oms.next_cl_ord_id();
    static_cast<void>(oms.submit(req(Side::Sell, 100, 5, InstrumentId{3}), id, {}));
    oms.on_ack(ack(id));
    oms.on_cancel_ack(cancel_ack(id));
    auto u = oms.on_fill(fill(id, 100, 2, 2, "x1"));
    CHECK(u.action == OmsAction::LateFill);
    CHECK(u.known);
    CHECK(u.fill_qty == qt(2));
    CHECK(oms.stats().late_fills == 1);
    // The order is gone, but the terminal record still says what the fill was for.
    CHECK_FALSE(u.handle.valid());
    CHECK(u.order.cl_ord_id == id);
    CHECK(u.order.instrument == InstrumentId{3});
    CHECK(u.order.side == Side::Sell);
    CHECK(u.order.state == OrderState::Canceled);
  }
  SUBCASE("cancel reject after fill is ignored; cancel reject restores state; >3 -> reconcile") {
    const ClientOrderId id = oms.next_cl_ord_id();
    auto h = *oms.submit(req(Side::Sell, 100, 5), id, {});
    oms.on_ack(ack(id));
    oms.on_fill(fill(id, 100, 2, 2, "f1"));
    REQUIRE(oms.request_cancel(h));
    for (int i = 1; i <= 4; ++i) {
      auto u = oms.on_cancel_reject(cancel_reject(id));
      CHECK(u.order.state == OrderState::PartiallyFilled);
      CHECK(u.order.cancel_attempts == i);
      CHECK(u.action == (i > 3 ? OmsAction::ReconcileNeeded : OmsAction::None));
      REQUIRE(oms.request_cancel(h));
    }
    oms.on_fill(fill(id, 100, 3, 5, "f2"));  // filled while cancel pending
    auto u = oms.on_cancel_reject(cancel_reject(id));
    CHECK(u.action == OmsAction::Ignored);
    CHECK_FALSE(u.handle.valid());
  }
  SUBCASE("cancel reject with unknown-order means it is gone") {
    const ClientOrderId id = oms.next_cl_ord_id();
    auto h = *oms.submit(req(Side::Sell, 100, 5), id, {});
    oms.on_ack(ack(id));
    REQUIRE(oms.request_cancel(h));
    auto u = oms.on_cancel_reject(cancel_reject(id, RejectReason::VenueUnknownOrder));
    CHECK(u.terminal);
    CHECK(u.order.state == OrderState::Canceled);
  }
  SUBCASE("ack for unknown id -> cancel it; unknown fill flagged") {
    auto u = oms.on_ack(ack(ClientOrderId{0xABC}));
    CHECK(u.action == OmsAction::CancelUnknown);
    CHECK_FALSE(u.known);
    CHECK(oms.stats().unknown_ids == 1);
    u = oms.on_fill(fill(ClientOrderId{0xABC}, 1, 1, 1, "u1"));
    CHECK(u.action == OmsAction::UnknownFill);
    CHECK(oms.on_reject(reject(ClientOrderId{0xABC})).action == OmsAction::Ignored);
    CHECK(oms.on_cancel_ack(cancel_ack(ClientOrderId{0xABC})).action == OmsAction::Ignored);
    CHECK(oms.on_expired(expired(ClientOrderId{0xABC})).action == OmsAction::Ignored);
  }
  SUBCASE("expired") {
    const ClientOrderId id = oms.next_cl_ord_id();
    static_cast<void>(oms.submit(req(Side::Sell, 100, 5), id, {}));
    oms.on_ack(ack(id));
    auto u = oms.on_expired(expired(id));
    CHECK(u.order.state == OrderState::Expired);
    CHECK(oms.stats().expired == 1);
  }
  SUBCASE("fill while pending cancel keeps pending; fill of pending new (ack lost)") {
    const ClientOrderId id = oms.next_cl_ord_id();
    auto h = *oms.submit(req(Side::Sell, 100, 5), id, {});
    oms.on_ack(ack(id));
    REQUIRE(oms.request_cancel(h));
    auto u = oms.on_fill(fill(id, 100, 1, 1, "p1"));
    CHECK(u.order.state == OrderState::PendingCancel);
    const ClientOrderId id2 = oms.next_cl_ord_id();
    static_cast<void>(oms.submit(req(Side::Sell, 100, 5), id2, {}));
    u = oms.on_fill(fill(id2, 100, 1, 1, "p2"));
    CHECK(u.order.state == OrderState::PartiallyFilled);
    // fill with cum going backwards is clamped, over-fill clamped to qty
    u = oms.on_fill(fill(id2, 100, 1, 0, "p3"));
    CHECK(u.order.cum_qty == qt(2));
    u = oms.on_fill(fill(id2, 100, 100, 100, "p4"));
    CHECK(u.order.state == OrderState::Filled);
    CHECK(u.order.cum_qty == qt(5));
  }
  SUBCASE("replace with a new id: ack, reject, cancel-then-new leg") {
    const ClientOrderId id = oms.next_cl_ord_id();
    auto h = *oms.submit(req(Side::Buy, 100, 5), id, {});
    oms.on_ack(ack(id));
    oms.on_fill(fill(id, 100, 1, 1, "r0"));
    const ClientOrderId nid = oms.next_cl_ord_id();
    CHECK(oms.request_replace(h, nid, px(101), qt(7)));
    CHECK(oms.get(h).state == OrderState::PendingReplace);
    CHECK(oms.find(nid) == h);
    CHECK(oms.request_replace(h, oms.next_cl_ord_id(), px(1), qt(1)).error() ==
          RejectReason::InvalidState);
    // Binance-style: old leg cancelled first, then the new leg acked
    auto u = oms.on_cancel_ack(cancel_ack(id, 1));
    CHECK_FALSE(u.terminal);
    CHECK(oms.get(h).state == OrderState::PendingReplace);
    u = oms.on_ack(ack(nid, "V2"));
    CHECK(u.order.state == OrderState::Live);
    CHECK(u.order.cl_ord_id == nid);
    CHECK(u.order.price == px(101));
    CHECK(u.order.qty == qt(7));
    CHECK(u.order.cum_qty == Qty{});  // new venue order
    CHECK(u.order.venue_order_id == "V2");
    CHECK_FALSE(oms.find(id).valid());
    CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == qt(7));
    CHECK(oms.best_own_px(InstrumentId{0}, Side::Buy) == px(101));
    // replace rejected without the old leg cancelled: order keeps working unchanged
    const ClientOrderId nid2 = oms.next_cl_ord_id();
    CHECK(oms.request_replace(h, nid2, px(102), qt(9)));
    u = oms.on_reject(reject(nid2));
    CHECK(u.order.state == OrderState::Live);
    CHECK(u.order.price == px(101));
    CHECK_FALSE(oms.find(nid2).valid());
    // replace rejected after the old leg was cancelled: order is gone
    const ClientOrderId nid3 = oms.next_cl_ord_id();
    CHECK(oms.request_replace(h, nid3, px(102), qt(9)));
    oms.on_cancel_ack(cancel_ack(nid));
    u = oms.on_reject(reject(nid3));
    CHECK(u.terminal);
    CHECK(u.order.state == OrderState::Canceled);
    CHECK(oms.open_count() == 0);
  }
  SUBCASE("a duplicate ack for the original id does not complete a replace to a new id") {
    // Binance acks a new order twice (WS API response and user-stream NEW). A requote between the
    // two made the second ack look like the replace's ack: the replace was applied unconfirmed,
    // the new id stayed mapped after the order ended, and the new leg's ack then read a freed slot.
    const ClientOrderId id = oms.next_cl_ord_id();
    auto h = *oms.submit(req(Side::Buy, 100, 5), id, {});
    oms.on_ack(ack(id, "V1"));
    const ClientOrderId nid = oms.next_cl_ord_id();
    REQUIRE(oms.request_replace(h, nid, px(101), qt(7)));
    auto u = oms.on_ack(ack(id, "V1"));  // the duplicate
    CHECK(u.action == OmsAction::Ignored);
    CHECK(oms.get(h).state == OrderState::PendingReplace);
    CHECK(oms.get(h).cl_ord_id == id);
    CHECK(oms.get(h).price == px(100));
    u = oms.on_cancel_ack(cancel_ack(id));  // old leg
    CHECK_FALSE(u.terminal);
    u = oms.on_ack(ack(nid, "V2"));  // new leg
    CHECK(u.order.state == OrderState::Live);
    CHECK(u.order.cl_ord_id == nid);
    CHECK(u.order.price == px(101));
    CHECK_FALSE(oms.find(id).valid());
    REQUIRE(oms.request_cancel(h));
    u = oms.on_cancel_ack(cancel_ack(nid));
    CHECK(u.terminal);
    CHECK_FALSE(oms.find(nid).valid());
    CHECK(oms.open_count() == 0);
  }
  SUBCASE("in-place amend keeps the id and cum qty") {
    const ClientOrderId id = oms.next_cl_ord_id();
    auto h = *oms.submit(req(Side::Buy, 100, 5), id, {});
    oms.on_ack(ack(id));
    oms.on_fill(fill(id, 100, 2, 2, "a0"));
    CHECK(oms.request_replace(h, id, px(99), qt(6)));
    auto u = oms.on_ack(ack(id));
    CHECK(u.order.state == OrderState::PartiallyFilled);
    CHECK(u.order.cum_qty == qt(2));
    CHECK(u.order.qty == qt(6));
    CHECK(u.order.price == px(99));
    CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == qt(4));
  }
  SUBCASE("an amend-in-place ack under a new id keeps the fills, a cancel-replace ack does not") {
    // Binance Spot order.amend.keepPriority gives the resting order a new client id but leaves
    // the venue order, its queue position and everything it has filled alone. Zeroing cum_qty
    // there would double the leaves quantity the engine thinks is working.
    const ClientOrderId id = oms.next_cl_ord_id();
    auto h = *oms.submit(req(Side::Buy, 100, 5), id, {});
    oms.on_ack(ack(id, "V1"));
    oms.on_fill(fill(id, 100, 2, 2, "a0"));
    const ClientOrderId amended = oms.next_cl_ord_id();
    REQUIRE(oms.request_replace(h, amended, px(100), qt(4)));
    OrderAckMsg a = ack(amended, "V1");  // same venue order id: it is the same order
    a.flags = OrderAckMsg::kAmendedInPlace;
    auto u = oms.on_ack(a);
    CHECK(u.order.cl_ord_id == amended);
    CHECK(u.replaced_cl_ord_id == id);
    CHECK(u.order.state == OrderState::PartiallyFilled);
    CHECK(u.order.cum_qty == qt(2));
    CHECK(u.order.qty == qt(4));
    CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == qt(2));
    CHECK_FALSE(oms.find(id).valid());

    // Without the flag the same sequence is a cancel-replace: a different venue order that has
    // filled nothing yet.
    const ClientOrderId replaced = oms.next_cl_ord_id();
    REQUIRE(oms.request_replace(h, replaced, px(100), qt(4)));
    u = oms.on_ack(ack(replaced, "V2"));
    CHECK(u.order.state == OrderState::Live);
    CHECK(u.order.cum_qty.is_zero());
    CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == qt(4));
  }
  SUBCASE("best own price tracking across instruments and sides") {
    auto h1 = *oms.submit(req(Side::Buy, 100, 1), oms.next_cl_ord_id(), {});
    auto h2 = *oms.submit(req(Side::Buy, 101, 1), oms.next_cl_ord_id(), {});
    static_cast<void>(oms.submit(req(Side::Sell, 105, 1), oms.next_cl_ord_id(), {}));
    static_cast<void>(
        oms.submit(req(Side::Sell, 104, 1, InstrumentId{1}), oms.next_cl_ord_id(), {}));
    CHECK(oms.best_own_px(inst, Side::Buy) == px(101));
    CHECK(oms.best_own_px(inst, Side::Sell) == px(105));
    CHECK(oms.best_own_px(InstrumentId{1}, Side::Sell) == px(104));
    CHECK(oms.open_count(inst) == 3);
    const ClientOrderId id2 = oms.get(h2).cl_ord_id;
    oms.on_ack(ack(id2));
    oms.on_cancel_ack(cancel_ack(id2));
    CHECK(oms.best_own_px(inst, Side::Buy) == px(100));
    static_cast<void>(h1);
    std::vector<std::uint32_t> order;
    oms.for_each_open_order([&](Handle<Order> h, const Order&) { order.push_back(h.idx); });
    CHECK(order.size() == 3);
    CHECK(std::is_sorted(order.begin(), order.end()));
    int n = 0;
    oms.for_each_open_order(inst, [&](Handle<Order>, const Order&) { ++n; });
    CHECK(n == 2);
  }
}

TEST_CASE("core.oms: best own price stays the best open price through random terminations") {
  Oms oms;
  std::mt19937_64 rng(5);
  std::vector<ClientOrderId> ids;
  const auto check_best = [&] {
    for (std::uint32_t inst = 0; inst < 3; ++inst) {
      for (const Side side : {Side::Buy, Side::Sell}) {
        Price best{};
        oms.for_each_open_order([&](Handle<Order>, const Order& o) {
          if (o.instrument.value != inst || o.side != side) return;
          if (best.is_zero() || better(side, o.price, best)) best = o.price;
        });
        REQUIRE(oms.best_own_px(InstrumentId{inst}, side) == best);
      }
    }
  };
  for (int step = 0; step < 20'000; ++step) {
    if (ids.empty() || (rng() % 3 != 0 && oms.open_count() < 300)) {
      const ClientOrderId id = oms.next_cl_ord_id();
      const auto h = oms.submit(req(rng() % 2 == 0 ? Side::Buy : Side::Sell,
                                    static_cast<std::int64_t>(90 + rng() % 20),
                                    1,
                                    InstrumentId{static_cast<std::uint32_t>(rng() % 3)}),
                                id,
                                Timestamp{1});
      REQUIRE(h);
      ids.push_back(id);
    } else {
      const std::size_t k = rng() % ids.size();
      const ClientOrderId id = ids[k];
      ids[k] = ids.back();
      ids.pop_back();
      static_cast<void>(oms.on_reject(reject(id)));
    }
    check_best();
  }
}

// The terminal records are found through an index: an id the OMS never had (another client's
// order on a shared account) costs one probe whether the ring holds no record or 4096. It
// walked the ring before, 4096 records for every such ack, cancel or fill.
TEST_CASE("core.oms: recently-terminal lookups cost the same with the ring full") {
  Oms oms;
  std::vector<ClientOrderId> ended;
  auto lookups = [&] {
    std::size_t n = 0;
    for (std::uint32_t k = 0; k < 20000; ++k)
      n += oms.classify(make_cl_ord_id(9, 1'000'000 + k)) == OrderClass::Unknown ? 1U : 0U;
    return n;
  };
  auto best = [&] {
    double t = 1e9;
    for (int r = 0; r < 5; ++r) {
      const auto t0 = std::chrono::steady_clock::now();
      CHECK(lookups() == 20000);
      t = std::min(t, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }
    return t;
  };
  const double empty = best();
  for (std::size_t i = 0; i < kRecentlyTerminal + 100; ++i) {
    const ClientOrderId id = oms.next_cl_ord_id();
    ended.push_back(id);
    static_cast<void>(oms.submit(req(Side::Buy, 1, 1), id, {}));
    oms.on_reject(reject(id));
  }
  const double full = best();
  CAPTURE(empty);
  CAPTURE(full);
  CHECK(full < 8 * empty);
  // The ring keeps exactly the newest kRecentlyTerminal.
  CHECK(oms.classify(ended[99]) == OrderClass::Unknown);
  CHECK(oms.classify(ended[100]) == OrderClass::RecentlyTerminal);
  CHECK(oms.classify(ended.back()) == OrderClass::RecentlyTerminal);
}

TEST_CASE("core.oms: recently-terminal ring evicts oldest") {
  Oms oms;
  ClientOrderId first{};
  for (std::size_t i = 0; i < kRecentlyTerminal + 10; ++i) {
    const ClientOrderId id = oms.next_cl_ord_id();
    if (i == 0) first = id;
    static_cast<void>(oms.submit(req(Side::Buy, 1, 1), id, {}));
    oms.on_reject(reject(id));
  }
  CHECK(oms.classify(first) == OrderClass::Unknown);
  CHECK(oms.classify(make_cl_ord_id(1, kRecentlyTerminal + 10)) == OrderClass::RecentlyTerminal);
  // exec dedupe ring evicts too: the first exec id becomes acceptable again
  const ClientOrderId id = oms.next_cl_ord_id();
  static_cast<void>(oms.submit(req(Side::Buy, 1, 1000000), id, {}));
  oms.on_ack(ack(id));
  CHECK(oms.on_fill(fill(id, 1, 1, 0, "first")).action == OmsAction::None);
  for (std::size_t i = 0; i < kExecMemory; ++i) {
    oms.on_fill(fill(id, 1, 1, 0, ("e" + std::to_string(i)).c_str()));
  }
  CHECK(oms.on_fill(fill(id, 1, 1, 0, "first")).action == OmsAction::None);
}

// One map holds every id: an open order's (its own and a pending replace's) and a recently terminal
// order's, whose entry names the order's newest record from the moment it ends.
TEST_CASE("core.oms: an id names its open order, then its newest terminal record") {
  Oms oms;
  SUBCASE("an id ended, reused and ended again names the newer record") {
    const ClientOrderId id = oms.next_cl_ord_id();
    static_cast<void>(oms.submit(req(Side::Buy, 100, 1), id, {}));
    oms.on_reject(reject(id));
    CHECK(oms.classify(id) == OrderClass::RecentlyTerminal);
    REQUIRE(oms.submit(req(Side::Sell, 101, 2), id, {}));
    CHECK(oms.classify(id) == OrderClass::Open);
    CHECK(oms.submit(req(Side::Sell, 101, 2), id, {}).error() == RejectReason::DuplicateId);
    oms.on_ack(ack(id));
    oms.on_cancel_ack(cancel_ack(id));
    // The first record leaves the ring; the id still names the second.
    for (std::size_t i = 0; i + 1 < kRecentlyTerminal; ++i) {
      const ClientOrderId other = oms.next_cl_ord_id();
      static_cast<void>(oms.submit(req(Side::Buy, 1, 1), other, {}));
      oms.on_reject(reject(other));
    }
    CHECK(oms.classify(id) == OrderClass::RecentlyTerminal);
    const OmsUpdate u = oms.on_fill(fill(id, 101, 2, 2, "late"));
    CHECK(u.action == OmsAction::LateFill);
    CHECK(u.order.side == Side::Sell);
    CHECK(u.order.qty == qt(2));
    // The second leaves too.
    const ClientOrderId last = oms.next_cl_ord_id();
    static_cast<void>(oms.submit(req(Side::Buy, 1, 1), last, {}));
    oms.on_reject(reject(last));
    CHECK(oms.classify(id) == OrderClass::Unknown);
  }
  SUBCASE("a cancel-replace: the old id leaves, the new one names the order") {
    const ClientOrderId id = oms.next_cl_ord_id();
    const auto h = oms.submit(req(Side::Buy, 100, 1), id, {});
    oms.on_ack(ack(id));
    const ClientOrderId next = oms.next_cl_ord_id();
    REQUIRE(oms.request_replace(*h, next, px(99), qt(1)));
    CHECK(oms.find(id) == *h);
    CHECK(oms.find(next) == *h);
    oms.on_ack(ack(next, "V2"));
    CHECK(oms.classify(id) == OrderClass::Unknown);
    CHECK(oms.find(next) == *h);
    oms.on_cancel_ack(cancel_ack(next));
    CHECK(oms.classify(next) == OrderClass::RecentlyTerminal);
    CHECK(!oms.find(next).valid());
  }
  SUBCASE("a full ring, a full pool and a replace in flight on every order fit") {
    for (std::size_t i = 0; i < kRecentlyTerminal; ++i) {
      const ClientOrderId other = oms.next_cl_ord_id();
      static_cast<void>(oms.submit(req(Side::Buy, 1, 1), other, {}));
      oms.on_reject(reject(other));
    }
    std::vector<Handle<Order>> open;
    for (std::size_t i = 0; i < kDefaultOrderSlots; ++i) {
      const ClientOrderId id = oms.next_cl_ord_id();
      const auto h = oms.submit(req(Side::Buy, 1, 1), id, {});
      REQUIRE(h);
      oms.on_ack(ack(id));
      open.push_back(*h);
    }
    for (const Handle<Order> h : open)
      REQUIRE(oms.request_replace(h, oms.next_cl_ord_id(), px(2), qt(1)));
  }
}

TEST_CASE("core.oms: pool exhaustion") {
  Oms oms;
  CHECK(oms.order_slots() == kDefaultOrderSlots);
  for (std::size_t i = 0; i < kDefaultOrderSlots; ++i)
    REQUIRE(oms.submit(req(Side::Buy, 1, 1), oms.next_cl_ord_id(), {}));
  CHECK(oms.submit(req(Side::Buy, 1, 1), oms.next_cl_ord_id(), {}).error() ==
        RejectReason::PoolExhausted);
}

// [engine] order_slots sizes the pool, the id map and the per-order tables at construction.
TEST_CASE("core.oms: order slots are set at start-up") {
  SUBCASE("fewer") {
    Oms oms(1, kMaxSeq, 100);
    CHECK(oms.order_slots() == 100);
    for (std::size_t i = 0; i < 100; ++i)
      REQUIRE(oms.submit(req(Side::Buy, 1, 1), oms.next_cl_ord_id(), {}));
    CHECK(oms.submit(req(Side::Buy, 1, 1), oms.next_cl_ord_id(), {}).error() ==
          RejectReason::PoolExhausted);
  }
  SUBCASE("more: every order acked, replaced and found again by instrument") {
    constexpr std::size_t kSlots = 3 * kDefaultOrderSlots;
    Oms oms(1, kMaxSeq, kSlots);
    std::vector<Handle<Order>> open;
    for (std::size_t i = 0; i < kSlots; ++i) {
      const ClientOrderId id = oms.next_cl_ord_id();
      const auto h = oms.submit(req(Side::Buy, 1, 1), id, {});
      REQUIRE(h);
      oms.on_ack(ack(id));
      open.push_back(*h);
    }
    CHECK(oms.submit(req(Side::Buy, 1, 1), oms.next_cl_ord_id(), {}).error() ==
          RejectReason::PoolExhausted);
    for (const Handle<Order> h : open)
      REQUIRE(oms.request_replace(h, oms.next_cl_ord_id(), px(2), qt(1)));
    std::size_t seen = 0;
    oms.for_each_open_order(InstrumentId{0}, [&](Handle<Order>, const Order&) { ++seen; });
    CHECK(seen == kSlots);
    CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == qt(static_cast<std::int64_t>(kSlots)));
  }
  SUBCASE("clamped to the limits") {
    CHECK(Oms(1, kMaxSeq, 1).order_slots() == kMinOrderSlots);
  }
}

// Before the fix a cum_qty jump reported by a cancel ack, an expiry or a reconciliation snapshot
// only moved the OMS counters: the fills behind it were never booked into the position.
TEST_CASE("core.oms: a cum_qty jump is reported as a missed fill") {
  SUBCASE("cancel ack") {
    Oms oms;
    const ClientOrderId id = oms.next_cl_ord_id();
    static_cast<void>(oms.submit(req(Side::Buy, 100, 5), id, {}));
    oms.on_ack(ack(id));
    const OmsUpdate u = oms.on_cancel_ack(cancel_ack(id, 2));
    CHECK(u.missed_qty == qt(2));
    CHECK(u.order.state == OrderState::Canceled);
    CHECK(oms.stats().missed_fills == 1);
    CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == Qty{});
  }
  SUBCASE("a cancel ack for an order that filled completely ends it as Filled") {
    Oms oms;
    const ClientOrderId id = oms.next_cl_ord_id();
    static_cast<void>(oms.submit(req(Side::Buy, 100, 5), id, {}));
    oms.on_ack(ack(id));
    const OmsUpdate u = oms.on_cancel_ack(cancel_ack(id, 5));
    CHECK(u.missed_qty == qt(5));
    CHECK(u.order.state == OrderState::Filled);
    CHECK(oms.stats().canceled == 0);
    CHECK(oms.stats().filled == 1);
  }
  SUBCASE("expiry") {
    Oms oms;
    const ClientOrderId id = oms.next_cl_ord_id();
    static_cast<void>(oms.submit(req(Side::Buy, 100, 5), id, {}));
    oms.on_ack(ack(id));
    OrderExpiredMsg m = expired(id);
    m.cum_qty = qt(3);
    const OmsUpdate u = oms.on_expired(m);
    CHECK(u.missed_qty == qt(3));
    CHECK(u.order.state == OrderState::Expired);
  }
  SUBCASE("reconciliation snapshot") {
    Oms oms;
    const ClientOrderId id = oms.next_cl_ord_id();
    static_cast<void>(oms.submit(req(Side::Buy, 100, 5), id, {}));
    oms.on_ack(ack(id));
    oms.reconcile_begin();
    ReconcileMsg m{};
    init_header(m, EventType::Reconcile);
    m.kind = ReconcileMsg::Kind::OpenOrder;
    m.cl_ord_id = id;
    m.cum_qty = qt(4);
    const OmsUpdate u = oms.reconcile_open_order(m);
    CHECK(u.missed_qty == qt(4));
    CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == qt(1));
    // A repeated snapshot of the same quantity reports nothing further.
    CHECK(oms.reconcile_open_order(m).missed_qty == Qty{});
    CHECK(oms.stats().missed_fills == 1);
  }
}

// Nothing used to sweep PendingNew: a lost request held its pool slot, its max_open_orders slot
// and its open quantity (which feeds max_position) for the life of the session.
TEST_CASE("core.oms: the ack timeout sweep reports orders that never got an ack") {
  Oms oms;
  const ClientOrderId stale = oms.next_cl_ord_id();
  const ClientOrderId fresh = oms.next_cl_ord_id();
  const ClientOrderId acked = oms.next_cl_ord_id();
  const Timestamp t0{1'000'000'000};
  static_cast<void>(oms.submit(req(Side::Buy, 100, 5), stale, t0));
  static_cast<void>(oms.submit(req(Side::Buy, 99, 5), acked, t0));
  oms.on_ack(ack(acked));
  const Timestamp t1 = t0 + seconds(3);
  static_cast<void>(oms.submit(req(Side::Buy, 98, 5), fresh, t1));

  std::vector<ClientOrderId> swept;
  CHECK(oms.sweep_pending(t1, Duration{}, [&](Handle<Order>, const Order&) {}) == 0);  // off
  const std::size_t n = oms.sweep_pending(t1, seconds(2), [&](Handle<Order> h, const Order& o) {
    swept.push_back(o.cl_ord_id);
    CHECK(oms.request_cancel_unacked(h));
  });
  CHECK(n == 1);
  REQUIRE(swept.size() == 1);
  CHECK(swept[0] == stale);
  CHECK(oms.stats().ack_timeouts == 1);
  CHECK(oms.get(oms.find(stale)).state == OrderState::PendingCancel);
  // The venue never saw it: the cancel reject ends the order and frees everything it held.
  const OmsUpdate u = oms.on_cancel_reject(cancel_reject(stale, RejectReason::VenueUnknownOrder));
  CHECK(u.terminal);
  CHECK(oms.open_count(InstrumentId{0}) == 2);
  CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == qt(10));
  // A working order is not for this sweep.
  CHECK(oms.request_cancel_unacked(oms.find(acked)).error() == RejectReason::InvalidState);
}

// The 48-bit wire form is epoch(16) << 32 | seq(32): reusing a sequence would repeat an id within
// the session, so the sequence runs out instead of wrapping.
TEST_CASE("core.oms: the client order id sequence fails closed instead of wrapping") {
  Oms oms(7, /*max_seq=*/3);
  CHECK(oms.ids_left() == 3);
  CHECK(cl_ord_id_seq(oms.next_cl_ord_id()) == 1);
  CHECK(cl_ord_id_seq(oms.next_cl_ord_id()) == 2);
  const ClientOrderId last = oms.next_cl_ord_id();
  CHECK(cl_ord_id_seq(last) == 3);
  CHECK(oms.ids_left() == 0);
  CHECK(!oms.next_cl_ord_id().valid());
  CHECK(!oms.next_cl_ord_id().valid());  // and it never starts over at 1
  CHECK(Oms{}.ids_left() == kMaxSeq);
}

TEST_CASE("core.oms: reconcile") {
  Oms oms;
  const ClientOrderId a = oms.next_cl_ord_id();
  const ClientOrderId b = oms.next_cl_ord_id();
  const ClientOrderId c = oms.next_cl_ord_id();
  auto ha = *oms.submit(req(Side::Buy, 100, 5), a, {});
  static_cast<void>(oms.submit(req(Side::Buy, 99, 5), b, {}));
  auto hc = *oms.submit(req(Side::Sell, 101, 5), c, {});
  oms.on_ack(ack(a));
  oms.on_ack(ack(b));
  oms.on_ack(ack(c));
  REQUIRE(oms.request_cancel(hc));  // pending cancel at reconcile time
  oms.reconcile_begin();
  ReconcileMsg m{};
  init_header(m, EventType::Reconcile);
  m.kind = ReconcileMsg::Kind::OpenOrder;
  m.cl_ord_id = a;
  m.cum_qty = qt(2);  // venue says 2 filled that we missed
  m.venue_order_id = "VA";
  auto u = oms.reconcile_open_order(m);
  CHECK(u.changed);
  CHECK(u.order.cum_qty == qt(2));
  CHECK(oms.get(ha).state == OrderState::Live);
  m.cl_ord_id = c;
  m.cum_qty = Qty{};
  u = oms.reconcile_open_order(m);
  CHECK(u.order.state == OrderState::PendingCancel);  // its cancel is still in flight
  m.cl_ord_id = ClientOrderId{0x777};
  u = oms.reconcile_open_order(m);
  CHECK(u.action == OmsAction::CancelUnknown);
  std::vector<ClientOrderId> canceled;
  oms.reconcile_end([&](const OmsUpdate& x) { canceled.push_back(x.order.cl_ord_id); });
  REQUIRE(canceled.size() == 1);
  CHECK(canceled[0] == b);
  CHECK(oms.open_count() == 2);
  CHECK(oms.classify(b) == OrderClass::RecentlyTerminal);
  CHECK(oms.open_qty(InstrumentId{0}, Side::Buy) == qt(3));
}

TEST_CASE("core.oms: reconcile keeps a cancel or replace in flight pending") {
  Oms oms;
  const ClientOrderId a = oms.next_cl_ord_id();
  const ClientOrderId b = oms.next_cl_ord_id();
  const Handle<Order> ha = *oms.submit(req(Side::Buy, 100, 5), a, {});
  const Handle<Order> hb = *oms.submit(req(Side::Sell, 101, 5), b, {});
  oms.on_ack(ack(a));
  oms.on_ack(ack(b));
  REQUIRE(oms.request_cancel(ha));
  const ClientOrderId b2 = oms.next_cl_ord_id();
  REQUIRE(oms.request_replace(hb, b2, px(102), qt(5)));
  oms.reconcile_begin();
  ReconcileMsg m{};
  init_header(m, EventType::Reconcile);
  m.kind = ReconcileMsg::Kind::OpenOrder;
  m.cl_ord_id = a;
  m.cum_qty = qt(1);
  m.venue_order_id = "VA";
  OmsUpdate u = oms.reconcile_open_order(m);
  CHECK(u.order.state == OrderState::PendingCancel);
  CHECK(u.order.cum_qty == qt(1));
  m.cl_ord_id = b;
  m.cum_qty = Qty{};
  u = oms.reconcile_open_order(m);
  CHECK(u.order.state == OrderState::PendingReplace);
  CHECK(u.order.pending_cl_ord_id == b2);
  std::size_t ended = 0;
  oms.reconcile_end([&](const OmsUpdate&) { ++ended; });
  CHECK(ended == 0);
  // The replies to the requests sent before the reconciliation settle both orders.
  u = oms.on_cancel_ack(cancel_ack(a, 1));
  CHECK(u.terminal);
  CHECK(u.order.state == OrderState::Canceled);
  CHECK_FALSE(u.order.has(Order::kUnsolicitedCancel));
  u = oms.on_ack(ack(b2));
  CHECK(u.order.state == OrderState::Live);
  CHECK(u.order.cl_ord_id == b2);
  CHECK(u.order.price == px(102));
  CHECK(oms.open_count() == 1);
  CHECK(oms.open_qty(InstrumentId{0}, Side::Sell) == qt(5));
}

// A replace whose reply went with the connection: nothing else would ever settle it, and the quote
// manager waits for it for good. A snapshot whose watermark covers the replace says what happened.
TEST_CASE("core.oms: a snapshot settles a replace whose reply was lost") {
  Oms oms;
  const ClientOrderId a = oms.next_cl_ord_id();
  const Handle<Order> h = *oms.submit(req(Side::Sell, 101, 5), a, {});
  oms.on_ack(ack(a, "V1"));
  const ClientOrderId b = oms.next_cl_ord_id();
  REQUIRE(oms.request_replace(h, b, px(102), qt(4)));
  ReconcileMsg m{};
  init_header(m, EventType::Reconcile, InstrumentId{0}, VenueId{0});
  m.kind = ReconcileMsg::Kind::OpenOrder;
  m.cl_ord_id = a;
  m.venue_order_id = "V1";
  m.price = px(101);
  m.orig_qty = qt(5);
  const auto end = [&] {
    std::size_t ended = 0;
    oms.reconcile_end([&](const OmsUpdate&) { ++ended; }, VenueId{0});
    CHECK(ended == 0);
  };
  SUBCASE("above the watermark: the reply is still on its way") {
    oms.reconcile_begin(VenueId{0}, a);
    CHECK(oms.reconcile_open_order(m).order.state == OrderState::PendingReplace);
    end();
    CHECK(oms.on_ack(ack(b)).order.price == px(102));
  }
  SUBCASE("it never took effect") {
    oms.reconcile_begin(VenueId{0}, b);
    const OmsUpdate u = oms.reconcile_open_order(m);
    CHECK(u.changed);
    CHECK(u.prev == OrderState::PendingReplace);
    CHECK(u.order.state == OrderState::Live);
    CHECK(u.order.price == px(101));
    CHECK(oms.open_qty(InstrumentId{0}, Side::Sell) == qt(5));
    CHECK_FALSE(oms.find(b).valid());
    end();
  }
  SUBCASE("the replacement rests under its own id") {
    m.cl_ord_id = b;
    m.venue_order_id = "V2";
    m.price = px(102);
    m.orig_qty = qt(4);
    m.cum_qty = qt(1);
    oms.reconcile_begin(VenueId{0}, b);
    const OmsUpdate u = oms.reconcile_open_order(m);
    CHECK(u.replaced_cl_ord_id == a);
    CHECK(u.order.cl_ord_id == b);
    CHECK(u.order.state == OrderState::PartiallyFilled);
    CHECK(u.order.price == px(102));
    CHECK(u.missed_qty == qt(1));
    CHECK(u.order.venue_order_id == "V2");
    CHECK(oms.open_qty(InstrumentId{0}, Side::Sell) == qt(3));
    CHECK_FALSE(oms.find(a).valid());
    end();
  }
  SUBCASE("amended in place under the old id") {
    m.price = px(102);
    m.orig_qty = qt(4);
    oms.reconcile_begin(VenueId{0}, b);
    const OmsUpdate u = oms.reconcile_open_order(m);
    CHECK(u.order.cl_ord_id == a);
    CHECK(u.order.state == OrderState::Live);
    CHECK(u.order.price == px(102));
    CHECK(oms.open_qty(InstrumentId{0}, Side::Sell) == qt(4));
    CHECK_FALSE(oms.find(b).valid());
    end();
  }
  CHECK(oms.open_count() == 1);
}

TEST_CASE("core.oms: reconcile spares orders sent after the request and other venues' orders") {
  Oms oms;
  const ClientOrderId a = oms.next_cl_ord_id();
  static_cast<void>(oms.submit(req(Side::Buy, 100, 5), a, {}));
  oms.on_ack(ack(a));
  NewOrderRequest other = req(Side::Sell, 101, 5);
  other.venue = VenueId{1};
  const ClientOrderId d = oms.next_cl_ord_id();  // another venue: not part of this snapshot
  static_cast<void>(oms.submit(other, d, {}));
  oms.on_ack(ack(d));
  const ClientOrderId b = oms.next_cl_ord_id();  // cancelled at the venue while disconnected
  static_cast<void>(oms.submit(req(Side::Buy, 99, 5), b, {}));
  oms.on_ack(ack(b));
  const ClientOrderId e = oms.next_cl_ord_id();  // sent, but the snapshot missed it
  static_cast<void>(oms.submit(req(Side::Sell, 102, 5), e, {}));
  // The venue requested its open orders after sending e.
  oms.reconcile_begin(VenueId{0}, e);
  const ClientOrderId c = oms.next_cl_ord_id();  // sent after the request
  static_cast<void>(oms.submit(req(Side::Sell, 103, 5), c, {}));
  ReconcileMsg m{};
  init_header(m, EventType::Reconcile);
  m.kind = ReconcileMsg::Kind::OpenOrder;
  m.cl_ord_id = a;
  static_cast<void>(oms.reconcile_open_order(m));
  std::vector<ClientOrderId> ended;
  ClientOrderId placed{};
  oms.reconcile_end(
      [&](const OmsUpdate& x) {
        CHECK(x.terminal);
        CHECK(x.order.state == OrderState::Canceled);
        ended.push_back(x.order.cl_ord_id);
        if (!placed.valid()) {  // callers may place orders from the callback
          placed = oms.next_cl_ord_id();
          REQUIRE(oms.submit(req(Side::Buy, 98, 1), placed, {}));
        }
      },
      VenueId{0});
  REQUIRE(ended.size() == 2);
  CHECK(ended[0] == b);
  CHECK(ended[1] == e);
  CHECK(oms.classify(a) == OrderClass::Open);
  CHECK(oms.classify(d) == OrderClass::Open);
  CHECK(oms.classify(placed) == OrderClass::Open);
  REQUIRE(oms.classify(c) == OrderClass::Open);
  CHECK(oms.get(oms.find(c)).state == OrderState::PendingNew);
  // c's ack is applied as usual.
  OmsUpdate u = oms.on_ack(ack(c));
  CHECK(u.changed);
  CHECK(u.order.state == OrderState::Live);
  // e was taken for gone, yet the venue acks it: it must be cancelled, not ignored.
  u = oms.on_ack(ack(e));
  CHECK(u.known);
  CHECK(u.action == OmsAction::CancelUnknown);
  // A late ack for an order the venue itself cancelled is still ignored.
  const ClientOrderId f = oms.next_cl_ord_id();
  static_cast<void>(oms.submit(req(Side::Buy, 97, 1), f, {}));
  oms.on_ack(ack(f));
  oms.on_cancel_ack(cancel_ack(f));
  CHECK(oms.on_ack(ack(f)).action == OmsAction::Ignored);
}

// The private stream names the order an execution filled; a trade history replayed later may not
// (the connector no longer maps that venue order id). The same execution must not count twice.
TEST_CASE("core.oms: an execution is deduplicated whether or not it names the order") {
  Oms oms;
  const ClientOrderId id = oms.next_cl_ord_id();
  REQUIRE(oms.submit(req(Side::Buy, 100, 10), id, Timestamp{1}));
  static_cast<void>(oms.on_ack(ack(id)));
  OrderFillMsg streamed = fill(id, 100, 4, 4, "t1");
  CHECK(oms.on_fill(streamed).fill_qty == qt(4));
  OrderFillMsg replayed = fill(ClientOrderId{}, 100, 4, 0, "t1");
  replayed.flags = OrderFillMsg::kReplayed;
  const OmsUpdate u = oms.on_fill(replayed);
  CHECK(u.action == OmsAction::Duplicate);
  CHECK(oms.stats().duplicates == 1);
  // The two halves of a self-trade share the venue's id and are both ours.
  const ClientOrderId sell = oms.next_cl_ord_id();
  REQUIRE(oms.submit(req(Side::Sell, 100, 1), sell, Timestamp{2}));
  static_cast<void>(oms.on_ack(ack(sell)));
  OrderFillMsg buy_half = fill(id, 100, 1, 5, "t2");
  OrderFillMsg sell_half = fill(sell, 100, 1, 1, "t2");
  sell_half.side = Side::Sell;
  CHECK(oms.on_fill(buy_half).action != OmsAction::Duplicate);
  CHECK(oms.on_fill(sell_half).action != OmsAction::Duplicate);
  // The same id on another instrument is another execution.
  OrderFillMsg other = fill(ClientOrderId{}, 100, 1, 0, "t1");
  other.hdr.instrument = InstrumentId{1};
  CHECK(oms.on_fill(other).action == OmsAction::UnknownFill);
}

// A replay of the venue's trade history can read back further than a few thousand executions: live,
// Binance spot rows came again thousands of executions after the private stream had reported them,
// naming no order. The OMS must still know them, or the position takes them twice.
TEST_CASE("core.oms: an execution replayed after thousands of others is still a duplicate") {
  Oms oms;
  const ClientOrderId id = oms.next_cl_ord_id();
  REQUIRE(oms.submit(req(Side::Buy, 100, 10), id, Timestamp{1}));
  static_cast<void>(oms.on_ack(ack(id)));
  REQUIRE(oms.on_fill(fill(id, 100, 1, 1, "first")).action != OmsAction::Duplicate);
  // 30,000 other executions (foreign ones: they name no order of this OMS).
  for (int k = 0; k < 30'000; ++k) {
    OrderFillMsg other = fill(ClientOrderId{}, 100, 1, 0, std::to_string(k).c_str());
    other.flags = OrderFillMsg::kReplayed;
    REQUIRE(oms.on_fill(other).action == OmsAction::UnknownFill);
  }
  OrderFillMsg again = fill(ClientOrderId{}, 100, 1, 0, "first");
  again.flags = OrderFillMsg::kReplayed;
  CHECK(oms.on_fill(again).action == OmsAction::Duplicate);
  CHECK(oms.stats().duplicates == 1);
}

// Bybit publishes order states and executions on separate topics: an IOC can arrive as ended, its
// cumExecQty covering fills whose executions come after. The end books the quantity at once; the
// executions then name it instead of adding it again.
TEST_CASE("core.oms: executions that arrive after the cum_qty covering them are not new quantity") {
  SUBCASE("partial IOC: cancel ack with cum 3, then executions of 2 and 1") {
    Oms oms;
    const ClientOrderId id = oms.next_cl_ord_id();
    REQUIRE(oms.submit(req(Side::Sell, 100, 5), id, Timestamp{1}));
    static_cast<void>(oms.on_ack(ack(id)));
    const OmsUpdate end = oms.on_cancel_ack(cancel_ack(id, 3));
    CHECK(end.terminal);
    CHECK(end.missed_qty == qt(3));
    const OmsUpdate a = oms.on_fill(fill(id, 99, 2, 2, "e1"));
    CHECK(a.action == OmsAction::LateFill);
    CHECK(a.corrected_qty == qt(2));
    CHECK(a.synthetic_px == px(100));
    const OmsUpdate b = oms.on_fill(fill(id, 98, 1, 3, "e2"));
    CHECK(b.corrected_qty == qt(1));
    CHECK(oms.stats().corrected_fills == 2);
  }
  SUBCASE("an execution beyond the reported cum_qty is new quantity") {
    Oms oms;
    const ClientOrderId id = oms.next_cl_ord_id();
    REQUIRE(oms.submit(req(Side::Buy, 100, 5), id, Timestamp{1}));
    static_cast<void>(oms.on_ack(ack(id)));
    oms.reconcile_begin();
    ReconcileMsg m{};
    init_header(m, EventType::Reconcile);
    m.kind = ReconcileMsg::Kind::OpenOrder;
    m.cl_ord_id = id;
    m.cum_qty = qt(2);
    CHECK(oms.reconcile_open_order(m).missed_qty == qt(2));
    // Executions 0 -> 2 (named late) and 2 -> 4 (new): only the first is the estimate.
    CHECK(oms.on_fill(fill(id, 100, 2, 2, "e1")).corrected_qty == qt(2));
    const OmsUpdate n = oms.on_fill(fill(id, 100, 2, 4, "e2"));
    CHECK(n.corrected_qty == Qty{});
    CHECK(n.order.cum_qty == qt(4));
    // One execution straddling the estimate: 3 -> 5 against a booked 4 covers 1.
    const ClientOrderId s = oms.next_cl_ord_id();
    REQUIRE(oms.submit(req(Side::Buy, 100, 5), s, Timestamp{2}));
    static_cast<void>(oms.on_ack(ack(s)));
    CHECK(oms.on_fill(fill(s, 100, 3, 3, "s1")).corrected_qty == Qty{});
    OrderExpiredMsg x = expired(s);
    x.cum_qty = qt(4);
    CHECK(oms.on_expired(x).missed_qty == qt(1));
    CHECK(oms.on_fill(fill(s, 100, 2, 5, "s2")).corrected_qty == qt(1));
  }
  SUBCASE("an execution without a cum_qty after the order ended (Deribit's trades)") {
    Oms oms;
    const ClientOrderId id = oms.next_cl_ord_id();
    REQUIRE(oms.submit(req(Side::Sell, 100, 5), id, Timestamp{1}));
    static_cast<void>(oms.on_ack(ack(id)));
    CHECK(oms.on_cancel_ack(cancel_ack(id, 2)).missed_qty == qt(2));
    CHECK(oms.on_fill(fill(id, 99, 2, 0, "d1")).corrected_qty == qt(2));
    // On an order still open it cannot tell, and books the execution as new.
    const ClientOrderId o = oms.next_cl_ord_id();
    REQUIRE(oms.submit(req(Side::Sell, 100, 5), o, Timestamp{2}));
    static_cast<void>(oms.on_ack(ack(o)));
    ReconcileMsg m{};
    init_header(m, EventType::Reconcile);
    m.kind = ReconcileMsg::Kind::OpenOrder;
    m.cl_ord_id = o;
    m.cum_qty = qt(1);
    oms.reconcile_begin();
    CHECK(oms.reconcile_open_order(m).missed_qty == qt(1));
    CHECK(oms.on_fill(fill(o, 99, 1, 0, "d2")).corrected_qty == Qty{});
  }
  SUBCASE("in stream order nothing is corrected") {
    Oms oms;
    const ClientOrderId id = oms.next_cl_ord_id();
    REQUIRE(oms.submit(req(Side::Sell, 100, 5), id, Timestamp{1}));
    static_cast<void>(oms.on_ack(ack(id)));
    CHECK(oms.on_fill(fill(id, 99, 3, 3, "e1")).corrected_qty == Qty{});
    CHECK(oms.on_cancel_ack(cancel_ack(id, 3)).missed_qty == Qty{});
    CHECK(oms.stats().corrected_fills == 0);
  }
}

// Binance answers a cancel at once on the WS API and reports the execution it raced on the user
// stream a few milliseconds later, or (an order it already filled) rejects the cancel as unknown.
// Whatever the order of the messages, the order's last update carries the fill.
TEST_CASE("core.oms: an order's end agrees with its fills whichever message arrives first") {
  Oms oms;
  const auto open = [&](std::int64_t q) {
    const ClientOrderId id = oms.next_cl_ord_id();
    const Handle<Order> h = *oms.submit(req(Side::Sell, 100, q), id, Timestamp{1});
    static_cast<void>(oms.on_ack(ack(id)));
    REQUIRE(oms.request_cancel(h));
    return id;
  };
  SUBCASE("cancel ack, then the fill that completed the order") {
    const ClientOrderId id = open(2);
    CHECK(oms.on_cancel_ack(cancel_ack(id)).order.state == OrderState::Canceled);
    const OmsUpdate u = oms.on_fill(fill(id, 100, 2, 2, "e1"));
    CHECK(u.action == OmsAction::LateFill);
    CHECK(u.changed);
    CHECK_FALSE(u.terminal);  // it ended with the cancel ack
    CHECK(u.prev == OrderState::Canceled);
    CHECK(u.order.state == OrderState::Filled);
    CHECK(u.order.cum_qty == qt(2));
    CHECK(u.order.qty == qt(2));
    CHECK(u.order.price == px(100));
    // The same execution again (the trade-history replay) changes nothing.
    OrderFillMsg again = fill(id, 100, 2, 0, "e1");
    again.flags = OrderFillMsg::kReplayed;
    CHECK(oms.on_fill(again).action == OmsAction::Duplicate);
  }
  SUBCASE("cancel ack, then a partial fill: Canceled with the filled quantity") {
    const ClientOrderId id = open(5);
    static_cast<void>(oms.on_cancel_ack(cancel_ack(id)));
    const OmsUpdate a = oms.on_fill(fill(id, 100, 2, 2, "e1"));
    CHECK(a.changed);
    CHECK(a.order.state == OrderState::Canceled);
    CHECK(a.order.cum_qty == qt(2));
    const OmsUpdate b = oms.on_fill(fill(id, 100, 1, 3, "e2"));
    CHECK(b.order.state == OrderState::Canceled);
    CHECK(b.order.cum_qty == qt(3));
  }
  SUBCASE("the fill, then the cancel ack") {
    const ClientOrderId id = open(5);
    const OmsUpdate f = oms.on_fill(fill(id, 100, 2, 2, "e1"));
    CHECK(f.action == OmsAction::None);
    CHECK(f.order.state == OrderState::PendingCancel);
    const OmsUpdate c = oms.on_cancel_ack(cancel_ack(id, 2));
    CHECK(c.terminal);
    CHECK(c.order.state == OrderState::Canceled);
    CHECK(c.order.cum_qty == qt(2));
    CHECK(c.missed_qty.is_zero());
    // A fill that completes the order first leaves nothing for the cancel ack.
    const ClientOrderId full = open(1);
    CHECK(oms.on_fill(fill(full, 100, 1, 1, "e2")).order.state == OrderState::Filled);
    CHECK(oms.on_cancel_ack(cancel_ack(full, 1)).action == OmsAction::Ignored);
  }
  SUBCASE("cancel rejected as unknown, then the execution from the trade-history replay") {
    const ClientOrderId id = open(3);
    const OmsUpdate c = oms.on_cancel_reject(cancel_reject(id, RejectReason::VenueUnknownOrder));
    CHECK(c.order.state == OrderState::Canceled);
    OrderFillMsg replayed = fill(id, 100, 3, 0, "e1");
    replayed.flags = OrderFillMsg::kReplayed;
    const OmsUpdate u = oms.on_fill(replayed);
    CHECK(u.action == OmsAction::LateFill);
    CHECK(u.corrected_qty.is_zero());
    CHECK(u.order.state == OrderState::Filled);
    CHECK(u.order.cum_qty == qt(3));
    // The live execution after the replay is the same one.
    CHECK(oms.on_fill(fill(id, 100, 3, 3, "e1")).action == OmsAction::Duplicate);
  }
  SUBCASE("a cancel ack that reported the fill: the execution names the estimate, nothing moves") {
    const ClientOrderId id = open(2);
    CHECK(oms.on_cancel_ack(cancel_ack(id, 2)).order.state == OrderState::Filled);
    const OmsUpdate u = oms.on_fill(fill(id, 99, 2, 2, "e1"));
    CHECK(u.corrected_qty == qt(2));
    CHECK_FALSE(u.changed);
  }
}

namespace {
// Replayed execution `exec` of `q` at `p` naming `id` (the venue's trade history: no cum_qty).
OrderFillMsg replayed_fill(ClientOrderId id,
                           std::int64_t p,
                           std::int64_t q,
                           std::string_view exec) {
  OrderFillMsg m = fill(id, p, q, 0, "");
  m.exec_id.assign(exec);
  m.flags = OrderFillMsg::kReplayed;
  return m;
}
}  // namespace

// A private-stream outage while cancel acks still arrive (Binance answers a cancel on the WS API
// with the order's executedQty): every order the outage covers ends with a cum_qty no fill message
// reported, and the engine books it as an estimate. The replay at the reconnect then names those
// executions. The OMS kept the estimates in a 64-entry list and dropped the oldest past that, so
// from the 65th order on, the replay booked the dropped estimates' quantity a second time.
TEST_CASE("core.oms: every estimate an execution replay names is corrected, however many") {
  constexpr int kOrders = 200;
  Oms oms;
  std::vector<ClientOrderId> ids;
  for (int i = 0; i < kOrders; ++i) {
    const ClientOrderId id = oms.next_cl_ord_id();
    const Handle<Order> h = *oms.submit(req(Side::Buy, 100, 3), id, Timestamp{1});
    static_cast<void>(oms.on_ack(ack(id)));
    REQUIRE(oms.request_cancel(h));
    REQUIRE(oms.on_cancel_ack(cancel_ack(id, 2)).missed_qty == qt(2));
    ids.push_back(id);
  }
  Qty booked{};
  for (int i = 0; i < kOrders; ++i) {
    const OrderFillMsg m =
        replayed_fill(ids[static_cast<std::size_t>(i)], 99, 2, "r" + std::to_string(i));
    const OmsUpdate u = oms.on_fill(m);
    CHECK(u.action == OmsAction::LateFill);
    CHECK(u.corrected_qty == qt(2));
    CHECK(u.synthetic_px == px(100));
    booked += m.qty - u.corrected_qty;
  }
  CHECK(booked.is_zero());  // the estimates hold the whole quantity already
  CHECK(oms.stats().corrected_fills == kOrders);
  CHECK(oms.stats().synthetic_forgotten == 0);
  CHECK(oms.stats().synthetic_pending == 0);
}

TEST_CASE("core.oms: open orders keep their estimates until an execution names them") {
  constexpr int kOrders = 150;
  Oms oms;
  std::vector<ClientOrderId> ids;
  for (int i = 0; i < kOrders; ++i) {
    const ClientOrderId id = oms.next_cl_ord_id();
    REQUIRE(oms.submit(req(Side::Sell, 100, 5), id, Timestamp{1}));
    static_cast<void>(oms.on_ack(ack(id)));
    ids.push_back(id);
  }
  // A snapshot after an outage: every order is still working, with 1 filled that no fill reported.
  oms.reconcile_begin();
  for (const ClientOrderId id : ids) {
    ReconcileMsg m{};
    init_header(m, EventType::Reconcile);
    m.kind = ReconcileMsg::Kind::OpenOrder;
    m.cl_ord_id = id;
    m.cum_qty = qt(1);
    REQUIRE(oms.reconcile_open_order(m).missed_qty == qt(1));
  }
  oms.reconcile_end([](const OmsUpdate&) {});
  CHECK(oms.stats().synthetic_pending == kOrders);
  for (int i = 0; i < kOrders; ++i) {
    const ClientOrderId id = ids[static_cast<std::size_t>(i)];
    const OmsUpdate u = oms.on_fill(replayed_fill(id, 101, 1, "x" + std::to_string(i)));
    CHECK(u.corrected_qty == qt(1));
    CHECK(u.order.cum_qty == qt(1));  // the execution moves nothing the estimate did not
  }
  CHECK(oms.stats().synthetic_pending == 0);
  CHECK(oms.open_qty(InstrumentId{0}, Side::Sell) == qt(std::int64_t{4} * kOrders));
  // A later execution of the same order is new quantity.
  CHECK(oms.on_fill(fill(ids[0], 100, 1, 2, "y")).corrected_qty.is_zero());
}

// The estimate goes with the order's terminal record, and only that record's own end - after
// kRecentlyTerminal more orders have ended - loses it. That is said, not hidden: an execution the
// venue replays for the order from then on is indistinguishable from a foreign one.
TEST_CASE("core.oms: an estimate lasts as long as the OMS remembers its order") {
  Oms oms;
  const auto estimated = [&](std::int64_t cum) {
    const ClientOrderId id = oms.next_cl_ord_id();
    const Handle<Order> h = *oms.submit(req(Side::Buy, 100, 5), id, Timestamp{1});
    static_cast<void>(oms.on_ack(ack(id)));
    REQUIRE(oms.request_cancel(h));
    REQUIRE(oms.on_cancel_ack(cancel_ack(id, cum)).missed_qty == qt(cum));
    return id;
  };
  const auto rejected = [&] {
    const ClientOrderId id = oms.next_cl_ord_id();
    REQUIRE(oms.submit(req(Side::Buy, 100, 1), id, Timestamp{1}));
    return oms.on_reject(reject(id));
  };
  const ClientOrderId a = estimated(2);
  const ClientOrderId b = estimated(3);
  CHECK(oms.stats().synthetic_pending == 2);
  for (std::size_t i = 0; i + 2 < kRecentlyTerminal; ++i) CHECK(rejected().forgotten_qty.is_zero());
  // `a` is the oldest record the OMS still holds: its execution still names the estimate.
  CHECK(oms.classify(a) == OrderClass::RecentlyTerminal);
  const OmsUpdate named = oms.on_fill(replayed_fill(a, 99, 2, "ea"));
  CHECK(named.corrected_qty == qt(2));
  CHECK(rejected().forgotten_qty.is_zero());  // `a` leaves with nothing left to name
  // `b` is next, still holding 3 that no execution named.
  const OmsUpdate gone = rejected();
  CHECK(gone.forgotten_qty == qt(3));
  CHECK(gone.forgotten_id == b);
  CHECK(oms.stats().synthetic_forgotten == 1);
  CHECK(oms.stats().synthetic_pending == 0);
  CHECK(oms.classify(b) == OrderClass::Unknown);
  const OmsUpdate late = oms.on_fill(replayed_fill(b, 99, 3, "eb"));
  CHECK(late.action == OmsAction::UnknownFill);
  CHECK(late.corrected_qty.is_zero());  // what the counter above warned about
}

// A cancel-then-new replace whose old leg's cancel ack reports a fill no fill message covered: the
// estimate is the old leg's, and its executions name the old id after the new leg has taken over
// the order. The old id stays known so that they correct the estimate; before, a live one was an
// unknown fill booked on top of it.
TEST_CASE("core.oms: the old leg of a replace keeps its estimate for its executions") {
  const auto replaced = [](Oms& oms) {
    const ClientOrderId old_id = oms.next_cl_ord_id();
    const Handle<Order> h = *oms.submit(req(Side::Buy, 100, 5), old_id, Timestamp{1});
    static_cast<void>(oms.on_ack(ack(old_id)));
    const ClientOrderId new_id = oms.next_cl_ord_id();
    REQUIRE(oms.request_replace(h, new_id, px(101), qt(5)));
    const OmsUpdate c = oms.on_cancel_ack(cancel_ack(old_id, 2));
    REQUIRE(c.missed_qty == qt(2));
    const OmsUpdate r = oms.on_ack(ack(new_id, "V2"));
    REQUIRE(r.replaced_cl_ord_id == old_id);
    CHECK(r.order.cum_qty.is_zero());  // the new leg is a new order on the venue
    CHECK(oms.classify(old_id) == OrderClass::RecentlyTerminal);
    CHECK(oms.stats().synthetic_pending == 1);
    return std::pair{old_id, new_id};
  };
  SUBCASE("a live execution of the old leg") {
    Oms oms;
    const auto [old_id, new_id] = replaced(oms);
    const OmsUpdate u = oms.on_fill(fill(old_id, 100, 2, 2, "e1"));
    CHECK(u.action == OmsAction::LateFill);
    CHECK(u.corrected_qty == qt(2));
    CHECK(oms.stats().synthetic_pending == 0);
    CHECK(oms.get(oms.find(new_id)).cum_qty.is_zero());  // the new leg did not trade
  }
  SUBCASE("a replayed one") {
    Oms oms;
    const auto [old_id, new_id] = replaced(oms);
    const OmsUpdate u = oms.on_fill(replayed_fill(old_id, 100, 2, "e1"));
    CHECK(u.corrected_qty == qt(2));
    CHECK(oms.get(oms.find(new_id)).cum_qty.is_zero());
  }
  // An amend in place (Binance keepPriority) keeps the venue's order under the new id, and the
  // venue's trade history names it by its order id, which the connector pairs with the latest
  // client id: the estimate stays with the order, not with the id it had.
  SUBCASE("an amend in place keeps the estimate on the order") {
    Oms oms;
    const ClientOrderId old_id = oms.next_cl_ord_id();
    const Handle<Order> h = *oms.submit(req(Side::Buy, 100, 5), old_id, Timestamp{1});
    static_cast<void>(oms.on_ack(ack(old_id)));
    oms.reconcile_begin();
    ReconcileMsg m{};
    init_header(m, EventType::Reconcile);
    m.kind = ReconcileMsg::Kind::OpenOrder;
    m.cl_ord_id = old_id;
    m.cum_qty = qt(1);
    REQUIRE(oms.reconcile_open_order(m).missed_qty == qt(1));
    oms.reconcile_end([](const OmsUpdate&) {});
    const ClientOrderId new_id = oms.next_cl_ord_id();
    REQUIRE(oms.request_replace(h, new_id, px(100), qt(4)));
    OrderAckMsg amended = ack(new_id);
    amended.flags = OrderAckMsg::kAmendedInPlace;
    REQUIRE(oms.on_ack(amended).order.cum_qty == qt(1));
    CHECK(oms.classify(old_id) == OrderClass::Unknown);
    const OmsUpdate u = oms.on_fill(replayed_fill(new_id, 100, 1, "e1"));
    CHECK(u.corrected_qty == qt(1));
    CHECK(u.order.cum_qty == qt(1));
    CHECK(oms.stats().synthetic_pending == 0);
  }
}

TEST_CASE("oms: the trail keeps placement, accepted replaces, what is in flight and the context") {
  auto oms_ptr = std::make_unique<Oms>();
  Oms& oms = *oms_ptr;
  QuoteContext c1;
  c1.v[0] = 100.5;
  c1.v[1] = 3.0;
  QuoteContext c2;
  c2.v[0] = 101.25;
  const ClientOrderId id = oms.next_cl_ord_id();
  auto h = oms.submit(req(Side::Buy, 100, 10), id, Timestamp{1'000}, &c1);
  REQUIRE(h);
  const OrderTrail* t = oms.trail(id);
  REQUIRE(t != nullptr);
  CHECK(t->placed.ns == 1'000);
  CHECK(t->times.sent.ns == 1'000);
  CHECK(t->placed_px == px(100));
  CHECK(t->amends == 0);
  CHECK(t->context.v[0] == 100.5);
  CHECK(t->context.v[1] == 3.0);
  CHECK(std::isnan(t->context.v[2]));  // not given
  CHECK_FALSE(t->pending_sent.valid());

  OrderAckMsg a = ack(id);
  a.hdr.exch_ts = Timestamp{1'500};
  a.hdr.recv_ts = Timestamp{1'600};
  static_cast<void>(oms.on_ack(a));
  CHECK(t->times.venue_ack.ns == 1'500);
  CHECK(t->times.local_ack.ns == 1'600);

  // A replace in flight: the order keeps its leg and context until the venue accepts it.
  const ClientOrderId nid = oms.next_cl_ord_id();
  REQUIRE(oms.request_replace(*h, nid, px(101), qt(10), Timestamp{2'000}, &c2));
  CHECK(oms.trail(nid) == t);  // the pending id names the same order
  CHECK(t->pending_sent.ns == 2'000);
  CHECK(t->context.v[0] == 100.5);
  CHECK(t->amends == 0);
  OrderAckMsg ra = ack(nid, "V2");
  ra.hdr.exch_ts = Timestamp{2'500};
  ra.hdr.recv_ts = Timestamp{2'600};
  static_cast<void>(oms.on_ack(ra));
  t = oms.trail(nid);
  REQUIRE(t != nullptr);
  CHECK(t->amends == 1);
  CHECK(t->times.sent.ns == 2'000);
  CHECK(t->times.venue_ack.ns == 2'500);
  CHECK(t->placed.ns == 1'000);
  CHECK(t->placed_px == px(100));
  CHECK(t->context.v[0] == 101.25);
  CHECK_FALSE(t->pending_sent.valid());

  // A cancel the venue refuses clears what was in flight; one it accepts ends the order, and the
  // terminal record keeps the trail with the cancel's send time.
  REQUIRE(oms.request_cancel(*h, Timestamp{3'000}));
  CHECK(t->pending_sent.ns == 3'000);
  static_cast<void>(oms.on_cancel_reject(cancel_reject(nid)));
  CHECK_FALSE(oms.trail(nid)->pending_sent.valid());
  REQUIRE(oms.request_cancel(*h, Timestamp{4'000}));
  const OmsUpdate u = oms.on_cancel_ack(cancel_ack(nid));
  REQUIRE(u.terminal);
  const OrderTrail* ended = oms.trail(nid);
  REQUIRE(ended != nullptr);
  CHECK(ended->pending_sent.ns == 4'000);
  CHECK(ended->amends == 1);
  CHECK(ended->placed.ns == 1'000);
  CHECK(ended->context.v[0] == 101.25);
  // A new order in the freed slot starts a trail of its own; the ended one keeps its record.
  const ClientOrderId id3 = oms.next_cl_ord_id();
  REQUIRE(oms.submit(req(Side::Sell, 105, 1), id3, Timestamp{5'000}));
  CHECK(oms.trail(id3)->placed.ns == 5'000);
  CHECK(std::isnan(oms.trail(id3)->context.v[0]));
  CHECK(oms.trail(nid)->placed.ns == 1'000);
  CHECK(oms.trail(oms.next_cl_ord_id()) == nullptr);
}
