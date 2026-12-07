#include "fastmm/core/risk.hpp"

#include "test_support.hpp"

using namespace fastmm;

namespace {
Instrument make_inst() {
  Instrument i{};
  i.id = InstrumentId{0};
  i.venue = VenueId{0};
  i.flags = Instrument::kEnabled;
  i.tick = Price::from_decimal("0.01").value();
  i.lot = Qty::from_decimal("0.001").value();
  i.min_qty = i.lot;
  i.min_notional = Notional::from_int(5);
  return i;
}
RiskLimits limits() {
  RiskLimits l;
  l.max_order_qty = Qty::from_int(10);
  l.max_order_notional = Notional::from_int(100'000);
  l.max_position = Qty::from_int(20);
  l.max_open_orders = 4;
  l.price_collar_bps = 100;  // 1 %
  l.fat_finger_bps = 500;    // 5 %
  l.stale_md = milliseconds(500);
  l.max_loss = Notional::from_int(1000);
  l.orders_per_sec = 1'000'000;
  l.burst = 1'000'000;
  l.stp = true;
  return l;
}
OrderIntent intent(Side s, const char* p, const char* q) {
  OrderIntent o{};
  o.instrument = InstrumentId{0};
  o.venue = VenueId{0};
  o.side = s;
  o.price = Price::from_decimal(p).value();
  o.qty = Qty::from_decimal(q).value();
  return o;
}
}  // namespace

TEST_CASE("core.risk: token bucket integer refill") {
  TokenBucket b(10, 3, Timestamp{0});  // 10/s, burst 3
  CHECK(b.try_take(Timestamp{0}));
  CHECK(b.try_take(Timestamp{0}));
  CHECK(b.try_take(Timestamp{0}));
  CHECK_FALSE(b.try_take(Timestamp{0}));
  CHECK_FALSE(b.try_take(Timestamp{milliseconds(99).ns}));
  CHECK(b.try_take(Timestamp{milliseconds(100).ns}));  // one token per 100 ms
  CHECK_FALSE(b.try_take(Timestamp{milliseconds(100).ns}));
  CHECK(b.try_take(Timestamp{milliseconds(250).ns}));
  CHECK(b.tokens_micro() == 500'000);  // half a token left
  b.refill(Timestamp{seconds(10).ns});
  CHECK(b.tokens() == 3);  // capped at burst
  TokenBucket off;
  CHECK(off.try_take(Timestamp{}));
  CHECK_FALSE(off.enabled());
}

TEST_CASE("core.risk: every reject reason in isolation and in order") {
  const Instrument inst = make_inst();
  const Timestamp now{seconds(100).ns};
  RiskEngine risk(limits(), now);
  risk.on_book(inst.id, Price::from_int(100), now);
  risk.on_trade(inst.id, Price::from_int(100));
  Position pos{};
  RiskInputs in{};
  in.now = now;
  in.position = &pos;
  auto ok = intent(Side::Buy, "99.5", "1");
  CHECK(risk.check_new(ok, inst, in) == RejectReason::None);
  CHECK(risk.stats().passed == 1);

  SUBCASE("kill switch global then venue") {
    risk.trip();
    CHECK(risk.killed());
    CHECK(risk.check_new(ok, inst, in) == RejectReason::KillSwitch);
    CHECK(RiskEngine::cancel_allowed());
    risk.reset();
    risk.trip_venue(VenueId{0});
    CHECK(risk.venue_killed(VenueId{0}));
    CHECK_FALSE(risk.venue_killed(VenueId{1}));
    CHECK(risk.check_new(ok, inst, in) == RejectReason::VenueKilled);
    risk.reset_venue(VenueId{0});
    CHECK(risk.check_new(ok, inst, in) == RejectReason::None);
    CHECK(risk.stats().trips == 2);
    // Venue ids from 62 up share the last bit and the last reason slot.
    CHECK(RiskEngine::venue_slot(VenueId{1}) == 1);
    CHECK(RiskEngine::venue_slot(VenueId{200}) == kKillVenueSlots - 1);
    CHECK(RiskEngine::venue_bit(VenueId{200}) == RiskEngine::venue_bit(VenueId{62}));
    CHECK(RiskEngine::venue_bit(VenueId{30}) == 0x80000000U);
    CHECK(RiskEngine::venue_bit(VenueId{62}) == 0x8000000000000000ULL);
  }
  SUBCASE("instrument disabled") {
    Instrument off = inst;
    off.flags = 0;
    CHECK(risk.check_new(ok, off, in) == RejectReason::InstrumentDisabled);
  }
  SUBCASE("tick / lot / min notional") {
    CHECK(risk.check_new(intent(Side::Buy, "99.505", "1"), inst, in) == RejectReason::InvalidTick);
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "1.0005"), inst, in) ==
          RejectReason::InvalidLot);
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "0"), inst, in) == RejectReason::InvalidLot);
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "0.001"), inst, in) ==
          RejectReason::BelowMinNotional);
  }
  SUBCASE("stale market data") {
    in.now = now + milliseconds(501);
    CHECK(risk.check_new(ok, inst, in) == RejectReason::StaleMarketData);
    in.now = now + milliseconds(500);
    CHECK(risk.check_new(ok, inst, in) == RejectReason::None);
    RiskEngine fresh(limits(), now);  // no book yet
    CHECK(fresh.check_new(ok, inst, in) == RejectReason::StaleMarketData);
  }
  SUBCASE("collar vs mid (1 %)") {
    CHECK(risk.check_new(intent(Side::Buy, "98.99", "1"), inst, in) == RejectReason::PriceCollar);
    CHECK(risk.check_new(intent(Side::Sell, "101.01", "1"), inst, in) == RejectReason::PriceCollar);
    CHECK(risk.check_new(intent(Side::Buy, "99", "1"), inst, in) == RejectReason::None);
    CHECK(risk.check_new(intent(Side::Sell, "101", "1"), inst, in) == RejectReason::None);
  }
  SUBCASE("fat finger vs last trade (5 %) evaluated after collar") {
    risk.on_book(inst.id, Price::from_int(100), now);
    risk.on_trade(inst.id, Price::from_int(90));  // collar around 100, fat finger around 90
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "1"), inst, in) ==
          RejectReason::FatFinger);  // > 94.5
    RiskLimits l = limits();
    l.price_collar_bps = 0;
    risk.set_limits(l, now);
    risk.on_book(inst.id, Price::from_int(100), now);
    CHECK(risk.check_new(intent(Side::Buy, "94.51", "1"), inst, in) == RejectReason::FatFinger);
    CHECK(risk.check_new(intent(Side::Buy, "85.49", "1"), inst, in) == RejectReason::FatFinger);
    CHECK(risk.check_new(intent(Side::Buy, "94.5", "1"), inst, in) == RejectReason::None);
  }
  SUBCASE("max qty then max notional") {
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "10.001"), inst, in) ==
          RejectReason::MaxOrderQty);
    RiskLimits l = limits();
    l.max_order_qty = Qty::from_int(100000);
    l.max_order_notional = Notional::from_int(500);
    risk.set_limits(l, now);
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "6"), inst, in) ==
          RejectReason::MaxOrderNotional);
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "5"), inst, in) == RejectReason::None);
  }
  SUBCASE("predicted position includes same-side open orders; reducing is allowed") {
    pos.qty = Qty::from_int(15);
    in.open_same_side = Qty::from_int(4);
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "2"), inst, in) ==
          RejectReason::MaxPosition);  // 15+4+2 > 20
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "1"), inst, in) == RejectReason::None);
    in.open_same_side = Qty{};
    CHECK(risk.check_new(intent(Side::Sell, "100.5", "10"), inst, in) ==
          RejectReason::None);  // reduces
    pos.qty =
        Qty::from_int(-25);  // already beyond the cap short: buying reduces, selling not allowed
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "1"), inst, in) == RejectReason::None);
    CHECK(risk.check_new(intent(Side::Sell, "100.5", "1"), inst, in) == RejectReason::MaxPosition);
  }
  SUBCASE("open order cap (new only, not replace)") {
    in.open_orders = 4;
    CHECK(risk.check_new(ok, inst, in) == RejectReason::MaxOpenOrders);
    Order existing{};
    existing.qty = Qty::from_int(1);
    CHECK(risk.check_replace(ok, existing, inst, in) == RejectReason::None);
  }
  SUBCASE("self trade prevention") {
    in.best_own_opposite = Price::from_decimal("99.5").value();  // our ask at 99.5
    CHECK(risk.check_new(intent(Side::Buy, "99.5", "1"), inst, in) ==
          RejectReason::SelfTradePrevention);
    CHECK(risk.check_new(intent(Side::Buy, "99.49", "1"), inst, in) == RejectReason::None);
    in.best_own_opposite = Price::from_decimal("100.5").value();  // our bid at 100.5
    CHECK(risk.check_new(intent(Side::Sell, "100.5", "1"), inst, in) ==
          RejectReason::SelfTradePrevention);
    CHECK(risk.check_new(intent(Side::Sell, "100.51", "1"), inst, in) == RejectReason::None);
    RiskLimits l = limits();
    l.stp = false;
    risk.set_limits(l, now);
    CHECK(risk.check_new(intent(Side::Sell, "100.5", "1"), inst, in) == RejectReason::None);
  }
  SUBCASE("rate limit last; tokens only consumed on pass") {
    RiskLimits l = limits();
    l.orders_per_sec = 10;
    l.burst = 2;
    risk.set_limits(l, now);
    CHECK(risk.check_new(ok, inst, in) == RejectReason::None);  // token 1
    CHECK(risk.check_new(intent(Side::Buy, "98", "1"), inst, in) ==
          RejectReason::PriceCollar);  // no token used
    CHECK(risk.check_new(ok, inst, in) == RejectReason::None);
    CHECK(risk.check_new(ok, inst, in) == RejectReason::RateLimit);
    in.now = now + milliseconds(100);
    CHECK(risk.check_new(ok, inst, in) == RejectReason::None);
    CHECK(risk.stats().rejects[static_cast<int>(RejectReason::RateLimit)] == 1);
  }
  SUBCASE("a pool order's account and primary come after the other checks, before the bucket") {
    RiskLimits l = limits();
    l.orders_per_sec = 10;
    l.burst = 1;
    risk.set_limits(l, now);
    in.account_full = true;
    CHECK(risk.check_new(intent(Side::Buy, "98", "1"), inst, in) == RejectReason::PriceCollar);
    CHECK(risk.check_new(ok, inst, in) == RejectReason::RateLimit);
    in.primary_killed = true;
    CHECK(risk.check_new(ok, inst, in) == RejectReason::VenueKilled);
    in.balance_short = true;
    CHECK(risk.check_new(ok, inst, in) == RejectReason::BalanceShort);
    // None of them took the one token.
    CHECK(risk.bucket().tokens() == 1);
    in = RiskInputs{};
    in.now = now;
    in.position = &pos;
    CHECK(risk.check_new(ok, inst, in) == RejectReason::None);
    CHECK(risk.check_new(ok, inst, in) == RejectReason::RateLimit);
  }
  SUBCASE("max loss trips the kill switch") {
    CHECK_FALSE(risk.on_pnl(Notional::from_int(-999)));
    CHECK(risk.on_pnl(Notional::from_int(-1000)));
    CHECK(risk.killed());
    CHECK(risk.check_new(ok, inst, in) == RejectReason::KillSwitch);
  }
  SUBCASE("market orders skip price checks and use mid for notional") {
    auto mkt = intent(Side::Buy, "0", "1");
    mkt.type = OrderType::Market;
    CHECK(risk.check_new(mkt, inst, in) == RejectReason::None);
  }
}

TEST_CASE("core.risk: portfolio exposure caps what a new order may add") {
  const Instrument inst = make_inst();
  RiskLimits l = limits();
  l.max_gross_notional = Notional::from_int(10'000);
  const Timestamp now{seconds(100).ns};
  RiskEngine r(l, now);
  r.on_book(InstrumentId{0}, Price::from_decimal("100").value(), now);
  r.on_trade(InstrumentId{0}, Price::from_decimal("100").value());

  Position flat{};
  RiskInputs in{now, &flat, Notional::from_int(9'500), Notional{}, Qty{}, 0, Price{}};
  // 100 * 4 = 400 on top of 9,500 fits; 100 * 6 = 600 does not.
  CHECK(r.check_new(intent(Side::Buy, "100", "4"), inst, in) == RejectReason::None);
  CHECK(r.check_new(intent(Side::Buy, "100", "6"), inst, in) == RejectReason::MaxGrossNotional);

  // The part of an order that takes the instrument's position towards zero is never refused by
  // the portfolio caps; what goes past zero is checked as a new order would be.
  Position longs{};
  longs.qty = Qty::from_int(5);
  longs.avg_px = Price::from_decimal("100").value();
  RiskInputs reducing{now, &longs, Notional::from_int(9'800), Notional{}, Qty{}, 0, Price{}};
  CHECK(r.check_new(intent(Side::Sell, "100", "3"), inst, reducing) == RejectReason::None);
  CHECK(r.check_new(intent(Side::Sell, "100", "5"), inst, reducing) == RejectReason::None);
  // 7 opens 2 short: 9,800 + 200 is the cap. 8 opens 3: 10,100.
  CHECK(r.check_new(intent(Side::Sell, "100", "7"), inst, reducing) == RejectReason::None);
  CHECK(r.check_new(intent(Side::Sell, "100", "8"), inst, reducing) ==
        RejectReason::MaxGrossNotional);
  // Sells of 2 already open close that much first, as for max_position: 3 more is exactly flat,
  // 6 more opens 3.
  reducing.open_same_side = Qty::from_int(2);
  CHECK(r.check_new(intent(Side::Sell, "100", "3"), inst, reducing) == RejectReason::None);
  CHECK(r.check_new(intent(Side::Sell, "100", "6"), inst, reducing) ==
        RejectReason::MaxGrossNotional);
  // A replace of one of them leaves its leaves out.
  Order existing{};
  existing.side = Side::Sell;
  existing.qty = Qty::from_int(2);
  CHECK(r.check_replace(intent(Side::Sell, "100", "7"), existing, inst, reducing) ==
        RejectReason::None);
}

TEST_CASE("core.risk: an order through zero is not a reduction for the exposure caps") {
  // Long 1, selling 100: 1 closes, 99 open a short the caps see.
  const Instrument inst = make_inst();
  RiskLimits l = limits();
  l.max_order_qty = Qty{};
  l.max_position = Qty{};
  l.max_gross_notional = Notional::from_int(5'000);
  const Timestamp now{seconds(100).ns};
  RiskEngine gross(l, now);
  gross.on_book(InstrumentId{0}, Price::from_decimal("100").value(), now);
  gross.on_trade(InstrumentId{0}, Price::from_decimal("100").value());
  Position long1{};
  long1.qty = Qty::from_int(1);
  long1.avg_px = Price::from_decimal("100").value();
  RiskInputs in{now, &long1, Notional::from_int(100), Notional::from_int(100), Qty{}, 0, Price{}};
  CHECK(gross.check_new(intent(Side::Sell, "100", "100"), inst, in) ==
        RejectReason::MaxGrossNotional);
  CHECK(gross.check_new(intent(Side::Sell, "100", "1"), inst, in) == RejectReason::None);
  CHECK(gross.check_new(intent(Side::Sell, "100", "0.5"), inst, in) == RejectReason::None);

  l.max_gross_notional = Notional{};
  l.max_net_notional = Notional::from_int(5'000);
  RiskEngine net(l, now);
  net.on_book(InstrumentId{0}, Price::from_decimal("100").value(), now);
  net.on_trade(InstrumentId{0}, Price::from_decimal("100").value());
  // The whole order moves the net: +100 to -9,900.
  CHECK(net.check_new(intent(Side::Sell, "100", "100"), inst, in) == RejectReason::MaxNetNotional);
  CHECK(net.check_new(intent(Side::Sell, "100", "1"), inst, in) == RejectReason::None);
  // Hedged elsewhere (net -4,950 with this long 1): the exact close still passes, though the
  // net it leaves (-5,050) is past the cap; one lot more opens a short and is refused.
  in.net_exposure = Notional::from_int(-4'950);
  CHECK(net.check_new(intent(Side::Sell, "100", "1"), inst, in) == RejectReason::None);
  CHECK(net.check_new(intent(Side::Sell, "100", "1.001"), inst, in) ==
        RejectReason::MaxNetNotional);
}

TEST_CASE("core.risk: the net cap lets a hedged pair through and stops a one-way build") {
  const Instrument inst = make_inst();
  RiskLimits l = limits();
  l.max_net_notional = Notional::from_int(1'000);
  const Timestamp now{seconds(100).ns};
  RiskEngine r(l, now);
  r.on_book(InstrumentId{0}, Price::from_decimal("100").value(), now);
  r.on_trade(InstrumentId{0}, Price::from_decimal("100").value());

  Position flat{};
  // Short 9,000 of something else: buying 500 more brings the net towards zero.
  RiskInputs hedging{
      now, &flat, Notional::from_int(9'000), Notional::from_int(-9'000), Qty{}, 0, Price{}};
  CHECK(r.check_new(intent(Side::Buy, "100", "5"), inst, hedging) == RejectReason::None);

  RiskInputs one_way{
      now, &flat, Notional::from_int(900), Notional::from_int(900), Qty{}, 0, Price{}};
  CHECK(r.check_new(intent(Side::Buy, "100", "5"), inst, one_way) == RejectReason::MaxNetNotional);
}

TEST_CASE("core.position: exposure totals follow the positions and their marks") {
  Instrument inst = make_inst();
  inst.contract_multiplier = Qty::from_int(1);
  PositionTracker t;
  CHECK(t.gross_exposure().is_zero());

  t.on_fill(InstrumentId{0},
            Side::Buy,
            Price::from_decimal("100").value(),
            Qty::from_int(2),
            Notional{},
            inst);
  CHECK(t.gross_exposure() == Notional::from_int(200));  // valued at the fill price
  CHECK(t.net_exposure() == Notional::from_int(200));

  t.mark(InstrumentId{0}, Price::from_decimal("110").value(), inst);
  CHECK(t.gross_exposure() == Notional::from_int(220));

  t.on_fill(InstrumentId{0},
            Side::Sell,
            Price::from_decimal("110").value(),
            Qty::from_int(4),
            Notional{},
            inst);  // flips to short 2
  CHECK(t.gross_exposure() == Notional::from_int(220));
  CHECK(t.net_exposure() == Notional::from_int(-220));

  t.reset(InstrumentId{0});
  CHECK(t.gross_exposure().is_zero());
  CHECK(t.net_exposure().is_zero());
}

TEST_CASE("core.risk: reduce-only passes an order that leaves the position nearer zero") {
  // Long 10 (raw units of 1): closing, and through zero by less than it closes, pass.
  CHECK(nearer_zero(10, Side::Sell, 0, 10));
  CHECK(nearer_zero(10, Side::Sell, 0, 15));
  CHECK_FALSE(nearer_zero(10, Side::Sell, 0, 20));  // short 10: no nearer zero
  CHECK_FALSE(nearer_zero(10, Side::Buy, 0, 1));
  CHECK_FALSE(nearer_zero(0, Side::Buy, 0, 1));
  CHECK_FALSE(nearer_zero(0, Side::Sell, 0, 1));
  // Our open sells of 6 take their share of the way first: 4 left to close.
  CHECK(nearer_zero(10, Side::Sell, 6, 4));
  CHECK(nearer_zero(10, Side::Sell, 6, 7));
  CHECK_FALSE(nearer_zero(10, Side::Sell, 6, 8));
  CHECK_FALSE(nearer_zero(10, Side::Sell, 10, 1));
  CHECK(nearer_zero(-10, Side::Buy, 0, 12));
  CHECK_FALSE(nearer_zero(-10, Side::Sell, 0, 1));
}

TEST_CASE("core.risk: reduce-only refuses new orders and replaces that add") {
  const Instrument inst = make_inst();
  RiskLimits l = limits();
  l.max_position = Qty{};
  const Timestamp now{seconds(100).ns};
  RiskEngine risk(l, now);
  risk.on_book(inst.id, Price::from_int(100), now);
  risk.on_trade(inst.id, Price::from_int(100));
  Position pos{};
  pos.qty = Qty::from_int(2);
  RiskInputs in{now, &pos, Notional{}, Notional{}, Qty{}, 0, Price{}};
  in.reduce_only = true;
  CHECK(risk.check_new(intent(Side::Buy, "100", "0.1"), inst, in) == RejectReason::ReduceOnly);
  CHECK(risk.check_new(intent(Side::Sell, "100", "2"), inst, in) == RejectReason::None);
  CHECK(risk.check_new(intent(Side::Sell, "100", "3"), inst, in) == RejectReason::None);
  CHECK(risk.check_new(intent(Side::Sell, "100", "4"), inst, in) == RejectReason::ReduceOnly);
  // Open sells of 2 already close the position: one more sell would open a short.
  in.open_same_side = Qty::from_int(2);
  CHECK(risk.check_new(intent(Side::Sell, "100", "1"), inst, in) == RejectReason::ReduceOnly);
  // A replace of that order leaves its own leaves out: it may move or shrink.
  Order existing{};
  existing.instrument = inst.id;
  existing.side = Side::Sell;
  existing.qty = Qty::from_int(2);
  CHECK(risk.check_replace(intent(Side::Sell, "101", "2"), existing, inst, in) ==
        RejectReason::None);
  CHECK(risk.check_replace(intent(Side::Sell, "101", "5"), existing, inst, in) ==
        RejectReason::ReduceOnly);
  // Off: the same order passes.
  in.reduce_only = false;
  CHECK(risk.check_new(intent(Side::Buy, "100", "0.1"), inst, in) == RejectReason::None);
  // A flatten's order carries no position and is never refused by it.
  in.reduce_only = true;
  in.position = nullptr;
  CHECK(risk.check_new(intent(Side::Buy, "100", "0.1"), inst, in) == RejectReason::None);
}
