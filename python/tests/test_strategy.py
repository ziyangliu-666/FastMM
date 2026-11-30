"""The Python strategy API: hooks, parameters, context, views (ADR-0012, section 7)."""

import math
import warnings

import pytest

import fastmm
from conftest import FIXTURE_FMJ
from fastmm import BUY, SELL, Param, Strategy


def _cfg(example_config, seconds=10):
    cfg = example_config.copy()
    cfg.clear_params()
    cfg.duration_s = seconds
    return cfg


# ---- hooks ---------------------------------------------------------------------------------------

def test_only_defined_hooks_are_looked_up_and_called(example_config):
    looked_up = []

    class OnlyBook(Strategy):
        def __getattribute__(self, name):
            if name.startswith("on_"):
                looked_up.append(name)
            return object.__getattribute__(self, name)

        def on_book(self, ctx, inst, book):
            self.books = self.__dict__.get("books", 0) + 1

    s = OnlyBook()
    r = fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=s)
    assert OnlyBook.hooks() == ("on_book",)
    assert set(looked_up) == {"on_book"}
    assert s.books == r.engine_stats()["book_updates"] > 0


def test_every_hook_name_and_order_matches_the_cpp_table():
    class All(Strategy):
        def on_quoting(self, ctx, enabled): ...
        def on_start(self, ctx): ...
        def on_stop(self, ctx): ...
        def on_book(self, ctx, inst, book): ...
        def on_book_ticker(self, ctx, inst, msg): ...
        def on_trade(self, ctx, inst, trade): ...
        def on_option_ticker(self, ctx, inst, msg): ...
        def on_fill(self, ctx, fill): ...
        def on_order_update(self, ctx, update): ...
        def on_timer(self, ctx, timer_id, tag): ...
        def on_connection(self, ctx, msg): ...
        def on_balance(self, ctx, msg): ...
        def on_perp_state(self, ctx, inst, msg): ...
        def on_risk_reject(self, ctx, reject): ...
        def on_instrument_rules(self, ctx, inst): ...
        def on_instrument(self, ctx, inst, kind, tier): ...

    assert All.hooks() == tuple(fastmm.strategy.HOOKS)
    assert All.hooks()[0] == "on_start" and All.hooks()[-1] == "on_instrument"


def test_an_instrument_says_whether_the_venue_trades_it(example_config):
    class Watch(Strategy):
        def on_book(self, ctx, inst, book):
            self.trading = inst.trading

    s = Watch()
    fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=s)
    assert s.trading is True


def test_hook_signatures_and_near_misses_are_checked(example_config):
    class Wrong(Strategy):
        def on_trade(self, ctx, trade):
            pass

    with pytest.raises(TypeError, match=r"on_trade has the wrong signature; expected "
                                        r"on_trade\(self, ctx, inst, trade\)"):
        fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=Wrong)

    class Defaults(Strategy):  # extra parameters with defaults are fine
        def on_timer(self, ctx, timer_id, tag, extra=None):
            pass

    assert Defaults.hooks() == ("on_timer",)

    class Static(Strategy):
        @staticmethod
        def on_book(ctx, inst, book):
            pass

    with pytest.raises(TypeError, match="must be a method"):
        Static.hooks()

    class Near(Strategy):
        def on_fills(self, ctx, fill):
            pass

    with pytest.warns(UserWarning, match="on_fills is not a hook; did you mean on_fill"):
        assert Near.hooks() == ()

    class Allowed(Near):
        fastmm_allow_near_miss_names = True

    with warnings.catch_warnings():
        warnings.simplefilter("error")
        assert Allowed.hooks() == ()


# ---- parameters ----------------------------------------------------------------------------------

def _mirror_of(name):
    """A Python class whose Params copy the int / double / bool parameters of a C++ strategy."""
    attrs = {}
    for p in fastmm.strategies()[name]:
        if p["type"] in ("int", "double", "bool"):
            attrs[p["name"]] = Param(p["default"], min=p["min"], max=p["max"], doc=p["doc"])
    return type("Mirror", (Strategy,), attrs)


def _error(cfg, strategy, params):
    with pytest.raises(ValueError) as e:
        fastmm.run_backtest(cfg, data=FIXTURE_FMJ, strategy=strategy, params=params)
    return str(e.value)


@pytest.mark.parametrize(
    "key, value",
    [
        ("gamma", 1000.0),
        ("gamma", 0.0),
        ("gamma", "abc"),
        ("gamma", "nan"),
        ("gamma", "1e3"),
        ("kappa", "1e7"),
        ("sigma_init", -1.5),
        ("min_half_spread_ticks", 2.5),
        ("min_half_spread_ticks", "-1"),
        ("min_half_spread_ticks", True),
        ("estimate_kappa", "maybe"),
        ("estimate_kappa", 2),
        ("no_such_parameter", 1),
    ],
)
def test_parameter_errors_match_the_cpp_messages(example_config, key, value):
    cfg = _cfg(example_config)
    cpp = _error(cfg, "avellaneda_stoikov", {key: value})
    mirror = _mirror_of("avellaneda_stoikov")
    py = _error(cfg, mirror, {key: value})
    assert cpp.startswith("avellaneda_stoikov: ")
    assert py.startswith("py:Mirror: ")
    assert py[len("py:Mirror: "):] == cpp[len("avellaneda_stoikov: "):]


def test_valid_parameters_parse_like_cpp(example_config):
    mirror = _mirror_of("avellaneda_stoikov")
    s = mirror()
    s.configure({"gamma": "2.5e-1", "min_half_spread_ticks": "3e0", "estimate_kappa": "yes",
                 "kappa": 7})
    assert s.gamma == 0.25 and isinstance(s.gamma, float)
    assert s.min_half_spread_ticks == 3 and isinstance(s.min_half_spread_ticks, int)
    assert s.estimate_kappa is True
    assert s.kappa == 7.0 and isinstance(s.kappa, float)
    assert s.param_values()["gamma"] == "0.25"


def test_params_schema_validate_and_assignment(example_config):
    class V(Strategy):
        a = Param(1, min=0, max=10, doc="first")
        b = Param(2.5, max=10.0)
        flag = Param(False)

        def validate(self):
            return "a must not exceed b" if self.a > self.b else None

    assert V.schema() == [
        {"name": "a", "type": "int", "default": 1, "min": 0, "max": 10, "doc": "first"},
        {"name": "b", "type": "double", "default": 2.5, "min": None, "max": 10.0, "doc": ""},
        {"name": "flag", "type": "bool", "default": False, "min": False, "max": True, "doc": ""},
    ]
    assert V.strategy_name() == "py:" + V.__qualname__
    cfg = _cfg(example_config)
    msg = _error(cfg, V, {"a": 5})
    assert msg == f"py:{V.__qualname__}: a must not exceed b"
    assert _error(cfg, V, {"b": 11}).endswith("parameter 'b': value 11 outside [-inf, 10]")

    s = V()
    with pytest.raises(ValueError, match="a must not exceed b"):
        s.configure({"a": 5})
    assert s.a == 1  # unchanged after an error
    with pytest.raises(ValueError, match=r"parameter 'a': value 11 outside \[0, 10\]"):
        s.a = 11
    s.a = 2
    assert s.a == 2 and V().a == 1
    with pytest.raises(TypeError):
        Param("text")
    with pytest.raises(ValueError, match="outside"):
        Param(5, min=6)


def test_config_params_and_params_argument_are_merged(example_config):
    class P(Strategy):
        half_spread_bps = Param(1.0)
        levels = Param(1)
        quote_qty = Param(0.01)
        skew_bps_per_unit = Param(0.0)
        max_inventory = Param(0.0)
        requote_threshold_ticks = Param(0)
        pull_on_stale_ms = Param(0)
        level_step_ticks = Param(1)

    s = P()
    r = fastmm.run_backtest(example_config, data=FIXTURE_FMJ, strategy=s, params={"levels": 3})
    assert s.levels == 3 and s.quote_qty == 0.002  # from the TOML file
    assert r.params["levels"] == "3" and r.params["quote_qty"] == "0.002"

    cfg = example_config.copy()
    cfg.set_param("levels", 2)
    by_cfg = fastmm.run_backtest(cfg, data=FIXTURE_FMJ, strategy="basic_mm")
    by_arg = fastmm.run_backtest(example_config, data=FIXTURE_FMJ, strategy="basic_mm",
                                 params={"levels": 2})
    assert by_arg.outbound_sha256 == by_cfg.outbound_sha256
    assert example_config.params["levels"] == "1"  # the caller's config is not modified


# ---- entry point ---------------------------------------------------------------------------------

def test_strategy_argument_forms(example_config):
    class Noop(Strategy):
        def on_start(self, ctx):
            self.started = True

    cfg = _cfg(example_config)
    r = fastmm.run_backtest(cfg, FIXTURE_FMJ, Noop)  # positional, class: fresh instance
    assert r.strategy == "py:" + Noop.__qualname__ and r.outbound_messages == 0
    s = Noop()
    fastmm.run_backtest(cfg, FIXTURE_FMJ, strategy=s)
    assert s.started
    with pytest.raises(ValueError, match="already run"):
        fastmm.run_backtest(cfg, FIXTURE_FMJ, strategy=s)
    with pytest.raises(TypeError, match="registered strategy name"):
        fastmm.run_backtest(cfg, FIXTURE_FMJ, strategy=42)
    with pytest.raises(TypeError, match="registered strategy name"):
        fastmm.run_backtest(cfg, FIXTURE_FMJ, strategy=object)
    with pytest.raises(ValueError, match="unknown parameter 'x'"):
        fastmm.sweep(cfg, {"x": [1]}, data=FIXTURE_FMJ, strategy=Noop)


# ---- context and views ---------------------------------------------------------------------------

def test_set_quotes_rounds_prices_passively_and_quantities_down(example_config):
    class Rounding(Strategy):
        def on_book(self, ctx, inst, book):
            if hasattr(self, "accepted") or not book.valid:
                return
            bb, ba = book.best_bid_raw[0], book.best_ask_raw[0]
            tick = inst.tick_raw
            self.expected = {BUY: bb - 2 * tick, SELL: ba + 2 * tick}
            self.accepted = ctx.set_quotes(
                inst, [((bb - 1_300_000) / 1e8, 0.0020001)], [((ba + 1_300_000) / 1e8, 0.0020009)])
            bid = ctx.working_quote(inst, BUY)
            self.bid = (bid.price_raw, bid.qty_raw, bid.side, bid.state)

    s = Rounding()
    r = fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=s)
    assert s.accepted
    assert s.bid == (s.expected[BUY], 200_000, BUY, "PendingNew")
    new = r.orders["kind"] == 0
    sent = dict(zip(r.orders["side"][new][:2].tolist(), r.orders["price"][new][:2].tolist()))
    assert sent == s.expected
    assert r.orders["qty"][new][:2].tolist() == [200_000, 200_000]


def test_set_quotes_argument_errors(example_config):
    class Bad(Strategy):
        def on_book(self, ctx, inst, book):
            if hasattr(self, "errors") or not book.valid:
                return
            self.errors = {}
            px = book.best_bid[0] - 1.0

            def capture(key, fn):
                try:
                    self.errors[key] = ("ok", fn())
                except Exception as e:  # noqa: BLE001
                    self.errors[key] = (type(e).__name__, str(e))

            capture("nine", lambda: ctx.set_quotes(inst, [(px - i, 0.001) for i in range(9)]))
            capture("nan_price", lambda: ctx.set_quotes(inst, [(math.nan, 0.001)]))
            capture("inf_qty", lambda: ctx.set_quotes(inst, None, [(px + 3, math.inf)]))
            capture("negative_qty", lambda: ctx.set_quotes(inst, [(px, -0.001)]))
            capture("negative_raw_qty", lambda: ctx.set_quotes_raw(inst, [(int(px * 1e8), -1)]))
            capture("raw_float", lambda: ctx.set_quotes_raw(inst, [(1.5, 100)]))
            capture("not_pair", lambda: ctx.set_quotes(inst, [(px,)]))
            capture("not_sequence", lambda: ctx.set_quotes(inst, 5))
            capture("unknown_instrument", lambda: ctx.set_quotes(7, []))
            capture("bad_side", lambda: ctx.open_qty(inst, 2))
            capture("dropped", lambda: ctx.set_quotes(inst, [(0.0, 0.001), (px, 0.0)], []))
            capture("quote_tag", lambda: ctx.send(inst, BUY, px, 0.001, tag=0x5100_0001))
            capture("unknown_replace", lambda: ctx.replace(123456, px, 0.001))
            capture("unknown_cancel", lambda: ctx.cancel(123456))
            capture("zero_timer", lambda: ctx.every(0))
            capture("randint", lambda: ctx.randint(5, 1))

    s = Bad()
    fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=s)
    e = s.errors
    assert e["nine"] == ("ValueError", "fastmm: bids has 9 levels; at most 8 per side")
    assert e["nan_price"][0] == "ValueError" and "bids[0] price must be finite" in e["nan_price"][1]
    assert e["inf_qty"][0] == "ValueError" and "asks[0] qty must be finite" in e["inf_qty"][1]
    assert e["negative_qty"] == ("ValueError", "fastmm: bids[0] qty is negative")
    assert e["negative_raw_qty"] == ("ValueError", "fastmm: bids[0] qty is negative")
    assert e["raw_float"][0] == "TypeError" and "int raw value" in e["raw_float"][1]
    assert e["not_pair"][0] == "TypeError" and "(price, qty) pair" in e["not_pair"][1]
    assert e["not_sequence"][0] == "TypeError"
    assert e["unknown_instrument"][0] == "ValueError" and "not in the instrument table" in e[
        "unknown_instrument"][1]
    assert e["bad_side"][0] == "ValueError" and "fastmm.BUY" in e["bad_side"][1]
    assert e["dropped"] == ("ok", True)  # like DesiredQuotes::bid: non-positive levels dropped
    assert e["quote_tag"] == ("OrderRejected", "order rejected: InvalidTag")
    assert e["unknown_replace"] == ("OrderRejected", "order rejected: UnknownOrder")
    assert e["unknown_cancel"] == ("ok", False)
    assert e["zero_timer"][0] == "ValueError"
    assert e["randint"][0] == "ValueError"


def test_context_api(example_config):
    class Probe(Strategy):
        def on_start(self, ctx):
            (inst,) = ctx.instruments
            self.inst = inst
            self.start_ns = ctx.now_ns
            self.ids = (ctx.instrument(0) is inst, ctx.instrument(inst) is inst,
                        ctx.contains(0), ctx.contains(inst), ctx.contains(1), ctx.contains(-1))
            self.flags = (ctx.quoting_enabled, ctx.killed)
            self.random = [ctx.random() for _ in range(3)] + [ctx.randint(1, 6) for _ in range(3)]
            self.once = ctx.once(1_000_000, tag=7)
            self.every = ctx.every(500_000_000, tag=2**63)
            self.cancelled = ctx.cancel_timer(ctx.once(5_000_000_000))
            self.timers = []

        def on_timer(self, ctx, timer_id, tag):
            self.timers.append((timer_id, tag))
            if len(self.timers) == 3:
                ctx.cancel_timer(self.every)

        def on_book(self, ctx, inst, book):
            if hasattr(self, "order_id") or not book.valid:
                return
            p = ctx.position(inst)
            self.book = (book.instrument, book.mid, book.mid_raw, book.spread_raw, book.best_bid,
                         book.best_bid_raw, book.level(BUY, 0), book.level_raw(SELL, 0),
                         book.depth(BUY) > 0, book.last_update_ns == ctx.now_ns,
                         book.microprice() > 0, -1.0 <= book.imbalance(5) <= 1.0,
                         book.level(BUY, 1000))
            self.position = (p.qty, p.qty_raw, p.fills, p.instrument)
            price = book.best_bid[0] - 5.0
            self.order_id = ctx.send(inst, BUY, price, 0.001, post_only=True, tag=42)
            o = ctx.order(self.order_id)
            self.order = (o.id, o.side, o.state, o.price, o.qty_raw, o.user_tag, o.post_only)
            self.open_qty = (ctx.open_qty(inst, BUY), ctx.open_qty_raw(inst, SELL))
            self.portfolio = ctx.portfolio().net

        def on_order_update(self, ctx, u):
            if u.order_id == getattr(self, "order_id", None) and u.state == "Live" and \
                    not hasattr(self, "live"):
                self.live = (u.instrument, u.side, u.prev_state, u.user_tag, u.known, u.leaves_raw)
                self.cancel_ok = ctx.cancel(u.order_id)

        def on_stop(self, ctx):
            self.stop_ns = ctx.now_ns

    s = Probe()
    fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=s)
    inst = s.inst
    assert (inst.id, inst.symbol, inst.venue, inst.base, inst.quote) == (0, "BTCUSDT", 0, "BTC",
                                                                         "USDT")
    assert (inst.tick, inst.tick_raw, inst.lot_raw, inst.asset_class) == (0.01, 1_000_000, 1_000,
                                                                          "Spot")
    assert inst == 0 and hash(inst) == 0 and int(inst) == 0 and [10, 20][inst] == 10
    assert inst.round_price(60000.005, BUY) == 60000.0
    assert inst.round_price(60000.005, SELL) == 60000.01
    assert inst.round_qty_raw(200_999) == 200_000
    assert s.ids == (True, True, True, True, False, False)
    assert s.flags == (True, False)
    assert all(0.0 <= x < 1.0 for x in s.random[:3]) and all(1 <= x <= 6 for x in s.random[3:])
    assert s.cancelled is True
    assert (s.once, 7) in s.timers and s.timers.count((s.every, 2**63)) == 2
    mid, mid_raw = s.book[1], s.book[2]
    assert s.book[0] == 0 and mid_raw > 0 and mid == mid_raw / 1e8
    assert s.book[4] == (s.book[5][0] / 1e8, s.book[5][1] / 1e8) and s.book[6] == s.book[4]
    assert s.book[8:12] == (True, True, True, True) and s.book[12] == (0.0, 0.0)
    assert s.position == (0.0, 0, 0, 0)
    assert s.order[1:3] == (BUY, "PendingNew") and s.order[4:] == (100_000, 42, True)
    assert s.open_qty == (0.001, 0)
    assert s.live[:3] == (0, BUY, "PendingNew") and s.live[3:] == (42, True, 100_000)
    assert s.cancel_ok is True
    assert s.stop_ns >= s.start_ns

    t = Probe()
    fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=t)
    assert t.random == s.random  # the engine RNG is seeded



def test_fees_risk_headroom_and_venue_health(example_config):
    class Probe(Strategy):
        def on_start(self, ctx):
            f = ctx.fees(0)
            self.fees = (f.maker_bps, f.taker_bps, f.maker_cbps, f.taker_cbps)
            self.start_health = ctx.venue_health()

        def on_book(self, ctx, inst, book):
            if hasattr(self, "order_id") or not book.valid:
                return
            before = ctx.risk_headroom(inst)
            self.order_id = ctx.send(inst, BUY, book.best_bid[0] - 5.0, 0.002, post_only=True)
            after = ctx.risk_headroom(inst)
            self.rooms = (before.buy_qty, after.buy_qty, after.buy_qty_raw, after.sell_qty,
                          before.open_orders, after.open_orders, after.order_tokens,
                          after.max_order_qty, after.max_order_notional, after.loss_budget,
                          after.gross_notional, after.net_buy_notional,
                          after.exposure_buy_notional, after.exposure_sell_notional_raw)

        def on_order_update(self, ctx, u):
            if u.order_id == getattr(self, "order_id", None) and u.state == "Live":
                h = ctx.venue_health(0)
                self.health = (h.ack_samples, h.ack_rtt_ns, h.ack_rtt_smoothed_ns, h.md_samples,
                               h.gated, h.gate_engagements, h.feed_lag_ns >= h.feed_lag_base_ns,
                               h.ack_updated_ns == ctx.now_ns)

    cfg = _cfg(example_config)
    cfg.set_instrument_fees(0, maker_bps=-0.5, taker_bps=3.0)
    s = Probe()
    fastmm.run_backtest(cfg, data=FIXTURE_FMJ, strategy=s)
    assert s.fees == (-0.5, 3.0, -50, 300)
    assert s.start_health.md_samples == 0 and s.start_health.ack_rtt_ns == 0
    before_buy, after_buy, after_buy_raw, sell = s.rooms[:4]
    assert before_buy == pytest.approx(0.05) and after_buy == pytest.approx(0.048)
    assert after_buy_raw == 4_800_000 and sell == pytest.approx(0.05)
    assert s.rooms[4:6] == (8, 7)
    assert s.rooms[6] is None  # orders_per_sec is not set
    assert s.rooms[7] == pytest.approx(0.01) and s.rooms[8] == pytest.approx(2000.0)
    assert s.rooms[9] == pytest.approx(100.0, abs=1.0)
    assert s.rooms[10] is None and s.rooms[11] is None
    assert s.rooms[12] is None and s.rooms[13] is None  # no exposure cap is set
    acks, rtt, srtt, md, gated, engagements, lag_ok, stamped = s.health
    assert acks == 1 and rtt > 0 and srtt == rtt and md > 0
    assert (gated, engagements, lag_ok, stamped) == (False, 0, True, True)
    with pytest.raises(fastmm.StrategyError, match="venue id out of range"):
        fastmm.run_backtest(cfg, data=FIXTURE_FMJ, strategy=_VenueOutOfRange())


def test_on_risk_reject_and_order_budget(example_config):
    class Probe(Strategy):
        def on_start(self, ctx):
            self.budget = ctx.order_budget()
            self.rejects = []

        def on_book(self, ctx, inst, book):
            if hasattr(self, "sent") or not book.valid:
                return
            self.sent = True
            # Over [risk] max_order_qty: refused by the engine, reported after on_book returns.
            with pytest.raises(fastmm.OrderRejected, match="MaxOrderQty"):
                ctx.send(inst, SELL, book.best_ask[0] + 5.0, 5.0, post_only=True, tag=9)
            self.pending_inside = len(self.rejects)

        def on_risk_reject(self, ctx, reject):
            self.rejects.append(reject)

    s = Probe()
    fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=s)
    assert s.pending_inside == 0  # never from inside send
    assert len(s.rejects) == 1
    r = s.rejects[0]
    assert (r.inst, r.side, r.reason, r.replace, r.tag, r.post_only) == (0, SELL, "MaxOrderQty",
                                                                         False, 9, True)
    assert r.qty == pytest.approx(5.0) and r.qty_raw == 500_000_000 and r.order_id == 0
    assert r.time_ns > 0 and "MaxOrderQty" in repr(r)
    b = s.budget
    assert b.local_tokens is None  # orders_per_sec is not set
    assert not b.venue_known and not b.venue_paused
    assert b.orders_10s is None and b.orders_1m is None and b.weight is None
    assert b.orders_remaining is None and b.wait_ns == 0
    assert "venue unknown" in repr(b)


def test_capacity_prices_levels_and_orders_that_state_a_value():
    from conftest import EXAMPLE_TOML

    text = EXAMPLE_TOML.read_text() + '\n[capacity]\nmode = "enforce"\norders_10s = 10\n'
    cfg = fastmm.BacktestConfig.from_toml_string(text)
    cfg.clear_params()
    cfg.duration_s = 10

    class Probe(Strategy):
        def on_book(self, ctx, inst, book):
            if hasattr(self, "cap") or not book.valid:
                return
            self.cap = ctx.capacity()
            floor = self.cap.floor
            bid = book.best_bid[0] - 1.0
            # Worth half a minimum-notional order: priced out, nothing rests.
            ctx.set_quotes(inst, [(bid, 0.002, 0.5 * floor)], None)
            self.quoted = ctx.working_quote(inst, BUY)
            with pytest.raises(fastmm.OrderRejected, match="PricedOut"):
                ctx.send(inst, BUY, bid, 0.002, post_only=True, value=0.5 * floor)
            self.sent = ctx.send(inst, BUY, bid - 1.0, 0.002, post_only=True, value=10.0 * floor)

    s = Probe()
    fastmm.run_backtest(cfg, data=FIXTURE_FMJ, strategy=s)
    assert s.cap.on and s.cap.floor > 0.0
    assert s.cap.price == pytest.approx(s.cap.floor)
    assert s.cap.window_orders == 10 and s.cap.window_used == 0
    assert "price" in repr(s.cap)
    assert s.quoted is None
    assert s.sent > 0


def test_capacity_is_off_without_the_table(example_config):
    class Probe(Strategy):
        def on_start(self, ctx):
            self.cap = ctx.capacity()

    s = Probe()
    fastmm.run_backtest(_cfg(example_config, 1), data=FIXTURE_FMJ, strategy=s)
    assert not s.cap.on and s.cap.price == 0.0 and repr(s.cap) == "<Capacity off>"


def test_state_is_written_at_the_end_and_restored_after_on_start(example_config, tmp_path):
    class Counter(Strategy):
        def on_start(self, ctx):
            self.books = 0
            self.restored = None

        def on_book(self, ctx, inst, book):
            self.books += 1

        def state(self):
            return f"books={self.books}".encode()

        def restore(self, data):
            self.restored = data
            if not data.startswith(b"books="):
                return False
            self.books = int(data[6:])
            return True

    cfg = _cfg(example_config)
    cfg.state_file = str(tmp_path / "counter.state")
    assert cfg.state_interval_s == 300
    first = Counter()
    fastmm.run_backtest(cfg, data=FIXTURE_FMJ, strategy=first)
    assert first.restored is None  # no file yet: a first start
    saved = (tmp_path / "counter.state").read_bytes()
    assert saved[:8] == b"FMSTATE1"  # the head: magic, state_version, 4 zero bytes
    saved = saved[16:]
    assert saved == f"books={first.books}".encode() and first.books > 0
    second = Counter()
    fastmm.run_backtest(cfg, data=FIXTURE_FMJ, strategy=second)
    assert second.restored == saved  # after on_start reset the count
    assert second.books == 2 * first.books
    assert (tmp_path / "counter.state").read_bytes()[16:] == f"books={second.books}".encode()
    # Bytes the strategy does not take: it starts fresh, the run goes on.
    (tmp_path / "counter.state").write_bytes(b"garbage")
    third = Counter()
    fastmm.run_backtest(cfg, data=FIXTURE_FMJ, strategy=third)
    assert third.restored == b"garbage" and third.books == first.books
    with pytest.raises(ValueError, match="state_interval_s must be > 0"):
        cfg.state_interval_s = 0


def test_on_balance_and_the_balance_estimate(example_config):
    t0 = 1_700_000_000_000_000_000  # the fixture's first event
    snapshot, end = 1, 2  # BalanceMsg::kSnapshot, kSnapshotEnd
    balances = [(t0, 0, "USDT", 1000.0, 0.0, 1000.0, 1000.0, 0.0, snapshot),
                (t0, 0, "BTC", 0.01, 0.0, 0.01, 0.01, 0.0, snapshot | end)]

    class Probe(Strategy):
        def on_start(self, ctx):
            self.start = (ctx.balances_live(), ctx.balance(0, "USDT").known, ctx.margin().known,
                          ctx.balance_room(0, BUY, 50_000.0))
            self.msgs = []

        def on_balance(self, ctx, msg):
            self.view = msg
            self.msgs.append((msg.venue, msg.asset, msg.free, msg.free_raw, msg.locked, msg.total,
                              msg.equity, msg.maintenance, msg.snapshot, msg.snapshot_end,
                              msg.account, msg.exch_ts_ns))
            self.live = ctx.balances_live()

        def on_book(self, ctx, inst, book):
            if hasattr(self, "order_id") or not book.valid or not ctx.balances_live():
                return
            px = book.best_bid[0] - 5.0
            self.px = px
            self.rooms = (ctx.balance_room(inst, BUY, px), ctx.balance_room(inst, SELL, px),
                          ctx.risk_headroom(inst).balance_sell_qty)
            self.order_id = ctx.send(inst, BUY, px, 0.002, post_only=True)
            usdt = ctx.balance(0, "USDT")
            self.usdt = (usdt.known, usdt.free, usdt.locked, usdt.total, usdt.free_raw,
                         usdt.as_of_ns)
            self.unknown = ctx.balance(0, "ETH").known

    s = Probe()
    s.configure({})
    result, error = fastmm._core._run_strategy(_cfg(example_config), FIXTURE_FMJ, s, "probe",
                                               list(Probe.hooks()), s.param_values(),
                                               balances=balances)
    assert error is None and result.engine_stats()["events"] > 0
    assert s.start == (False, False, False, None)
    assert s.live
    assert s.msgs == [(0, "USDT", 1000.0, 100_000_000_000, 0.0, 1000.0, 1000.0, 0.0,
                       True, False, False, t0),
                      (0, "BTC", 0.01, 1_000_000, 0.0, 0.01, 0.01, 0.0, True, True, False, t0)]
    buy, sell, headroom_sell = s.rooms
    assert 0.0 < buy <= 1000.0 / s.px and sell == pytest.approx(0.01)
    assert headroom_sell == pytest.approx(0.01)
    known, free, locked, total, free_raw, as_of = s.usdt
    assert known and total == pytest.approx(1000.0) and as_of == t0
    assert locked >= 0.002 * s.px and free == pytest.approx(total - locked)
    assert free_raw == round(free * 1e8)
    assert s.unknown is False
    with pytest.raises(fastmm.StaleViewError):
        s.view.free


class _VenueOutOfRange(Strategy):
    def on_start(self, ctx):
        ctx.venue_health(99)


def test_fill_view_mirrors_the_cpp_fill(example_config):
    class Taker(Strategy):
        def on_book(self, ctx, inst, book):
            if book.valid and not hasattr(self, "order_id"):
                self.order_id = ctx.send(inst, BUY, book.best_ask[0], 0.002)

        def on_fill(self, ctx, fill):
            if hasattr(self, "fill"):
                return
            u = fill.update
            self.fill = (fill.instrument, fill.side, fill.price, fill.qty_raw,
                         fill.position_delta_raw, fill.fee > 0, fill.fee_converted, fill.liquidity,
                         fill.known, fill.late, fill.order_done, fill.order_id,
                         u is not None and u.order_id)
            self.position_after = ctx.position(fill.instrument).qty_raw

    s = Taker()
    r = fastmm.run_backtest(_cfg(example_config, 30), data="synthetic", strategy=s)
    assert r.stats()["taker_fills"] >= 1
    f = s.fill
    assert f[0] == 0 and f[1] == BUY and f[2] > 0 and 0 < f[3] <= 200_000
    assert f[4] == f[3] and s.position_after == f[4]  # position already updated
    assert f[5] and f[6] and f[7] == fastmm.TAKER
    assert f[8] is True and f[9] is False and f[11] == s.order_id == f[12]


def test_execution_view(example_config):
    """own_qty, best_ex_self, queue_ahead and order times (the simulator's feed has none of ours)."""

    class Probe(Strategy):
        def on_start(self, ctx):
            self.first = ctx.queue_ahead(0)  # starts the tracking; no such order

        def on_book(self, ctx, inst, book):
            if hasattr(self, "order_id") or not book.valid:
                return
            self.pending = None
            bid = book.best_bid
            self.own = (ctx.own_qty(inst, BUY, bid[0]), ctx.own_qty_raw(inst, BUY, book.best_bid_raw[0]),
                        ctx.own_qty(inst, BUY, bid[0], at_ns=ctx.now_ns))
            self.ex_self = (ctx.best_ex_self(inst, BUY) == bid,
                            ctx.best_ex_self_raw(inst, SELL) == book.best_ask_raw)
            self.order_id = ctx.send(inst, BUY, bid[0], 0.001, post_only=True)
            self.sent_at = ctx.now_ns
            self.pending = (ctx.queue_ahead(self.order_id), ctx.order(self.order_id).sent_ns,
                            ctx.order(self.order_id).venue_ack_ns)
            self.level_raw = book.best_bid_raw[1]

        def on_order_update(self, ctx, u):
            if u.order_id != getattr(self, "order_id", None) or hasattr(self, "live"):
                return
            if u.state == "Live":
                o = ctx.order(u.order_id)
                self.live = (ctx.queue_ahead(u.order_id), ctx.queue_ahead_raw(u.order_id),
                             u.sent_ns, u.venue_ack_ns > 0, u.local_ack_ns >= u.venue_ack_ns,
                             o.venue_ack_ns == u.venue_ack_ns, o.local_ack_ns == u.local_ack_ns)

    s = Probe()
    fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=s)
    assert s.first is None
    assert s.own == (0.0, 0, 0.0)
    assert s.ex_self == (True, True)
    assert s.pending == (None, s.sent_at, 0)
    ahead, ahead_raw, sent, venue_ack, ordered, same_venue, same_local = s.live
    assert ahead_raw >= 0 and ahead == ahead_raw / 1e8 and ahead_raw <= s.level_raw
    assert sent == s.sent_at and venue_ack and ordered and same_venue and same_local


def test_on_perp_state_and_the_venue_mark(example_config):
    t0 = 1_700_000_000_000_000_000  # the fixture's first event
    hour = 3_600_000_000_000
    perp_states = [(t0, 0, 50_100.0, None, None, 0.0, 0),
                   (t0 + 1, 0, None, 50_050.0, 0.0001, 8 * 3600.0, t0 + 8 * hour)]

    class Probe(Strategy):
        def on_start(self, ctx):
            self.start = (ctx.mark(0).usable, ctx.mark(0).stale, ctx.funding(0).usable)
            self.msgs = []

        def on_perp_state(self, ctx, inst, msg):
            self.view = msg
            self.msgs.append((inst, msg.instrument, msg.has_mark, msg.has_index, msg.has_funding,
                              msg.mark_price, msg.index_price, msg.funding_rate,
                              msg.funding_interval_ns, msg.next_funding_ns, msg.exch_ts_ns))
            m, i, f = ctx.mark(inst), ctx.index(inst), ctx.funding(inst)
            self.seen = (m.price, m.usable, i.price, i.usable, f.rate, f.interval_ns, f.next_ns,
                         f.usable, f.over(3600.0))

    s = Probe()
    s.configure({})
    result, error = fastmm._core._run_strategy(_cfg(example_config), FIXTURE_FMJ, s, "probe",
                                               list(Probe.hooks()), s.param_values(),
                                               perp_states=perp_states)
    assert error is None and result.engine_stats()["events"] > 0
    assert s.start == (False, True, False)
    assert s.msgs == [(0, 0, True, False, False, 50_100.0, 0.0, 0.0, 0, 0, t0),
                      (0, 0, False, True, True, 0.0, 50_050.0, 0.0001, 8 * hour, t0 + 8 * hour,
                       t0 + 1)]
    price, usable, index, index_usable, rate, interval, nxt, funding_usable, over = s.seen
    assert (price, usable, index, index_usable) == (50_100.0, True, 50_050.0, True)
    assert (rate, interval, nxt, funding_usable) == (0.0001, 8 * hour, t0 + 8 * hour, True)
    assert over == pytest.approx(0.0001 / 8)
    with pytest.raises(fastmm.StaleViewError):
        s.view.mark_price


def _crc32c(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 & -(crc & 1))
    return crc ^ 0xFFFFFFFF


def _journal_with_parties(path):
    """The fixture journal's header and first book, then three trades: one naming two addresses,
    one naming two accounts, one naming nobody (docs/reference/journal-format.md, Trades)."""
    import struct

    event = struct.Struct("<IBBBBIIQQqqQII")
    block = struct.Struct("<4sIQQIII28s")
    data = FIXTURE_FMJ.read_bytes()
    header_bytes = struct.unpack_from("<I", data, 8)[0]
    first = header_bytes + block.size
    book = bytearray(data[first:first + struct.unpack_from("<I", data, first)[0]])
    struct.pack_into("<Q", book, 16, 1)
    t0 = struct.unpack_from("<q", book, 40)[0]

    def party(kind, raw):
        return bytes([kind, len(raw)]) + raw + bytes(30 - len(raw))

    def trade(seq, tid, parties):
        body = struct.pack("<qqQB", 6_000_001_000_000, 100_000, tid, 0) + bytes(39) + parties
        ts = t0 + seq * 1_000_000
        return event.pack(64 + len(body), 4, 1, 0, 0, 0, 0, seq, tid, ts, ts, 0, 0, 0) + body

    addr_b = bytes.fromhex("35f13dc71426d4a429cf8bad69c4b39abbbf9896")
    addr_s = bytes.fromhex("46921f6961bdb411b756c9712f6bdb58fbd9164f")
    payload = bytes(book) + trade(2, 11, party(2, addr_b) + party(2, addr_s)) + \
        trade(3, 12, party(1, struct.pack("<Q", 702386)) + party(1, struct.pack("<Q", 751368))) + \
        trade(4, 13, b"")
    blocks = block.pack(b"FMJB", len(payload), 1, 4, 4, _crc32c(payload), 0, bytes(28)) + payload
    blocks += block.pack(b"FMJB", 0, 0, 0, 0, _crc32c(b""), 1, bytes(28))
    path.write_bytes(data[:header_bytes] + blocks)
    return path


def test_trade_view_names_the_buyer_and_the_seller(example_config, tmp_path):
    class Probe(Strategy):
        def on_start(self, ctx):
            self.trades = []

        def on_trade(self, ctx, inst, trade):
            self.view = trade
            self.trades.append((trade.trade_id, trade.buyer, trade.seller))

    s = Probe()
    fastmm.run_backtest(_cfg(example_config), data=str(_journal_with_parties(tmp_path / "p.fmj")),
                        strategy=s)
    assert s.trades == [(11, "0x35f13dc71426d4a429cf8bad69c4b39abbbf9896",
                         "0x46921f6961bdb411b756c9712f6bdb58fbd9164f"),
                        (12, 702386, 751368),
                        (13, None, None)]
    with pytest.raises(fastmm.StaleViewError):
        s.view.buyer


def test_balances_merge_into_the_synthetic_market(example_config):
    """A merged source is never null, so the binding builds the synthetic stream to merge with."""
    cfg = _cfg(example_config)
    cfg.duration_s = 5
    s = fastmm.Strategy()
    cfg.fill_model = "l2_queue"
    result, error = fastmm._core._run_strategy(cfg, "synthetic", s, "plain", [], {}, balances=[])
    assert error is None and result.md_events > 0
    cfg.fill_model = "matching"
    with pytest.raises(ValueError, match="l2_queue"):
        fastmm._core._run_strategy(cfg, "synthetic", fastmm.Strategy(), "plain", [], {},
                                   balances=[])


def _reduce_only_config(seconds=10):
    from conftest import EXAMPLE_TOML

    text = EXAMPLE_TOML.read_text().replace("[risk]\n", "[risk]\nreduce_only = true\n", 1)
    cfg = fastmm.BacktestConfig.from_toml_string(text)
    cfg.clear_params()
    cfg.duration_s = seconds
    return cfg


def test_reduce_only_refuses_an_order_that_adds(example_config):
    class Probe(Strategy):
        def on_start(self, ctx):
            (inst,) = ctx.instruments
            self.held = (ctx.reduce_only(inst), ctx.reduce_only(0))
            self.refused = None

        def on_book(self, ctx, inst, book):
            if self.refused is not None or not book.valid:
                return
            try:
                ctx.send(inst, BUY, book.best_bid[0] - 5.0, 0.001, post_only=True)
                self.refused = ""
            except fastmm.OrderRejected as e:
                self.refused = str(e)

    s = Probe()
    fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=s)
    assert s.held == (False, False) and s.refused == ""
    s = Probe()
    r = fastmm.run_backtest(_reduce_only_config(), data=FIXTURE_FMJ, strategy=s)
    assert s.held == (True, True)
    assert "ReduceOnly" in s.refused  # flat: every order adds
    assert len(r.fills["ts"]) == 0


def test_retire_and_admit(example_config):
    class Retirer(Strategy):
        def on_start(self, ctx):
            (inst,) = ctx.instruments
            self.events = []
            self.start = (ctx.tier(inst), ctx.max_instruments >= 1, ctx.retire(inst),
                          ctx.retiring(inst), ctx.reduce_only(inst))
            with pytest.raises(ValueError):
                ctx.admit(inst, "listed")

        def on_instrument(self, ctx, inst, kind, tier):
            self.events.append((kind, tier, ctx.tier(inst), ctx.retiring(inst), ctx.gone(inst)))
            if kind == "retired":
                self.admitted = ctx.admit(inst, "watched")
                self.after = (ctx.tier(inst), ctx.reduce_only(inst))

    s = Retirer()
    r = fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=s)
    assert s.start == ("quoted", True, True, True, True)
    assert s.events == [("retired", "known", "known", False, False)]
    assert s.admitted and s.after == ("watched", False)
    assert len(r.fills["ts"]) == 0


def _pool_config(placement, seconds=10):
    from conftest import EXAMPLE_TOML

    text = EXAMPLE_TOML.read_text().replace(
        "[[instruments]]",
        '[venues.sim_b]\nkind = "sim"\npool_of = "sim"\n\n'
        f'[venues.sim.pool]\nplacement = "{placement}"\n\n[[instruments]]',
        1,
    )
    cfg = fastmm.BacktestConfig.from_toml_string(text)
    cfg.clear_params()
    cfg.duration_s = seconds
    return cfg


def test_home_placement_sends_buys_to_the_home(example_config):
    class Probe(Strategy):
        def on_start(self, ctx):
            (inst,) = ctx.instruments
            self.start = (ctx.home(inst), ctx.placement(0))
            self.accounts = [ctx.venue_name(v) for v in ctx.pool(0)]
            self.usable = ctx.account_usable(0)
            self.after = None

        def on_book(self, ctx, inst, book):
            if self.after is not None or not book.valid:
                return
            ctx.send(inst, BUY, book.best_bid[0] - 5.0, 0.001, post_only=True)
            self.after = (ctx.home(inst), ctx.pieces(inst), ctx.holding(inst, 1), ctx.set_home(inst, 1),
                          ctx.home(inst), ctx.set_home(inst, 7))

    s = Probe()
    fastmm.run_backtest(_cfg(example_config), data=FIXTURE_FMJ, strategy=s)
    assert s.start == (None, "balance")
    assert s.after[0] is None and s.after[3] is False
    s = Probe()
    fastmm.run_backtest(_pool_config("home"), data=FIXTURE_FMJ, strategy=s)
    assert s.start == (None, "home")
    assert s.accounts == ["sim", "sim_b"] and s.usable
    assert s.after == (0, 0, 0.0, True, 1, False)


def test_funding_need_is_declared_per_instrument(example_config):
    class Probe(Strategy):
        def on_start(self, ctx):
            (inst,) = ctx.instruments
            self.before = ctx.funding_need(inst)
            ctx.set_funding_need(inst, 1250.5)
            self.after = ctx.funding_need(inst)
            ctx.set_funding_need(inst, -3.0)
            self.none = ctx.funding_need(inst)

    s = Probe()
    fastmm.run_backtest(_pool_config("home", seconds=1), data=FIXTURE_FMJ, strategy=s)
    assert (s.before, s.after, s.none) == (0.0, 1250.5, 0.0)
