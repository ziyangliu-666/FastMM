"""HotContext and HotBook: the ``ctx`` and ``book`` of a hot hook, for annotations and for
``run_backtest(..., jit=False)``.

    @fastmm.hot
    def on_book(self, ctx: fastmm.HotContext, book: fastmm.HotBook):

Numba ignores the annotations; an editor or a type checker completes and checks the names. The
fields live in the engine's structs (abi.py); plain.py lays these classes over them.
"""

from __future__ import annotations

import math
import operator
from typing import TYPE_CHECKING, Any, Optional

from . import abi

if TYPE_CHECKING:  # pragma: no cover
    import numpy as np
    import numpy.typing as npt

    Floats = npt.NDArray[np.float64]
    Ints = npt.NDArray[np.int64]


class HotContext:
    """The ``ctx`` of a hot hook: engine state to read, methods that say what to quote."""

    now_ns: int
    instrument: int
    quoting_enabled: int
    connected: int
    reduce_only: int
    home: int
    pieces: int
    tick: float
    lot: float
    min_qty: float
    position: float
    tick_raw: int
    lot_raw: int
    min_qty_raw: int
    position_raw: int
    fill_side: int
    fill_maker: int
    fill_price: float
    fill_qty: float
    fill_price_raw: int
    fill_qty_raw: int
    trade_side: int
    trade_price: float
    trade_qty: float
    trade_price_raw: int
    trade_qty_raw: int
    # What the methods write.
    action: int
    flags: int
    n_bids: int
    n_asks: int
    status: int
    fail_code: int
    context_set: int
    quiet_lo_raw: int
    quiet_hi_raw: int

    def _level(self, side: str, i: int, px: Any, qty: Any, raw: bool) -> None:
        convert, suffix = (operator.index, "_raw") if raw else (float, "")
        getattr(self, f"{side}_px{suffix}")[i] = convert(px)
        getattr(self, f"{side}_qty{suffix}")[i] = convert(qty)
        getattr(self, f"{side}_is_raw")[i] = int(raw)

    def _append(self, side: str, px: Any, qty: Any, raw: bool) -> None:
        n = getattr(self, f"n_{side}s")
        if n < abi.QUOTE_LEVELS:
            self._level(side, n, px, qty, raw)
            setattr(self, f"n_{side}s", n + 1)
        self.action = abi.ACTION_QUOTE

    def _quote(self, bid_px: Any, ask_px: Any, qty: Any, raw: bool) -> None:
        self._level("bid", 0, bid_px, qty, raw)
        self._level("ask", 0, ask_px, qty, raw)
        self.n_bids = self.n_asks = 1
        self.action = abi.ACTION_QUOTE

    def quote(self, bid_px: float, ask_px: float, qty: float) -> None:
        """Replaces the ladder with one level a side."""
        self._quote(bid_px, ask_px, qty, False)

    def quote_raw(self, bid_px: int, ask_px: int, qty: int) -> None:
        """quote() on raw ints, 1e-8 scale."""
        self._quote(bid_px, ask_px, qty, True)

    def bid(self, px: float, qty: float) -> None:
        """Appends a bid level; those after the eighth are dropped."""
        self._append("bid", px, qty, False)

    def ask(self, px: float, qty: float) -> None:
        """Appends an ask level; those after the eighth are dropped."""
        self._append("ask", px, qty, False)

    def bid_raw(self, px: int, qty: int) -> None:
        """bid() on raw ints, 1e-8 scale."""
        self._append("bid", px, qty, True)

    def ask_raw(self, px: int, qty: int) -> None:
        """ask() on raw ints, 1e-8 scale."""
        self._append("ask", px, qty, True)

    def clear(self) -> None:
        """An empty ladder: the working quotes are cancelled unless levels follow."""
        self.n_bids = self.n_asks = 0
        self.action = abi.ACTION_QUOTE

    def pull(self) -> None:
        """Pulls the instrument's quotes."""
        self.n_bids = self.n_asks = 0
        self.action = abi.ACTION_PULL

    def uncross(self) -> None:
        """Moves a level-0 ask at or below the level-0 bid one tick above it."""
        self.flags |= abi.FLAG_UNCROSS

    def keep_passive(self) -> None:
        """Shifts each side so that level 0 stays no closer than one tick to the opposite touch."""
        self.flags |= abi.FLAG_KEEP_PASSIVE

    def _band(self, flag: int) -> None:
        self.flags = (self.flags & ~(abi.FLAG_QUIET | abi.FLAG_LOUD)) | flag

    def quiet_book(self, lo: Optional[float] = None, hi: Optional[float] = None) -> None:
        """Calls on_book only once the mid reaches lo or hi, or the book turns invalid; without
        arguments, on every update again."""
        if lo is None or hi is None:
            if lo is not hi:
                raise TypeError("ctx.quiet_book takes both edges or none")
            self._band(abi.FLAG_LOUD)
            return
        self.quiet_book_raw(math.ceil(lo * 1e8), math.floor(hi * 1e8))

    def quiet_book_raw(self, lo: int, hi: int) -> None:
        """quiet_book() on raw ints, 1e-8 scale."""
        self.quiet_lo_raw = lo
        self.quiet_hi_raw = hi
        self._band(abi.FLAG_QUIET)

    def _context(self, side: str, bit: int, values: Any) -> None:
        getattr(self, f"quote_context_{side}")[:] = [math.nan if v is None else float(v)
                                                     for v in values]
        self.context_set |= bit

    def bid_context(self, a: float, b: Optional[float] = None, c: Optional[float] = None,
                    d: Optional[float] = None) -> None:
        """quote_context() of the bid side."""
        self._context("bid", abi.CONTEXT_BID, (a, b, c, d))

    def ask_context(self, a: float, b: Optional[float] = None, c: Optional[float] = None,
                    d: Optional[float] = None) -> None:
        """quote_context() of the ask side."""
        self._context("ask", abi.CONTEXT_ASK, (a, b, c, d))

    def quote_context(self, a: float, b: Optional[float] = None, c: Optional[float] = None,
                      d: Optional[float] = None) -> None:
        """Up to four numbers about the quotes, stored with their fills."""
        self.bid_context(a, b, c, d)
        self.ask_context(a, b, c, d)

    def fail(self, code: int) -> None:
        """Stops the strategy with an int code."""
        self.status = abi.FAILED
        self.fail_code = code


class HotBook:
    """The ``book`` of a hot hook: its instrument's book, up to ten levels a side."""

    ts_ns: int
    valid: int
    n_bids: int
    n_asks: int
    mid: float
    best_bid: float
    best_ask: float
    best_bid_qty: float
    best_ask_qty: float
    mid_raw: int
    best_bid_raw: int
    best_ask_raw: int
    best_bid_qty_raw: int
    best_ask_qty_raw: int
    bid_px: Floats
    bid_qty: Floats
    ask_px: Floats
    ask_qty: Floats
    bid_px_raw: Ints
    bid_qty_raw: Ints
    ask_px_raw: Ints
    ask_qty_raw: Ints
