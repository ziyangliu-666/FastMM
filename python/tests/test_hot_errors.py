"""What a hot hook that does not compile, or would drop part of a number, says."""

import inspect

import numpy as np
import pytest

numba = pytest.importorskip("numba")

import fastmm  # noqa: E402
from conftest import FIXTURE_FMJ  # noqa: E402
from fastmm import Param, State, Strategy  # noqa: E402


@pytest.fixture(autouse=True)
def _cache_dir(tmp_path, monkeypatch):
    monkeypatch.setenv("FASTMM_CACHE_DIR", str(tmp_path / "fastmm-cache"))


@pytest.fixture()
def config(example_config):
    cfg = example_config.copy()
    cfg.clear_params()
    return cfg


def _line_of(fn, text):
    lines, first = inspect.getsourcelines(fn)
    return first + next(i for i, line in enumerate(lines) if text in line)


@numba.njit
def _reads_a_typo(self, ctx, book):
    ctx.quote(book.mid - 1.0, book.mid + 1.0, self.qyt)


class SelfTypo(Strategy):
    qty = Param(0.001)

    @fastmm.hot
    def on_book(self, ctx, book):
        ctx.quote(book.mid - 1.0, book.mid + 1.0, self.qyt)


class CtxTypo(Strategy):
    @fastmm.hot
    def on_book(self, ctx, book):
        ctx.quotes(book.mid - 1.0, book.mid + 1.0, 0.001)


class BookTypo(Strategy):
    @fastmm.hot
    def on_book(self, ctx, b):
        ctx.quote(b.bestbid, b.best_ask, 0.001)


class UndeclaredState(Strategy):
    @fastmm.hot
    def on_book(self, ctx, book):
        self.counter += 1


class HelperTypo(Strategy):
    qty = Param(0.001)

    @fastmm.hot
    def on_book(self, ctx, book):
        _reads_a_typo(self, ctx, book)


@pytest.mark.parametrize("cls, fn, text, message", [
    (SelfTypo, None, "self.qyt", "self has no 'qyt'; did you mean 'qty'?"),
    (CtxTypo, None, "ctx.quotes", "ctx has no 'quotes'; did you mean 'quote'?"),
    (BookTypo, None, "b.bestbid", "book has no 'bestbid'; did you mean 'best_bid'?"),
    (UndeclaredState, None, "self.counter",
     "self has no 'counter'. In a hot hook self holds the class's fastmm.Param and fastmm.State"),
    (HelperTypo, _reads_a_typo.py_func, "self.qyt", "self has no 'qyt'; did you mean 'qty'?"),
])
def test_an_unknown_name_is_located_and_corrected(config, cls, fn, text, message):
    line = _line_of(fn or cls.on_book.fn, text)
    with pytest.raises(fastmm.HotCompileError) as ei:
        fastmm.run_backtest(config, data=FIXTURE_FMJ, strategy=cls)
    assert f"{cls.__name__}.on_book does not compile: " in str(ei.value)
    assert f"test_hot_errors.py:{line}: {message}" in str(ei.value)


@numba.njit
def _remember(self, x):
    self.last = x


class TruncatesInAHelper(Strategy):
    last = State(0)

    @fastmm.hot
    def on_book(self, ctx, book):
        _remember(self, book.mid)


class Truncates(Strategy):
    last = State(0)

    @fastmm.hot
    def on_book(self, ctx, book):
        self.last = book.mid


@pytest.mark.parametrize("cls, fn", [(Truncates, Truncates.on_book.fn),
                                     (TruncatesInAHelper, _remember.py_func)])
def test_a_float_written_to_an_int_state_is_refused(config, cls, fn):
    line = _line_of(fn, "self.last =")
    for _ in range(2):  # the second run finds nothing cached from the first
        cls._fastmm_hot_compiled = {}
        with pytest.raises(fastmm.HotCompileError,
                           match=rf"writes a float to the int field 'last' at \S*test_hot_errors\.py"
                                 rf":{line}, which would drop its fraction\. .*State\(0\.0\)"):
            fastmm.run_backtest(config, data=FIXTURE_FMJ, strategy=cls)


def test_int_and_bool_state_take_ints(config):
    class Ints(Strategy):
        n = State(0)
        raw = State(0)
        flag = State(False)

        @fastmm.hot
        def on_book(self, ctx, book):
            self.n = int(book.mid)
            self.raw = book.mid_raw
            self.flag = book.mid > 0.0
            self.n += np.int64(1)

    fastmm.run_backtest(config, data=FIXTURE_FMJ, strategy=Ints)


def test_a_wrong_argument_list_does_not_print_the_record_types(config):
    class NoQty(Strategy):
        @fastmm.hot
        def on_book(self, ctx, book):
            ctx.quote(book.best_bid, book.best_ask)

    with pytest.raises(fastmm.HotCompileError) as ei:
        fastmm.run_backtest(config, data=FIXTURE_FMJ, strategy=NoQty)
    assert "quoting_enabled" not in str(ei.value)
    assert "(ctx, float64, float64)" in str(ei.value)
