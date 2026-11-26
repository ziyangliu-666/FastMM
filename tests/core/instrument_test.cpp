#include "fastmm/core/instrument.hpp"

#include "test_support.hpp"

using namespace fastmm;

namespace {
Instrument make(const char* sym, VenueId venue = VenueId{0}) {
  Instrument i{};
  i.symbol = sym;
  i.venue = venue;
  i.asset_class = AssetClass::Spot;
  i.flags = Instrument::kEnabled;
  i.tick = Price::from_decimal("0.01").value();
  i.lot = Qty::from_decimal("0.001").value();
  i.min_qty = Qty::from_decimal("0.001").value();
  i.max_qty = Qty::from_int(1000);
  i.min_notional = Notional::from_int(5);
  return i;
}
}  // namespace

TEST_CASE("core.instrument: layout and helpers") {
  static_assert(sizeof(Instrument) == 128);
  Instrument i = make("BTCUSDT");
  CHECK(i.enabled());
  CHECK(i.round_price(Price::from_decimal("100.129").value(), Side::Buy) ==
        Price::from_decimal("100.12").value());
  CHECK(i.round_price(Price::from_decimal("100.121").value(), Side::Sell) ==
        Price::from_decimal("100.13").value());
  CHECK(i.round_qty(Qty::from_decimal("1.23456").value()) == Qty::from_decimal("1.234").value());
  CHECK(i.valid_price(Price::from_decimal("100.12").value()));
  CHECK_FALSE(i.valid_price(Price::from_decimal("100.123").value()));
  CHECK_FALSE(i.valid_price(Price{}));
  CHECK(i.valid_qty(Qty::from_decimal("0.5").value()));
  CHECK_FALSE(i.valid_qty(Qty::from_decimal("0.0005").value()));  // below min & off lot
  CHECK_FALSE(i.valid_qty(Qty::from_int(1001)));
  CHECK(i.notional(Price::from_int(50000), Qty::from_decimal("0.1").value()) ==
        Notional::from_int(5000));
  CHECK(i.pnl_per_tick() == Notional::from_decimal("0.01").value());
  i.contract_multiplier = Qty::from_int(100);
  CHECK(i.notional(Price::from_int(10), Qty::from_int(2)) == Notional::from_int(2000));
  CHECK(i.pnl_per_tick() == Notional::from_int(1));
  CHECK_FALSE(i.is_derivative());
}

TEST_CASE("core.instrument_table: dense ids and symbol lookup") {
  InstrumentTable t;
  auto a = t.add(make("BTCUSDT"));
  auto b = t.add(make("ETHUSDT"));
  auto c = t.add(make("BTCUSDT", VenueId{1}));  // same symbol other venue OK
  REQUIRE(a);
  REQUIRE(b);
  REQUIRE(c);
  CHECK(a->value == 0);
  CHECK(b->value == 1);
  CHECK(c->value == 2);
  CHECK(t.size() == 3);
  CHECK(t.get(*b).symbol == "ETHUSDT");
  CHECK(t[*a].id == *a);
  const Instrument* f = t.find(VenueId{1}, "BTCUSDT");
  REQUIRE(f != nullptr);
  CHECK(f->id == *c);
  CHECK(t.find(VenueId{0}, "XRPUSDT") == nullptr);
  CHECK(t.add(make("BTCUSDT")).error() == InstrumentError::DuplicateSymbol);
  Instrument bad = make("");
  CHECK(t.add(bad).error() == InstrumentError::EmptySymbol);
  bad = make("X");
  bad.tick = Price{};
  CHECK(t.add(bad).error() == InstrumentError::InvalidTick);
  bad = make("Y");
  bad.lot = Qty{};
  CHECK(t.add(bad).error() == InstrumentError::InvalidLot);
  int n = 0;
  for (const auto& inst : t) {
    CHECK(inst.id.value == static_cast<std::uint32_t>(n));
    ++n;
  }
  CHECK(n == 3);
  const ScopedInstrumentCapacity restore(max_instruments());  // as it was, after this test
  // No fixed cap: a table grows past the 256 instruments of earlier builds, and raises the
  // process's capacity (core/capacity.hpp) with it.
  for (int k = 0; k < 600; ++k) REQUIRE(t.add(make(("S" + std::to_string(k)).c_str())));
  CHECK(t.size() == 603);
  CHECK(max_instruments() >= 603);
  CHECK(t.find(VenueId{0}, "S599")->id.value == 602);
  // A table given a capacity refuses past it.
  InstrumentTable small(2);
  CHECK(small.add(make("A")));
  CHECK(small.add(make("B")));
  CHECK(small.add(make("C")).error() == InstrumentError::TableFull);
}

// PnL totals and [risk] max_loss are one currency-less Notional, so a table must not mix
// settlement currencies; fastmm-live refuses such a configuration when max_loss is set.
TEST_CASE("core.instrument_table: settlement_mix finds instruments of different currencies") {
  const auto with = [](const char* sym, const char* quote, bool inverse, bool enabled = true) {
    Instrument i = make(sym);
    static_cast<void>(i.base.assign("BTC"));
    static_cast<void>(i.quote.assign(quote));
    i.flags = static_cast<std::uint8_t>((enabled ? Instrument::kEnabled : 0) |
                                        (inverse ? Instrument::kInverse : 0));
    return i;
  };
  SUBCASE("one currency") {
    InstrumentTable t;
    REQUIRE(t.add(with("BTCUSDT", "USDT", false)));
    REQUIRE(t.add(with("ETHUSDT", "USDT", false)));
    CHECK_FALSE(t.settlement_mix().mixed());
  }
  SUBCASE("linear and inverse") {
    InstrumentTable t;
    REQUIRE(t.add(with("BTCUSDT", "USDT", false)));
    REQUIRE(t.add(with("BTC-PERPETUAL", "USD", true)));
    const SettlementMix m = t.settlement_mix();
    REQUIRE(m.mixed());
    CHECK(m.first->symbol == "BTCUSDT");
    CHECK(m.other->symbol == "BTC-PERPETUAL");
    CHECK(m.first->settlement_ccy() == "USDT");
    CHECK(m.other->settlement_ccy() == "BTC");
  }
  SUBCASE("an inverse perpetual and a coin-quoted option settle alike") {
    InstrumentTable t;
    REQUIRE(t.add(with("BTC-PERPETUAL", "USD", true)));
    REQUIRE(t.add(with("BTC-30SEP26-84000-C", "BTC", false)));
    CHECK_FALSE(t.settlement_mix().mixed());
  }
  SUBCASE("unnamed currencies: linear and inverse differ") {
    InstrumentTable t;
    Instrument a = make("A");
    Instrument b = make("B");
    a.flags = Instrument::kEnabled;
    b.flags = static_cast<std::uint8_t>(Instrument::kEnabled | Instrument::kInverse);
    REQUIRE(t.add(a));
    REQUIRE(t.add(b));
    CHECK(t.settlement_mix().mixed());
  }
  SUBCASE("two quote currencies") {
    InstrumentTable t;
    REQUIRE(t.add(with("BTCUSDT", "USDT", false)));
    REQUIRE(t.add(with("BTCUSDC", "USDC", false)));
    CHECK(t.settlement_mix().mixed());
  }
  SUBCASE("a disabled instrument does not count") {
    InstrumentTable t;
    REQUIRE(t.add(with("BTCUSDT", "USDT", false)));
    REQUIRE(t.add(with("BTC-PERPETUAL", "USD", true, /*enabled=*/false)));
    CHECK_FALSE(t.settlement_mix().mixed());
  }
  CHECK_FALSE(InstrumentTable{}.settlement_mix().mixed());  // empty
}
