"""Hot hooks as plain Python: run_backtest(..., jit=False) and replay(..., jit=False)."""

import sys
import types

import pytest

numba = pytest.importorskip("numba")

import fastmm  # noqa: E402
from conftest import FIXTURE_FMJ, REPO  # noqa: E402
from fastmm import Param, State, Strategy  # noqa: E402
from fastmm._hot import abi, views  # noqa: E402

sys.path.insert(0, str(REPO / "examples" / "python" / "strategies"))

from basic_mm_hot import BasicMMHot, BasicMMHotFloat  # noqa: E402


@pytest.fixture(autouse=True)
def _cache_dir(tmp_path, monkeypatch):
    monkeypatch.setenv("FASTMM_CACHE_DIR", str(tmp_path / "fastmm-cache"))


@pytest.fixture()
def config(example_config):
    cfg = example_config.copy()
    cfg.clear_params()
    cfg.duration_s = 10
    cfg.fill_model = "l2_queue"
    return cfg


# ---- jit=False ---------------------------------------------------------------------------------------

@numba.njit
def _imbalance(book):
    b, a = book.bid_qty[:3].sum(), book.ask_qty[:3].sum()
    return (b - a) / (b + a)


_lib = types.ModuleType("lib")
_lib.imbalance = _imbalance


class Everything(Strategy):
    """Every ctx method, State of each type, level arrays, a timer and a helper in a module."""

    half_bps = Param(0.02, min=0.0)
    qty = Param(0.002, min=0.0)
    wide = Param(False)
    last = State(0.0)
    n = State(0)
    on = State(True)
    quote_context_names = ("fair", "imbalance")

    @fastmm.hot
    def on_book(self, ctx: fastmm.HotContext, book: fastmm.HotBook):
        if not book.valid:
            ctx.pull()
            return
        self.n += 1
        self.on = not self.on
        imb = _lib.imbalance(book)
        fair = book.mid + imb * ctx.tick
        half = book.mid * self.half_bps * 1e-4 * (2.0 if self.wide else 1.0)
        ctx.clear()
        ctx.bid(fair - half, self.qty)
        ctx.ask(fair + half, self.qty)
        if self.on:
            ctx.bid_raw(book.bid_px_raw[1] - ctx.tick_raw, self.qty_raw)
            ctx.ask_raw(book.ask_px_raw[1] + ctx.tick_raw, self.qty_raw)
        ctx.uncross()
        ctx.keep_passive()
        ctx.quote_context(fair, imb)
        ctx.quiet_book(book.mid - ctx.tick, book.mid + ctx.tick)
        self.last = fair

    @fastmm.hot
    def on_trade(self, ctx, book):
        if ctx.trade_qty_raw > 5 * ctx.lot_raw and ctx.trade_side == fastmm.BUY:
            ctx.quote_raw(book.best_bid_raw, book.best_ask_raw + ctx.tick_raw, self.qty_raw)
            ctx.quiet_book()

    @fastmm.hot(every="1s")
    def sweep_up(self, ctx, book):
        if self.last > 0.0 and self.n % 7 == 0:
            ctx.quote(self.last - 1.0, self.last + 1.0, self.qty)


@pytest.mark.parametrize("cls", [Everything, BasicMMHot, BasicMMHotFloat])
def test_plain_hooks_send_the_orders_of_the_compiled_ones(config, cls):
    params = {} if cls is Everything else {"half_spread_bps": 0.02, "quote_qty": 0.002}
    jit = fastmm.run_backtest(config, data="synthetic", strategy=cls, params=params)
    plain = fastmm.run_backtest(config, data="synthetic", strategy=cls, params=params, jit=False)
    assert jit.stats()["orders"] > 50
    assert plain.outbound_sha256 == jit.outbound_sha256
    assert plain.stats()["net_pnl"] == jit.stats()["net_pnl"]


def test_a_plain_hook_prints_and_its_exception_is_the_cause(config, capsys):
    class Divides(Strategy):
        n = State(0)

        @fastmm.hot
        def on_book(self, ctx, book):
            self.n += 1
            print("call", self.n, book.valid)
            if self.n == 3:
                book.mid / (self.n - 3)

    with pytest.raises(fastmm.StrategyError, match=r"on_book raised ZeroDivisionError: .* on "
                                                   r"BTCUSDT") as ei:
        fastmm.run_backtest(config, data=FIXTURE_FMJ, strategy=Divides, jit=False)
    assert isinstance(ei.value.__cause__, ZeroDivisionError)
    assert ei.value.status == abi.EXCEPTION and ei.value.result is not None
    assert [ln.split()[1] for ln in capsys.readouterr().out.splitlines()] == ["1", "2", "3"]


def test_an_exception_in_a_compiled_hook_says_how_to_see_it(config):
    class Divides(Strategy):
        zero = Param(0)

        @fastmm.hot
        def on_book(self, ctx, book):
            ctx.fail(1 // self.zero)

    with pytest.raises(fastmm.StrategyError, match=r"raised an exception \(run_backtest\(\.\.\., "
                                                   r"jit=False\) shows it\)"):
        fastmm.run_backtest(config, data=FIXTURE_FMJ, strategy=Divides)


def test_keyboard_interrupt_in_a_plain_hook_propagates(config):
    class Interrupts(Strategy):
        @fastmm.hot
        def on_book(self, ctx, book):
            raise KeyboardInterrupt

    with pytest.raises(KeyboardInterrupt) as ei:
        fastmm.run_backtest(config, data=FIXTURE_FMJ, strategy=Interrupts, jit=False)
    assert ei.value.result is not None


@pytest.mark.parametrize("body, error", [
    ("self.missing", "self has no 'missing'"),
    ("ctx.qoute(1.0, 2.0, 3.0)", "ctx has no 'qoute'"),
    ("setattr(self, 'other', 1)", "self has no 'other'"),
    ("setattr(self, 'n', 1.5)", "self.n is an int field"),
])
def test_plain_records_refuse_what_the_compiler_refuses(config, body, error):
    scope = {"fastmm": fastmm, "State": State}
    exec("class Bad(fastmm.Strategy):\n    n = State(0)\n    @fastmm.hot\n"
         f"    def on_book(self, ctx, book):\n        {body}\n", scope)
    with pytest.raises(fastmm.StrategyError, match=error):
        fastmm.run_backtest(config, data=FIXTURE_FMJ, strategy=scope["Bad"], jit=False)


def test_a_replay_shows_the_exception_that_stopped_the_recording(example_config, tmp_path):
    class Stops(Strategy):
        n = State(0)

        @fastmm.hot
        def on_book(self, ctx, book):
            self.n += 1
            if self.n == 20:
                book.bid_px[self.n]

    cfg = example_config.copy()
    cfg.clear_params()
    cfg.journal_out = str(tmp_path / "stops.fmj")
    with pytest.raises(fastmm.StrategyError, match="raised an exception"):
        fastmm.run_backtest(cfg, data=FIXTURE_FMJ, strategy=Stops)
    with pytest.raises(fastmm.StrategyError, match="on_book raised IndexError") as ei:
        fastmm.replay(cfg.journal_out, Stops, config=cfg, jit=False)
    assert ei.value.hook == "on_book"


def test_the_annotation_classes_name_every_field():
    internal = {"bid_px", "bid_qty", "ask_px", "ask_qty", "bid_px_raw", "bid_qty_raw", "ask_px_raw",
                "ask_qty_raw", "bid_is_raw", "ask_is_raw", "quote_context_bid", "quote_context_ask"}
    assert set(views.HotContext.__annotations__) == set(abi.CTX_DTYPE.names) - internal
    assert set(views.HotBook.__annotations__) == set(abi.BOOK_DTYPE.names)
    from fastmm._hot.decl import CTX_METHODS

    public = {n for n in vars(views.HotContext) if not n.startswith("_")}
    assert public == CTX_METHODS
