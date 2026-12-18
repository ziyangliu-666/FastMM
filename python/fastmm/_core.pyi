"""
FastMM core bindings: backtests, parameter sweeps, order book research helpers
"""
from __future__ import annotations
import collections.abc
import numpy
import typing
__all__: list[str] = ['BacktestConfig', 'BacktestResult', 'Balance', 'BalanceView', 'BookTickerView', 'BookView', 'Capacity', 'ConfigError', 'ConnectionView', 'Context', 'FeatureTable', 'Fees', 'FillView', 'Funding', 'InputWriter', 'Instrument', 'Margin', 'OptionTickerView', 'Order', 'OrderBook', 'OrderBudget', 'OrderRejected', 'OrderUpdateView', 'OutputReader', 'PerpStateView', 'Portfolio', 'PositionView', 'RefPrice', 'RiskHeadroom', 'RiskReject', 'StaleViewError', 'TradeView', 'VenueHealth', 'build_info', 'convert_data', 'data_sources', 'disable_logging', 'enable_logging', 'evaluate_signal', 'features', 'input_ring_path', 'inspect_journal', 'output_ring_path', 'run_backtest', 'strategies', 'sweep', 'walk_forward']
class ConfigError(ValueError):
    pass
class BacktestConfig:
    """
    Everything one backtest needs: engine, instruments, strategy and parameters, simulated venue (fill model, latency, fees) and the synthetic market. Build one with from_toml() or single_instrument().
    """
    @staticmethod
    def from_toml(path: typing.Any) -> BacktestConfig:
        """
        Load a FastMM TOML config (sections [engine] [[instruments]] [strategy] [risk] [venues.<x>.fees] [sim] [backtest]). Raises ConfigError, also for an unknown key or section; other warnings are listed in warnings.
        """
    @staticmethod
    def from_toml_string(text: str) -> BacktestConfig:
        """
        Parse a TOML document held in a string. Raises ConfigError, also for an unknown key or section.
        """
    @staticmethod
    def single_instrument(symbol: str, tick: str, lot: str) -> BacktestConfig:
        """
        One instrument on venue 0 with exact decimal tick/lot (e.g. '0.01', '0.00001'); matching fill model, no strategy selected, and the synthetic market of a TOML [sim] with no keys: a book about 2.7 bps wide (set_market changes it).
        """
    def __copy__(self) -> BacktestConfig:
        ...
    def __deepcopy__(self, memo: typing.Any) -> BacktestConfig:
        ...
    def __repr__(self) -> str:
        ...
    def clear_params(self) -> None:
        """
        Remove every strategy parameter (use before switching strategy).
        """
    def copy(self) -> BacktestConfig:
        ...
    def instrument_fees(self, instrument: typing.SupportsInt | typing.SupportsIndex) -> tuple[float, float]:
        """
        (maker_bps, taker_bps) charged to one instrument.
        """
    def set_instrument_fees(self, instrument: typing.SupportsInt | typing.SupportsIndex, maker_bps: typing.SupportsFloat | typing.SupportsIndex, taker_bps: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Charge one instrument its own maker / taker schedule (negative = rebate).
        """
    def set_market(self, spread_bps: typing.SupportsFloat | typing.SupportsIndex = 4.0, mid_step_bps: typing.SupportsFloat | typing.SupportsIndex = 0.5, depth_bps: typing.SupportsFloat | typing.SupportsIndex = 1.0) -> None:
        """
        Shape the synthetic market in bps of start_mid, as [sim] spread_bps, mid_step_bps and depth_bps do: the spread from touch to touch, the size of a latent mid step and the mean distance of a new limit order behind the touch. Set start_mid first.
        """
    def set_param(self, key: str, value: typing.Any) -> None:
        """
        Set one strategy parameter (str / int / float / bool).
        """
    @property
    def cancel_rate_per_order_s(self) -> float:
        """
        Synthetic per-order cancel hazard per second.
        """
    @cancel_rate_per_order_s.setter
    def cancel_rate_per_order_s(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def duration_s(self) -> float:
        """
        Synthetic horizon in seconds (data files run to their end).
        """
    @duration_s.setter
    def duration_s(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def engine_seed(self) -> int:
        """
        Engine RNG seed ([engine] rng_seed).
        """
    @engine_seed.setter
    def engine_seed(self, arg1: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def equity_bar_s(self) -> float:
        """
        Equity bar length in seconds.
        """
    @equity_bar_s.setter
    def equity_bar_s(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def fill_model(self) -> str:
        """
        'matching' (orders rest in the simulated book) or 'l2_queue' (queue position on L2 data).
        """
    @fill_model.setter
    def fill_model(self, arg1: str) -> None:
        ...
    @property
    def initial_capital(self) -> float:
        """
        Quote currency; only used for max_drawdown_pct.
        """
    @initial_capital.setter
    def initial_capital(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def journal_out(self) -> str:
        """
        Record the session to this .fmj ('' = no journal).
        """
    @journal_out.setter
    def journal_out(self, arg0: str) -> None:
        ...
    @property
    def keep_orders(self) -> bool:
        """
        The result keeps a row for every order sent (BacktestResult.orders); a sweep's points do not, their metrics and outbound hash cover the orders.
        """
    @keep_orders.setter
    def keep_orders(self, arg0: bool) -> None:
        ...
    @property
    def latency_fixed_us(self) -> int:
        """
        Fixed order and ack latency, microseconds.
        """
    @latency_fixed_us.setter
    def latency_fixed_us(self, arg1: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def latency_jitter_us(self) -> int:
        """
        Mean lognormal order and ack latency jitter, microseconds.
        """
    @latency_jitter_us.setter
    def latency_jitter_us(self, arg1: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def latency_md_jitter_us(self) -> int:
        """
        Mean market-data latency jitter, microseconds.
        """
    @latency_md_jitter_us.setter
    def latency_md_jitter_us(self, arg1: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def latency_md_us(self) -> int:
        """
        Fixed market-data latency, microseconds.
        """
    @latency_md_us.setter
    def latency_md_us(self, arg1: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def limit_rate_per_s(self) -> float:
        """
        Synthetic limit order arrivals per second.
        """
    @limit_rate_per_s.setter
    def limit_rate_per_s(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def maker_fee_bps(self) -> float:
        """
        Maker fee in bps (negative = rebate), 0.01 bps resolution. Setting it makes every instrument pay the same schedule; use set_instrument_fees() afterwards for per-instrument rates.
        """
    @maker_fee_bps.setter
    def maker_fee_bps(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def market_rate_per_s(self) -> float:
        """
        Synthetic market order arrivals per second.
        """
    @market_rate_per_s.setter
    def market_rate_per_s(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def markout_horizons_s(self) -> list[float]:
        """
        Post-fill markout horizons in seconds; [] turns markouts off.
        """
    @markout_horizons_s.setter
    def markout_horizons_s(self, arg1: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex]) -> None:
        ...
    @property
    def max_param_age_ms(self) -> int:
        """
        [strategy] max_param_age_ms: quoting is disabled before the first parameter update and while none was applied for this long (0 disables).
        """
    @max_param_age_ms.setter
    def max_param_age_ms(self, arg1: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def measure_wall_clock(self) -> bool:
        """
        Measure wall-clock tick-to-order per engine step.
        """
    @measure_wall_clock.setter
    def measure_wall_clock(self, arg0: bool) -> None:
        ...
    @property
    def mid_step_rate_per_s(self) -> float:
        """
        Synthetic latent mid steps per second (each one mid_step_ticks ticks).
        """
    @mid_step_rate_per_s.setter
    def mid_step_rate_per_s(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def output_dir(self) -> str:
        """
        Where the apps write results; run_backtest() never writes (see BacktestResult.write_all).
        """
    @output_dir.setter
    def output_dir(self, arg0: str) -> None:
        ...
    @property
    def p_drop(self) -> float:
        """
        Probability an outbound order message is lost.
        """
    @p_drop.setter
    def p_drop(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def params(self) -> dict:
        """
        Strategy parameters as {name: str} (a copy; assign a dict or use set_param()).
        """
    @params.setter
    def params(self, arg1: dict) -> None:
        ...
    @property
    def path(self) -> str:
        """
        Data file for source journal/csv.
        """
    @path.setter
    def path(self, arg0: str) -> None:
        ...
    @property
    def queue_conservatism(self) -> float:
        """
        L2 queue model: 0 = cancels ahead always help, 1 = never.
        """
    @queue_conservatism.setter
    def queue_conservatism(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def seed(self) -> int:
        """
        Seed of the synthetic market and the latency model.
        """
    @seed.setter
    def seed(self, arg1: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def source(self) -> str:
        """
        'synthetic' | 'journal' | 'csv' | '' (used when run_backtest(data=None)).
        """
    @source.setter
    def source(self, arg0: str) -> None:
        ...
    @property
    def start_mid(self) -> str:
        """
        Synthetic market initial mid (exact decimal string; float accepted).
        """
    @start_mid.setter
    def start_mid(self, arg1: typing.Any) -> None:
        ...
    @property
    def start_ns(self) -> int:
        """
        Synthetic market start time (ns since the epoch).
        """
    @start_ns.setter
    def start_ns(self, arg1: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def state_file(self) -> str:
        """
        [strategy] state_file: the strategy's restore() reads it at the start and its state() is written to it at the end ('' = none).
        """
    @state_file.setter
    def state_file(self, arg1: str) -> None:
        ...
    @property
    def state_interval_s(self) -> int:
        """
        [strategy] state_interval_s: how often the state is taken, seconds of engine time (default 300).
        """
    @state_interval_s.setter
    def state_interval_s(self, arg1: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def strategy(self) -> str:
        """
        Registered strategy name.
        """
    @strategy.setter
    def strategy(self, arg0: str) -> None:
        ...
    @property
    def supports_replace(self) -> bool:
        """
        Venue and engine use native replace instead of cancel-then-new.
        """
    @supports_replace.setter
    def supports_replace(self, arg1: bool) -> None:
        ...
    @property
    def taker_fee_bps(self) -> float:
        """
        Taker fee in bps, 0.01 bps resolution. Setting it clears per-instrument schedules.
        """
    @taker_fee_bps.setter
    def taker_fee_bps(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def warnings(self) -> list[str]:
        """
        Unknown keys and sections of the TOML file, each with its line.
        """
class BacktestResult:
    """
    Outcome of one backtest. fills / equity / orders are dicts of read-only numpy views over the C++ vectors (prices, quantities, fees and PnL are raw int64 with a 1e-8 scale); to_pandas() converts them.
    """
    def __getstate__(self) -> bytes:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, arg0: bytes) -> None:
        ...
    def _set_slow_methods(self, arg0: collections.abc.Sequence[tuple[str, typing.SupportsInt | typing.SupportsIndex, typing.SupportsInt | typing.SupportsIndex, typing.SupportsInt | typing.SupportsIndex, typing.SupportsInt | typing.SupportsIndex]]) -> None:
        """
        Internal: set slow_methods from (name, calls, p50_ns, p99_ns, max_ns) rows.
        """
    def engine_stats(self) -> dict:
        """
        The engine's own counters (PnL converted to float).
        """
    def markouts(self) -> list:
        """
        Post-fill markouts, one entry per horizon: {'horizon_ns', 'label', 'excluded_fills', 'total', 'buy', 'sell', 'maker', 'taker', 'instrument'}. Each bucket has markout / capture / adverse_selection in quote currency and in bps of notional, over the fills that had a mid at the horizon.
        """
    def stats(self) -> dict:
        """
        Every summary metric: PnL / volume / inventory in quote or base units (float), counts and latency percentiles (int, ns); rejects by the venue and risk_rejects by the [risk] checks (their reasons are in engine_stats()['risk_rejects_by_reason']); kill_reason and kill_at_s (seconds after the start) when the kill switch stopped the run, else None.
        """
    def summary_json(self) -> str:
        """
        Metrics as a JSON document.
        """
    def summary_table(self) -> str:
        """
        Human-readable metrics table.
        """
    def to_pandas(self) -> typing.Any:
        """
        fills / equity / orders as pandas DataFrames with float prices and datetime64 timestamps (see fastmm.results.to_pandas).
        """
    def transport_stats(self) -> dict:
        """
        Simulated venue / transport counters.
        """
    def write_all(self, dir: typing.Any) -> None:
        """
        Write equity.csv, fills.csv, orders.csv and summary.json into dir (created).
        """
    @property
    def end_ts(self) -> int:
        """
        Last event time, ns.
        """
    @property
    def engine_steps(self) -> int:
        ...
    @property
    def equity(self) -> dict:
        """
        Equity bar columns (zero-copy numpy views).
        """
    @property
    def equity_by_instrument(self) -> list:
        """
        Per instrument id, its equity bar columns: pnl (realized + unrealized - fees, its settlement currency), position, mid, quoted.
        """
    @property
    def fills(self) -> dict:
        """
        Fill columns (zero-copy numpy views).
        """
    @property
    def instruments(self) -> list[str]:
        """
        Each instrument as 'venue:symbol', indexed by instrument id.
        """
    @property
    def md_events(self) -> int:
        """
        Market-data messages delivered to the engine.
        """
    @property
    def md_late(self) -> int:
        """
        Recorded events that came after a later-stamped one (beyond reorder_window_ms).
        """
    @property
    def md_reordered(self) -> int:
        """
        Recorded events the simulated venue took ahead of one recorded before them.
        """
    @property
    def orders(self) -> dict:
        """
        Order columns (zero-copy numpy views).
        """
    @property
    def outbound_messages(self) -> int:
        ...
    @property
    def outbound_sha256(self) -> str:
        """
        SHA-256 of every message the engine sent (determinism fingerprint).
        """
    @property
    def params(self) -> dict:
        """
        Strategy parameters of the run as {name: str}.
        """
    @property
    def seed(self) -> int:
        ...
    @property
    def slow_methods(self) -> dict:
        """
        Wall time of each slow method of a Python strategy: {name: {'calls', 'p50_ms', 'p99_ms', 'max_ms'}}; empty for other strategies.
        """
    @property
    def start_ts(self) -> int:
        """
        First event time, ns.
        """
    @property
    def strategy(self) -> str:
        ...
    @property
    def wall_seconds(self) -> float:
        ...
class _TimeSlice:
    """
    Internal: the data of one walk-forward fold, [start_ns, end_ns) of `data`, for the run functions of a Python strategy.
    """
    def __init__(self, data: typing.Any, start_ns: typing.SupportsInt | typing.SupportsIndex, end_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def data(self) -> typing.Any:
        ...
    @property
    def end_ns(self) -> int:
        ...
    @property
    def start_ns(self) -> int:
        ...
class FeatureTable:
    """
    Book features and forward mid moves, one row per sampled market-data event. Columns are read-only numpy views onto the C++ table and stay valid after it goes out of scope. Prices, quantities and spreads are raw 1e-8 fixed-point int64; imbalance is in the same scale, so 100000000 is 1.0.
    """
    def __len__(self) -> int:
        ...
    def csv(self) -> str:
        """
        Every column as CSV; an unset forward mid is empty.
        """
    def summary(self) -> str:
        """
        Row counts and per-horizon coverage.
        """
    @property
    def book_updates(self) -> int:
        ...
    @property
    def columns(self) -> dict:
        """
        Feature columns (zero-copy numpy views).
        """
    @property
    def coverage(self) -> list:
        """
        Per horizon: how many rows got a forward mid, how many were past the end of the data and how many landed on a one-sided book.
        """
    @property
    def end_ts(self) -> int:
        ...
    @property
    def events(self) -> int:
        ...
    @property
    def forward_mid(self) -> dict:
        """
        Forward mid per horizon, keyed by label ('100ms', '1s'). Zero-copy numpy views; 0 marks a row with no value at that horizon.
        """
    @property
    def horizons(self) -> list[int]:
        """
        Horizons in nanoseconds, ascending.
        """
    @property
    def skipped_one_sided(self) -> int:
        ...
    @property
    def skipped_subsample(self) -> int:
        ...
    @property
    def start_ts(self) -> int:
        ...
class OrderBook:
    """
    Price-aggregated L2 book (up to 256 levels per side) for research. Prices and quantities are floats, stored in 1e-8 fixed point; best-first level order.
    """
    def __init__(self) -> None:
        ...
    def __repr__(self) -> str:
        ...
    def apply_delta(self, bids: typing.Any = None, asks: typing.Any = None) -> None:
        """
        Set/update levels; qty 0 deletes the level.
        """
    def apply_snapshot(self, bids: typing.Any, asks: typing.Any) -> None:
        """
        Replace the book. bids/asks: (n, 2) float arrays or sequences of (price, qty).
        """
    def asks(self, n: typing.SupportsInt | typing.SupportsIndex | None = None) -> numpy.ndarray:
        """
        Top n ask levels (all if None) as an (k, 2) float64 array, best first.
        """
    def best_ask(self) -> typing.Any:
        """
        (price, qty) of the best ask, or None.
        """
    def best_bid(self) -> typing.Any:
        """
        (price, qty) of the best bid, or None.
        """
    def bids(self, n: typing.SupportsInt | typing.SupportsIndex | None = None) -> numpy.ndarray:
        """
        Top n bid levels (all if None) as an (k, 2) float64 array, best first.
        """
    def clear(self) -> None:
        ...
    def imbalance(self, levels: typing.SupportsInt | typing.SupportsIndex = 1) -> float:
        """
        (bid qty - ask qty) / (bid qty + ask qty) over the top `levels`, in [-1, 1].
        """
    def microprice(self) -> typing.Any:
        """
        Top-of-book quantity-weighted mid, or None if a side is empty.
        """
    def mid(self) -> typing.Any:
        """
        (best bid + best ask) / 2, or None if a side is empty.
        """
    def spread(self) -> typing.Any:
        """
        best ask - best bid, or None if a side is empty.
        """
    def weighted_mid(self, levels: typing.SupportsInt | typing.SupportsIndex = 5) -> typing.Any:
        """
        Mid of the per-side quantity-weighted prices over the top `levels`.
        """
    @property
    def ask_depth(self) -> int:
        ...
    @property
    def bid_depth(self) -> int:
        ...
    @property
    def crossed(self) -> bool:
        ...
    @property
    def truncated(self) -> bool:
        """
        A side overflowed 256 levels since the last snapshot.
        """
class StaleViewError(RuntimeError):
    """
    A view (book, fill, trade, ...) was read outside the hook that received it.
    """
class OrderRejected(Exception):
    """
    ctx.send() or ctx.replace() was rejected; .reason is the RejectReason name.
    """
class Instrument:
    """
    Reference data of one instrument (a copy; safe to keep).
    """
    def __eq__(self, arg0: typing.Any) -> bool:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __int__(self) -> int:
        ...
    def __repr__(self) -> str:
        ...
    def round_price(self, price: typing.SupportsFloat | typing.SupportsIndex, side: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        Round to the tick grid passively: bids down, asks up.
        """
    def round_price_raw(self, price_raw: typing.SupportsInt | typing.SupportsIndex, side: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def round_qty(self, qty: typing.SupportsFloat | typing.SupportsIndex) -> float:
        """
        Round down to the lot.
        """
    def round_qty_raw(self, qty_raw: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    @property
    def asset_class(self) -> str:
        ...
    @property
    def base(self) -> str:
        ...
    @property
    def contract_multiplier(self) -> float:
        ...
    @property
    def contract_multiplier_raw(self) -> int:
        ...
    @property
    def id(self) -> int:
        ...
    @property
    def lot(self) -> float:
        ...
    @property
    def lot_raw(self) -> int:
        ...
    @property
    def min_notional(self) -> float:
        ...
    @property
    def min_notional_raw(self) -> int:
        ...
    @property
    def min_qty(self) -> float:
        ...
    @property
    def min_qty_raw(self) -> int:
        ...
    @property
    def quote(self) -> str:
        ...
    @property
    def symbol(self) -> str:
        ...
    @property
    def tick(self) -> float:
        ...
    @property
    def tick_raw(self) -> int:
        ...
    @property
    def trading(self) -> bool:
        """
        The venue takes orders on it now; nothing is sent for it while it does not.
        """
    @property
    def venue(self) -> int:
        ...
class Order:
    """
    Snapshot of one of our orders (a copy; safe to keep).
    """
    def __repr__(self) -> str:
        ...
    @property
    def created_ns(self) -> int:
        ...
    @property
    def filled(self) -> float:
        ...
    @property
    def filled_raw(self) -> int:
        ...
    @property
    def id(self) -> int:
        ...
    @property
    def instrument(self) -> int:
        ...
    @property
    def leaves(self) -> float:
        ...
    @property
    def leaves_raw(self) -> int:
        ...
    @property
    def local_ack_ns(self) -> int:
        """
        When the ack reached us (recv_ts, ns); 0 before the ack.
        """
    @property
    def post_only(self) -> bool:
        ...
    @property
    def price(self) -> float:
        ...
    @property
    def price_raw(self) -> int:
        ...
    @property
    def qty(self) -> float:
        ...
    @property
    def qty_raw(self) -> int:
        ...
    @property
    def reduce_only(self) -> bool:
        ...
    @property
    def sent_ns(self) -> int:
        """
        Engine time the order, or its latest acknowledged replace, was sent (ns).
        """
    @property
    def side(self) -> int:
        ...
    @property
    def state(self) -> str:
        ...
    @property
    def user_tag(self) -> int:
        ...
    @property
    def venue_ack_ns(self) -> int:
        """
        The venue's accept time from the ack (exch_ts, ns; whole ms on Binance); 0 before the ack or when the venue gives none.
        """
class Portfolio:
    """
    PnL totals over every instrument (a copy).
    """
    @property
    def fees(self) -> float:
        ...
    @property
    def fees_raw(self) -> int:
        ...
    @property
    def net(self) -> float:
        ...
    @property
    def net_raw(self) -> int:
        ...
    @property
    def realized(self) -> float:
        ...
    @property
    def realized_raw(self) -> int:
        ...
    @property
    def unrealized(self) -> float:
        ...
    @property
    def unrealized_raw(self) -> int:
        ...
class BookView:
    """
    The engine's L2 book of one instrument. Valid only inside the hook that received it or called ctx.book().
    """
    def depth(self, side: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def imbalance(self, levels: typing.SupportsInt | typing.SupportsIndex = 1) -> float:
        """
        (bid qty - ask qty) / (bid qty + ask qty) over the top levels, in [-1, 1].
        """
    def level(self, side: typing.SupportsInt | typing.SupportsIndex, i: typing.SupportsInt | typing.SupportsIndex) -> tuple:
        """
        (price, qty) of level i (0 is best); (0.0, 0.0) past the depth.
        """
    def level_raw(self, side: typing.SupportsInt | typing.SupportsIndex, i: typing.SupportsInt | typing.SupportsIndex) -> tuple:
        ...
    def microprice(self) -> float:
        ...
    def microprice_raw(self) -> int:
        ...
    @property
    def best_ask(self) -> tuple:
        ...
    @property
    def best_ask_raw(self) -> tuple:
        ...
    @property
    def best_bid(self) -> tuple:
        ...
    @property
    def best_bid_raw(self) -> tuple:
        ...
    @property
    def instrument(self) -> int:
        ...
    @property
    def last_update_ns(self) -> int:
        ...
    @property
    def mid(self) -> float:
        ...
    @property
    def mid_raw(self) -> int:
        ...
    @property
    def seq(self) -> int:
        ...
    @property
    def spread(self) -> float:
        ...
    @property
    def spread_raw(self) -> int:
        ...
    @property
    def valid(self) -> bool:
        ...
class PositionView:
    """
    Position and PnL of one instrument (valid inside the hook).
    """
    @property
    def avg_price(self) -> float:
        ...
    @property
    def avg_price_raw(self) -> int:
        ...
    @property
    def fees(self) -> float:
        ...
    @property
    def fees_raw(self) -> int:
        ...
    @property
    def fills(self) -> int:
        ...
    @property
    def instrument(self) -> int:
        ...
    @property
    def net_pnl(self) -> float:
        ...
    @property
    def net_pnl_raw(self) -> int:
        ...
    @property
    def qty(self) -> float:
        ...
    @property
    def qty_raw(self) -> int:
        ...
    @property
    def realized(self) -> float:
        ...
    @property
    def realized_raw(self) -> int:
        ...
    @property
    def unrealized(self) -> float:
        ...
    @property
    def unrealized_raw(self) -> int:
        ...
class TradeView:
    """
    A public trade (valid inside on_trade).
    """
    @property
    def aggressor(self) -> int:
        ...
    @property
    def buyer(self) -> typing.Any:
        ...
    @property
    def exch_ts_ns(self) -> int:
        ...
    @property
    def instrument(self) -> int:
        ...
    @property
    def price(self) -> float:
        ...
    @property
    def price_raw(self) -> int:
        ...
    @property
    def qty(self) -> float:
        ...
    @property
    def qty_raw(self) -> int:
        ...
    @property
    def recv_ts_ns(self) -> int:
        ...
    @property
    def seller(self) -> typing.Any:
        ...
    @property
    def trade_id(self) -> int:
        ...
class BookTickerView:
    """
    Best bid and ask update (valid inside on_book_ticker).
    """
    @property
    def ask_price(self) -> float:
        ...
    @property
    def ask_price_raw(self) -> int:
        ...
    @property
    def ask_qty(self) -> float:
        ...
    @property
    def ask_qty_raw(self) -> int:
        ...
    @property
    def bid_price(self) -> float:
        ...
    @property
    def bid_price_raw(self) -> int:
        ...
    @property
    def bid_qty(self) -> float:
        ...
    @property
    def bid_qty_raw(self) -> int:
        ...
    @property
    def exch_ts_ns(self) -> int:
        ...
    @property
    def instrument(self) -> int:
        ...
    @property
    def recv_ts_ns(self) -> int:
        ...
class OptionTickerView:
    """
    Venue mark, IVs and greeks (valid inside on_option_ticker).
    """
    @property
    def ask_iv(self) -> float:
        ...
    @property
    def bid_iv(self) -> float:
        ...
    @property
    def delta(self) -> float:
        ...
    @property
    def exch_ts_ns(self) -> int:
        ...
    @property
    def gamma(self) -> float:
        ...
    @property
    def index_price(self) -> float:
        ...
    @property
    def index_price_raw(self) -> int:
        ...
    @property
    def instrument(self) -> int:
        ...
    @property
    def interest_rate(self) -> float:
        ...
    @property
    def mark_iv(self) -> float:
        ...
    @property
    def mark_price(self) -> float:
        ...
    @property
    def mark_price_raw(self) -> int:
        ...
    @property
    def recv_ts_ns(self) -> int:
        ...
    @property
    def rho(self) -> float:
        ...
    @property
    def theta(self) -> float:
        ...
    @property
    def underlying_price(self) -> float:
        ...
    @property
    def underlying_price_raw(self) -> int:
        ...
    @property
    def vega(self) -> float:
        ...
class ConnectionView:
    """
    A venue connection state change (valid inside on_connection).
    """
    @property
    def channel(self) -> int:
        ...
    @property
    def live(self) -> bool:
        ...
    @property
    def reason_code(self) -> int:
        ...
    @property
    def recv_ts_ns(self) -> int:
        ...
    @property
    def state(self) -> str:
        ...
    @property
    def venue(self) -> int:
        ...
class BalanceView:
    """
    The venue's report of one asset of the account (valid inside on_balance). Amounts are absolute, in the asset.
    """
    @property
    def account(self) -> bool:
        ...
    @property
    def asset(self) -> str:
        ...
    @property
    def equity(self) -> float:
        ...
    @property
    def equity_raw(self) -> int:
        ...
    @property
    def exch_ts_ns(self) -> int:
        ...
    @property
    def free(self) -> float:
        ...
    @property
    def free_raw(self) -> int:
        ...
    @property
    def locked(self) -> float:
        ...
    @property
    def locked_raw(self) -> int:
        ...
    @property
    def maintenance(self) -> float:
        ...
    @property
    def maintenance_raw(self) -> int:
        ...
    @property
    def recv_ts_ns(self) -> int:
        ...
    @property
    def snapshot(self) -> bool:
        ...
    @property
    def snapshot_end(self) -> bool:
        ...
    @property
    def total(self) -> float:
        ...
    @property
    def total_raw(self) -> int:
        ...
    @property
    def venue(self) -> int:
        ...
class PerpStateView:
    """
    A venue's mark, index and funding of one derivative (valid inside on_perp_state). has_mark, has_index, has_funding and has_open_interest name the fields this message carries.
    """
    @property
    def exch_ts_ns(self) -> int:
        ...
    @property
    def funding_interval_ns(self) -> int:
        ...
    @property
    def funding_rate(self) -> float:
        ...
    @property
    def has_funding(self) -> bool:
        ...
    @property
    def has_index(self) -> bool:
        ...
    @property
    def has_mark(self) -> bool:
        ...
    @property
    def has_open_interest(self) -> bool:
        ...
    @property
    def index_price(self) -> float:
        ...
    @property
    def index_price_raw(self) -> int:
        ...
    @property
    def instrument(self) -> int:
        ...
    @property
    def mark_price(self) -> float:
        ...
    @property
    def mark_price_raw(self) -> int:
        ...
    @property
    def next_funding_ns(self) -> int:
        ...
    @property
    def open_interest(self) -> float:
        ...
    @property
    def open_interest_raw(self) -> int:
        ...
    @property
    def recv_ts_ns(self) -> int:
        ...
    @property
    def venue(self) -> int:
        ...
class OrderUpdateView:
    """
    An order state change (valid inside on_order_update, or inside on_fill as fill.update).
    """
    @property
    def changed(self) -> bool:
        ...
    @property
    def fill_price(self) -> float:
        ...
    @property
    def fill_price_raw(self) -> int:
        ...
    @property
    def fill_qty(self) -> float:
        ...
    @property
    def fill_qty_raw(self) -> int:
        ...
    @property
    def filled(self) -> float:
        ...
    @property
    def filled_raw(self) -> int:
        ...
    @property
    def instrument(self) -> int:
        ...
    @property
    def known(self) -> bool:
        ...
    @property
    def leaves(self) -> float:
        ...
    @property
    def leaves_raw(self) -> int:
        ...
    @property
    def local_ack_ns(self) -> int:
        ...
    @property
    def order_id(self) -> int:
        ...
    @property
    def prev_state(self) -> str:
        ...
    @property
    def price(self) -> float:
        ...
    @property
    def price_raw(self) -> int:
        ...
    @property
    def qty(self) -> float:
        ...
    @property
    def qty_raw(self) -> int:
        ...
    @property
    def reject_reason(self) -> str:
        ...
    @property
    def sent_ns(self) -> int:
        ...
    @property
    def side(self) -> int:
        ...
    @property
    def state(self) -> str:
        ...
    @property
    def terminal(self) -> bool:
        ...
    @property
    def user_tag(self) -> int:
        ...
    @property
    def venue_ack_ns(self) -> int:
        ...
class FillView:
    """
    One execution, after position and fees are updated (valid inside on_fill).
    """
    @property
    def exch_ts_ns(self) -> int:
        ...
    @property
    def fee(self) -> float:
        ...
    @property
    def fee_converted(self) -> bool:
        ...
    @property
    def fee_raw(self) -> int:
        ...
    @property
    def instrument(self) -> int:
        ...
    @property
    def known(self) -> bool:
        ...
    @property
    def late(self) -> bool:
        ...
    @property
    def liquidity(self) -> int:
        ...
    @property
    def order_done(self) -> bool:
        ...
    @property
    def order_id(self) -> int:
        ...
    @property
    def position_delta(self) -> float:
        ...
    @property
    def position_delta_raw(self) -> int:
        ...
    @property
    def price(self) -> float:
        ...
    @property
    def price_raw(self) -> int:
        ...
    @property
    def qty(self) -> float:
        ...
    @property
    def qty_raw(self) -> int:
        ...
    @property
    def side(self) -> int:
        ...
    @property
    def update(self) -> typing.Any:
        ...
class Context:
    """
    What a Python strategy sees (mirrors the C++ StrategyContext). Usable only inside a hook.
    """
    def account_usable(self, venue: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        The account's order link is live and its kill switch is not engaged.
        """
    def admit(self, inst: typing.Any, tier: str = 'quoted') -> bool:
        """
        Moves the instrument to the tier (below quoted its quotes are pulled and new orders refused); a retire in progress ends. False for one expiring or gone.
        """
    def balance(self, venue: typing.SupportsInt | typing.SupportsIndex, asset: str) -> Balance:
        """
        One asset of a venue's account: the venue's last report (on_balance) moved by this engine's orders and fills since. known is False until the venue reports it.
        """
    def balance_room(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex, price: typing.Any) -> float | None:
        """
        Largest quantity of the instrument on `side` at `price` the balance covers, rounded down to the lot; None while the venue has not reported the balance that side draws on.
        """
    def balance_room_raw(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex, price_raw: typing.Any) -> int | None:
        ...
    def balances_live(self) -> bool:
        """
        A venue has reported balances (before that, balance() is unknown everywhere).
        """
    def best_ex_self(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex) -> tuple:
        """
        (price, qty) of the book's best level on one side after own_qty is taken out; a level that was only ours is skipped. (0.0, 0.0) when none is left.
        """
    def best_ex_self_raw(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex) -> tuple:
        ...
    def book(self, inst: typing.Any) -> typing.Any:
        """
        The instrument's book view (valid until the current hook returns).
        """
    def cancel(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Request a cancel; False when the order is unknown or cannot be cancelled.
        """
    def cancel_timer(self, timer_id: typing.SupportsInt | typing.SupportsIndex) -> bool:
        ...
    def capacity(self, venue: typing.SupportsInt | typing.SupportsIndex = 0) -> Capacity:
        """
        What an order slot on that account costs now ([capacity]): a new order or a move is sent when its value covers price.
        """
    def contains(self, inst: typing.Any) -> bool:
        ...
    def every(self, period_ns: typing.SupportsInt | typing.SupportsIndex, tag: typing.SupportsInt | typing.SupportsIndex = 0) -> int:
        """
        Repeating timer; on_timer(ctx, timer_id, tag) fires every period_ns. Returns the id.
        """
    def fees(self, inst: typing.Any) -> Fees:
        """
        Maker and taker rates of the instrument: the ones the simulated venue charges.
        """
    def funding(self, inst: typing.Any) -> Funding:
        """
        The venue's funding of a perpetual (on_perp_state), with its age.
        """
    def funding_need(self, inst: typing.Any) -> float:
        """
        The funding need set_funding_need last declared for the instrument.
        """
    def gone(self, inst: typing.Any) -> bool:
        """
        Past its expiry and retired ([engine] expiry_pull_s): admit refuses it.
        """
    def holding(self, inst: typing.Any, venue: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        What one account of the pool holds of the instrument: a spot instrument's base balance there, a derivative's position on that account.
        """
    def holding_raw(self, inst: typing.Any, venue: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def home(self, inst: typing.Any) -> int | None:
        """
        The venue id of the account the instrument's position lives on in its account pool ([venues.<primary>.pool]); None without the table or before it has a home.
        """
    def index(self, inst: typing.Any) -> RefPrice:
        """
        The venue's index price of a derivative (on_perp_state), with its age.
        """
    def instrument(self, inst: typing.Any) -> typing.Any:
        ...
    def margin(self, venue: typing.SupportsInt | typing.SupportsIndex = 0) -> Margin:
        """
        The venue's margin: its account-wide margin where it reports one, else the settlement asset of its first derivative.
        """
    def mark(self, inst: typing.Any) -> RefPrice:
        """
        The venue's mark price of a derivative (on_perp_state), with its age.
        """
    def once(self, delay_ns: typing.SupportsInt | typing.SupportsIndex, tag: typing.SupportsInt | typing.SupportsIndex = 0) -> int:
        """
        One-shot timer after delay_ns. Returns the id.
        """
    def open_qty(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex) -> float:
        ...
    def open_qty_raw(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def order(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        """
        Snapshot of an open order, or None once it is terminal.
        """
    def order_budget(self, venue: typing.SupportsInt | typing.SupportsIndex = 0) -> OrderBudget:
        """
        What the [risk] rate limit and the venue's own limits still admit now; a backtest knows only the local token bucket.
        """
    def own_qty(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, at_ns: typing.Any = None) -> float:
        """
        Our resting quantity that the venue's feed shows at this price, as of the book's last update or of venue time at_ns. 0.0 where the feed does not show our orders (a backtest).
        """
    def own_qty_raw(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex, price_raw: typing.SupportsInt | typing.SupportsIndex, at_ns: typing.Any = None) -> int:
        ...
    def pieces(self, inst: typing.Any) -> int:
        """
        Accounts other than the home that hold a tradable amount of the instrument.
        """
    def placement(self, venue: typing.SupportsInt | typing.SupportsIndex = 0) -> str:
        """
        The pool's placement: "home" (adding orders to the home, reducing orders to the accounts holding the instrument) or "balance" (the default).
        """
    def pool(self, venue: typing.SupportsInt | typing.SupportsIndex = 0) -> list[int]:
        """
        The venue ids of the accounts that take orders for a venue's instruments ([venues.<x>] pool_of), its primary first; the venue alone without a pool.
        """
    def portfolio(self) -> Portfolio:
        """
        PnL totals over every instrument.
        """
    def position(self, inst: typing.Any) -> typing.Any:
        ...
    def pull_all_quotes(self) -> None:
        ...
    def pull_quotes(self, inst: typing.Any) -> None:
        ...
    def queue_ahead(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        """
        Estimated quantity resting ahead of an open order at its price (the l2_queue model on the market data the strategy sees), or None before the ack and once it is terminal. Queues are tracked from the first call on; call it in on_start to cover every order from its ack.
        """
    def queue_ahead_raw(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        ...
    def randint(self, lo: typing.SupportsInt | typing.SupportsIndex, hi: typing.SupportsInt | typing.SupportsIndex) -> int:
        """
        Integer in [lo, hi] inclusive from the engine's seeded RNG.
        """
    def random(self) -> float:
        """
        Float in [0, 1) from the engine's seeded RNG (deterministic).
        """
    def reduce_only(self, inst: typing.Any) -> bool:
        """
        Reduce-only mode holds the instrument: an order that would take its position further from zero is refused (fastmm-ctl reduce-only, [risk] reduce_only).
        """
    def replace(self, order_id: typing.SupportsInt | typing.SupportsIndex, price: typing.Any, qty: typing.Any) -> None:
        """
        Cancel-replace (venues that support it). Raises OrderRejected.
        """
    def replace_raw(self, order_id: typing.SupportsInt | typing.SupportsIndex, price_raw: typing.Any, qty_raw: typing.Any) -> None:
        ...
    def request_checkpoint(self) -> None:
        """
        Write a checkpoint to the journal once the events waiting now are handled: state(), the positions and the open orders. A backtest with [backtest] initial_state = "journal" and start_at starts from it.
        """
    def request_stop(self) -> None:
        """
        End the backtest after the current event.
        """
    def retire(self, inst: typing.Any) -> bool:
        """
        Retires the instrument: reduce-only, its orders that add cancelled; once nothing is left to trade it is known and on_instrument runs with "retired". False for one gone.
        """
    def retiring(self, inst: typing.Any) -> bool:
        """
        A retire runs on the instrument: reduce-only holds it until nothing is left to trade.
        """
    def risk_headroom(self, inst: typing.Any) -> RiskHeadroom:
        """
        What each [risk] limit still admits on the instrument now; an order of exactly a room passes that limit.
        """
    def send(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex, price: typing.Any, qty: typing.Any, *, post_only: bool = False, reduce_only: bool = False, ioc: bool = False, tag: typing.SupportsInt | typing.SupportsIndex = 0, value: typing.Any = None) -> int:
        """
        Send a limit order (risk-checked, journaled); returns its client order id. The price is rounded passively to the tick and the quantity down to the lot. With a value ([capacity]) it is sent only if that covers the price of its order slot. Raises OrderRejected.
        """
    def send_raw(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex, price_raw: typing.Any, qty_raw: typing.Any, *, post_only: bool = False, reduce_only: bool = False, ioc: bool = False, tag: typing.SupportsInt | typing.SupportsIndex = 0, value: typing.Any = None) -> int:
        ...
    def set_funding_need(self, inst: typing.Any, quote: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        The quote the instrument's bids want resting (its quote asset; a derivative's settlement asset); zero or less clears it. A pool treasury with targets = "demand" funds each account for the needs of the instruments whose home it is.
        """
    def set_home(self, inst: typing.Any, venue: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Move the instrument's home to that account of its pool (journaled). With placement = "home" its adding orders on other accounts are cancelled. False when its pool keeps no homes or the venue is not of the pool.
        """
    def set_quotes(self, inst: typing.Any, bids: typing.Any = None, asks: typing.Any = None) -> bool:
        """
        Desired ladder as sequences of (price, qty) floats, level 0 first (at most 8 per side); (price, qty, value) or (price, qty, value, keep) also state what the level is worth ([capacity]). Prices are rounded to the tick passively (bids down, asks up), quantities down to the lot; a non-positive price or quantity drops the level. Returns False when quoting is disabled.
        """
    def set_quotes_raw(self, inst: typing.Any, bids: typing.Any = None, asks: typing.Any = None) -> bool:
        """
        Like set_quotes with raw int prices and quantities (1e-8 scale), used as given.
        """
    def sweeping(self, venue: typing.SupportsInt | typing.SupportsIndex = 0) -> bool:
        """
        The pool sweeps now ([venues.<primary>.pool] sweep): its pieces go home by internal transfer and its spot sells go to the home. False in a dry run, while its breaker is open and once the day's transfers are used.
        """
    def tier(self, inst: typing.Any) -> str:
        """
        The instrument's tier: "known", "watched" or "quoted".
        """
    def venue_health(self, venue: typing.SupportsInt | typing.SupportsIndex = 0) -> VenueHealth:
        """
        Feed lag, order round trip and the feed-lag gate of a venue.
        """
    def venue_name(self, venue: typing.SupportsInt | typing.SupportsIndex) -> str:
        """
        The [venues.<name>] of a venue id.
        """
    def working_quote(self, inst: typing.Any, side: typing.SupportsInt | typing.SupportsIndex, level: typing.SupportsInt | typing.SupportsIndex = 0) -> typing.Any:
        """
        The open order in a quote slot, or None.
        """
    @property
    def instruments(self) -> tuple:
        """
        Every instrument of the table, as a tuple of Instrument (index == id).
        """
    @property
    def killed(self) -> bool:
        ...
    @property
    def max_instruments(self) -> int:
        """
        How many instruments the table may hold, those listed while the session runs included ([engine] max_instruments).
        """
    @property
    def now_ns(self) -> int:
        """
        Engine time of the event, timer, start or stop being processed (ns).
        """
    @property
    def quoting_enabled(self) -> bool:
        ...
class Fees:
    """
    Maker and taker rates of one instrument (a copy).
    """
    def __repr__(self) -> str:
        ...
    @property
    def maker_bps(self) -> float:
        ...
    @property
    def maker_cbps(self) -> int:
        ...
    @property
    def taker_bps(self) -> float:
        ...
    @property
    def taker_cbps(self) -> int:
        ...
class RiskHeadroom:
    """
    What each [risk] limit still admits on one instrument (a copy). None where the limit is off.
    """
    @property
    def balance_buy_qty(self) -> float | None:
        ...
    @property
    def balance_buy_qty_raw(self) -> int | None:
        ...
    @property
    def balance_sell_qty(self) -> float | None:
        ...
    @property
    def balance_sell_qty_raw(self) -> int | None:
        ...
    @property
    def buy_qty(self) -> float | None:
        ...
    @property
    def buy_qty_raw(self) -> int | None:
        ...
    @property
    def exposure_buy_notional(self) -> float | None:
        ...
    @property
    def exposure_buy_notional_raw(self) -> int | None:
        ...
    @property
    def exposure_sell_notional(self) -> float | None:
        ...
    @property
    def exposure_sell_notional_raw(self) -> int | None:
        ...
    @property
    def gross_notional(self) -> float | None:
        ...
    @property
    def gross_notional_raw(self) -> int | None:
        ...
    @property
    def loss_budget(self) -> float | None:
        ...
    @property
    def loss_budget_raw(self) -> int | None:
        ...
    @property
    def max_order_notional(self) -> float | None:
        ...
    @property
    def max_order_notional_raw(self) -> int | None:
        ...
    @property
    def max_order_qty(self) -> float | None:
        ...
    @property
    def max_order_qty_raw(self) -> int | None:
        ...
    @property
    def net_buy_notional(self) -> float | None:
        ...
    @property
    def net_buy_notional_raw(self) -> int | None:
        ...
    @property
    def net_sell_notional(self) -> float | None:
        ...
    @property
    def net_sell_notional_raw(self) -> int | None:
        ...
    @property
    def open_orders(self) -> int | None:
        ...
    @property
    def order_tokens(self) -> int | None:
        ...
    @property
    def sell_qty(self) -> float | None:
        ...
    @property
    def sell_qty_raw(self) -> int | None:
        ...
    @property
    def underlying_buy_qty(self) -> float | None:
        ...
    @property
    def underlying_buy_qty_raw(self) -> int | None:
        ...
    @property
    def underlying_sell_qty(self) -> float | None:
        ...
    @property
    def underlying_sell_qty_raw(self) -> int | None:
        ...
class VenueHealth:
    """
    Feed lag and order round trip of one venue (a copy); durations in ns, 0 before the first sample.
    """
    def __repr__(self) -> str:
        ...
    @property
    def ack_rtt_ns(self) -> int:
        ...
    @property
    def ack_rtt_smoothed_ns(self) -> int:
        ...
    @property
    def ack_samples(self) -> int:
        ...
    @property
    def ack_updated_ns(self) -> int:
        ...
    @property
    def feed_lag_base_ns(self) -> int:
        ...
    @property
    def feed_lag_excess_ns(self) -> int:
        ...
    @property
    def feed_lag_ns(self) -> int:
        ...
    @property
    def gate_engagements(self) -> int:
        ...
    @property
    def gated(self) -> bool:
        ...
    @property
    def md_samples(self) -> int:
        ...
    @property
    def md_updated_ns(self) -> int:
        ...
class OrderBudget:
    """
    What the [risk] rate limit and a venue's own limits still admit (a copy). The venue's windows are (used, limit) or None where it declares none; a backtest knows no venue.
    """
    def __repr__(self) -> str:
        ...
    @property
    def local_tokens(self) -> int | None:
        ...
    @property
    def orders_10s(self) -> tuple[int, int] | None:
        ...
    @property
    def orders_1d(self) -> tuple[int, int] | None:
        ...
    @property
    def orders_1m(self) -> tuple[int, int] | None:
        ...
    @property
    def orders_remaining(self) -> int | None:
        ...
    @property
    def venue_known(self) -> bool:
        ...
    @property
    def venue_paused(self) -> bool:
        ...
    @property
    def wait_ns(self) -> int | None:
        ...
    @property
    def weight(self) -> tuple[int, int] | None:
        ...
class Capacity:
    """
    What an order slot on one account costs now ([capacity], a copy), in the quote currency. on is False without [capacity].
    """
    def __repr__(self) -> str:
        ...
    @property
    def day(self) -> float:
        ...
    @property
    def floor(self) -> float:
        ...
    @property
    def on(self) -> bool:
        ...
    @property
    def price(self) -> float:
        ...
    @property
    def weight(self) -> float:
        ...
    @property
    def window(self) -> float:
        ...
    @property
    def window_orders(self) -> int:
        ...
    @property
    def window_share(self) -> float:
        ...
    @property
    def window_used(self) -> int:
        ...
class RiskReject:
    """
    A new order or replace the engine's own risk check refused (on_risk_reject): nothing was sent. A copy.
    """
    def __repr__(self) -> str:
        ...
    @property
    def inst(self) -> int:
        ...
    @property
    def order_id(self) -> int:
        ...
    @property
    def post_only(self) -> bool:
        ...
    @property
    def price(self) -> float:
        ...
    @property
    def price_raw(self) -> int:
        ...
    @property
    def qty(self) -> float:
        ...
    @property
    def qty_raw(self) -> int:
        ...
    @property
    def reason(self) -> str:
        ...
    @property
    def replace(self) -> bool:
        ...
    @property
    def side(self) -> int:
        ...
    @property
    def tag(self) -> int:
        ...
    @property
    def time_ns(self) -> int:
        ...
class Balance:
    """
    One asset of a venue's account now (a copy): free, locked and total are the venue's last report moved by this engine's orders and fills since; equity and maintenance are the report's.
    """
    def __repr__(self) -> str:
        ...
    @property
    def as_of_ns(self) -> int:
        ...
    @property
    def equity(self) -> float:
        ...
    @property
    def equity_raw(self) -> int:
        ...
    @property
    def free(self) -> float:
        ...
    @property
    def free_raw(self) -> int:
        ...
    @property
    def known(self) -> bool:
        ...
    @property
    def locked(self) -> float:
        ...
    @property
    def locked_raw(self) -> int:
        ...
    @property
    def maintenance(self) -> float:
        ...
    @property
    def maintenance_raw(self) -> int:
        ...
    @property
    def total(self) -> float:
        ...
    @property
    def total_raw(self) -> int:
        ...
class Margin:
    """
    A venue's margin (a copy): its account-wide margin where it reports one, else the settlement asset of its first derivative.
    """
    def __repr__(self) -> str:
        ...
    @property
    def account(self) -> bool:
        ...
    @property
    def as_of_ns(self) -> int:
        ...
    @property
    def asset(self) -> str:
        ...
    @property
    def available(self) -> float:
        ...
    @property
    def available_raw(self) -> int:
        ...
    @property
    def equity(self) -> float:
        ...
    @property
    def equity_raw(self) -> int:
        ...
    @property
    def initial(self) -> float:
        ...
    @property
    def initial_raw(self) -> int:
        ...
    @property
    def known(self) -> bool:
        ...
    @property
    def maintenance(self) -> float:
        ...
    @property
    def maintenance_raw(self) -> int:
        ...
    @property
    def wallet(self) -> float:
        ...
    @property
    def wallet_raw(self) -> int:
        ...
class RefPrice:
    """
    A venue's mark or index price of a derivative now (a copy). stale: older than [accounting] stale_mark_ms, or never reported; usable: reported and not stale.
    """
    def __repr__(self) -> str:
        ...
    @property
    def at_ns(self) -> int:
        ...
    @property
    def price(self) -> float:
        ...
    @property
    def price_raw(self) -> int:
        ...
    @property
    def stale(self) -> bool:
        ...
    @property
    def usable(self) -> bool:
        ...
class Funding:
    """
    A venue's funding of a perpetual now (a copy): the rate per interval it will apply at next_ns (0: continuous); positive: longs pay shorts. stale: older than [accounting] stale_funding_ms, or never reported.
    """
    def __repr__(self) -> str:
        ...
    def over(self, seconds: typing.SupportsFloat | typing.SupportsIndex) -> float:
        """
        The rate over a holding time of `seconds`: rate * seconds / interval.
        """
    @property
    def at_ns(self) -> int:
        ...
    @property
    def interval_ns(self) -> int:
        ...
    @property
    def next_ns(self) -> int:
        ...
    @property
    def rate(self) -> float:
        ...
    @property
    def stale(self) -> bool:
        ...
    @property
    def usable(self) -> bool:
        ...
class _SlowChannel:
    """
    Internal: the channel between the engine and a strategy's slow methods. The constructor (tests, live runner) makes one whose updates go to its own ring.
    """
    def __init__(self, instruments: typing.SupportsInt | typing.SupportsIndex = 1, fills_capacity: typing.SupportsInt | typing.SupportsIndex = 4096, recent_rows: typing.SupportsInt | typing.SupportsIndex = 4096, snapshot_interval_ns: typing.SupportsInt | typing.SupportsIndex = 10000000, symbols: collections.abc.Sequence[str] = []) -> None:
        ...
    def begin_call(self, steady_ns: typing.SupportsInt | typing.SupportsIndex, timeout_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def check(self, steady_ns: typing.SupportsInt | typing.SupportsIndex) -> int:
        """
        Watchdog check: records a timeout when a call ran past its deadline; the failure code.
        """
    def close(self) -> None:
        """
        Later publishes return False.
        """
    def drain_fills(self) -> bytes:
        """
        Bytes of the SlowFill records taken out of the ring.
        """
    def end_call(self, steady_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def fail(self, code: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Record a failure unless one is recorded; True when this one is kept.
        """
    def failure(self) -> int:
        """
        The recorded failure code (0: none).
        """
    def heartbeat(self, steady_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def publish(self, inst: typing.SupportsInt | typing.SupportsIndex, fields: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex], values: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex]) -> bool:
        """
        Send a validated update (inst -1: every instrument). False when refused or closed.
        """
    def recent(self, inst: typing.SupportsInt | typing.SupportsIndex) -> tuple[bytes, int]:
        """
        (bytes of SlowRecentRow oldest first, rows dropped since the previous call).
        """
    def snapshot(self) -> tuple[int, int, bool, bool, bytes]:
        """
        (ts_ns, version, quoting_enabled, killed, bytes of SlowInstrumentState per instrument).
        """
    @property
    def closed(self) -> bool:
        ...
    @property
    def fills_capacity(self) -> int:
        """
        Fills the ring holds.
        """
    @property
    def instruments(self) -> int:
        """
        Instruments.
        """
    @property
    def last_heartbeat(self) -> int:
        ...
    @property
    def published(self) -> int:
        ...
    @property
    def recent_rows(self) -> int:
        """
        Rows per instrument in the recent window.
        """
    @property
    def refused(self) -> int:
        ...
    @property
    def symbols(self) -> list[str]:
        """
        Instrument symbols by id.
        """
class InputWriter:
    """
    The producer of an [[inputs]] stream: writes records into the ring a running session made. One writer per ring; a session that restarts makes the ring again and the writer follows within a second.
    """
    @staticmethod
    def create(path: str, schema: str, ring_bytes: typing.SupportsInt | typing.SupportsIndex = 1048576) -> InputWriter:
        """
        A writer that makes its own ring at `path`, for a session reading it with source = "shm:<path>". A ring already there is replaced unless another writer holds it.
        """
    def __init__(self, path: str, schema: str) -> None:
        ...
    def write(self, key: str, **kwargs) -> bool:
        """
        write(key, *, sent_ns=None, **fields). One record for `key` ("venue:symbol"; "" for a stream without keys), its fields as keyword arguments (floats for px, qty, ratio and notional; a missing field is 0). sent_ns is the record's timestamp (UTC ns; default now). False when the ring is full: the record is dropped.
        """
    @property
    def dropped(self) -> int:
        ...
    @property
    def path(self) -> str:
        ...
    @property
    def written(self) -> int:
        ...
class OutputReader:
    """
    The reader of an [[outputs]] stream's ring: read() returns (key, seq, sent_ns, fields) or None.
    """
    def __init__(self, path: str, schema: str) -> None:
        ...
    def read(self) -> typing.Any:
        ...
    @property
    def gaps(self) -> int:
        ...
def _expand_grid(grid: typing.Any) -> list:
    """
    Internal: the points of a sweep grid or list in fastmm.sweep's order, with the caller's values.
    """
def _fold_edges(config: BacktestConfig, data: typing.Any, folds: typing.SupportsInt | typing.SupportsIndex, metric: typing.Any) -> list[int]:
    """
    Internal: the folds + 1 edges of fastmm.walk_forward's folds over `data` (empty for one fold), after checking folds and metric.
    """
def _hot_abi() -> dict:
    """
    Internal: layout of the hot hook C ABI (include/fastmm/strategies/hot_abi.h).
    """
def _hot_fixed_raw(x: typing.SupportsFloat | typing.SupportsIndex) -> int:
    """
    Internal (tests): the `_raw` twin the engine computes for a published float.
    """
def _hot_hold_gil(min_calls: typing.SupportsInt | typing.SupportsIndex, timeout_s: typing.SupportsFloat | typing.SupportsIndex) -> tuple[bool, int]:
    """
    Internal (tests): wait for a hot backtest to start, then hold the GIL until its hooks have run min_calls more times. Returns (reached, calls).
    """
def _journal_config(path: typing.Any) -> BacktestConfig:
    """
    Internal: the configuration a journal embeds (RuntimeError when it has none).
    """
def _journal_params(path: str) -> dict[str, str]:
    """
    Internal: the strategy parameters a journal's embedded configuration sets, from its prologue alone; fastmm.shadow uses it.
    """
def _replay_hot_strategy(path: typing.Any, config: BacktestConfig, name: str, program: dict, verify: bool, param_updates: bool) -> dict:
    """
    Internal: replay of a compiled hot strategy from a journal; use fastmm.replay().
    """
def _result_difference(a: BacktestResult, b: BacktestResult) -> str:
    """
    Internal: the first thing two results differ in (bt::result_difference), '' when none; fastmm.sweep(verify=...) checks its points with it.
    """
def _run_hot_strategy(config: BacktestConfig, data: typing.Any, name: str, params: dict, program: dict, metadata: str = '', slow: typing.Any = None) -> tuple:
    """
    Internal: backtest of a compiled hot strategy with the GIL released; use fastmm.run_backtest(config, data, strategy=MyStrategy).
    """
def _run_strategy(config: BacktestConfig, data: typing.Any, instance: typing.Any, name: str, hooks: collections.abc.Sequence[str], params: dict, balances: typing.Any = None, perp_states: typing.Any = None) -> tuple:
    """
    Internal: backtest of a fastmm.Strategy instance with the GIL held; use fastmm.run_backtest(config, data, strategy=MyStrategy). `balances`: BalanceMsg rows (ts_ns, venue, asset, free, locked, total, equity, maintenance, flags) merged into the data by time. `perp_states`: PerpStateMsg rows (ts_ns, inst, mark, index, funding_rate, funding_interval_s, next_funding_ns), a None field not carried.
    """
def _shadow(journal: str, variants: typing.Any, threads: typing.SupportsInt | typing.SupportsIndex = 1, window_s: typing.SupportsInt | typing.SupportsIndex = 60, settle_s: typing.SupportsInt | typing.SupportsIndex = 10, max_lag_s: typing.SupportsInt | typing.SupportsIndex = 300, report: str = '', status: str = '') -> tuple[str, dict]:
    """
    Internal: a registered C++ strategy's live point and variants over a journal as it is written (backtest/shadow.hpp); fastmm.shadow uses it.
    """
def _shadow_hot_strategy(journal: str, variants: list, programs: list, metadata: str, options: dict) -> tuple:
    """
    Internal: the live point and the variants of a compiled hot strategy over a journal as it is written (backtest/shadow.hpp); fastmm.shadow uses it.
    """
def _shared_start(config: BacktestConfig) -> BacktestConfig:
    """
    Internal: the config every point of a sweep starts from: state_file read once into the strategy's initial state and dropped, so no point writes its end state back.
    """
def _slow_abi() -> dict:
    """
    Internal: layout of the slow channel structs (include/fastmm/strategies/slow_channel.hpp).
    """
def _store_pnl(path: typing.Any, instrument: str = '', from_day: str = '', to_day: str = '') -> tuple[list[str], list[list[str]]]:
    """
    Internal: (columns, rows) of fastmm-pnl's pnl query; raw columns as exact decimals.
    """
def _summary_only(result: BacktestResult) -> BacktestResult:
    """
    Internal: a copy of the result without its fills, equity bars and orders (fastmm.sweep(summary_only=True)).
    """
def _sweep_hot_strategy(configs: list, data: typing.Any, name: str, params: list, programs: list, metadata: str, slows: list, threads: typing.SupportsInt | typing.SupportsIndex = 0, summary_only: bool = False) -> list:
    """
    Internal: the points of a sweep of a compiled hot strategy in multiverses (one pass over the data per batch of points, backtest/multiverse.hpp); fastmm.sweep and walk_forward use it under the queue fill models.
    """
def _walk_forward_report(grid: typing.Any, metric: typing.Any, folds: list) -> dict:
    """
    Internal: fastmm.walk_forward's report from results run elsewhere; folds is [(start_ns, end_ns, [BacktestResult per grid point])], one entry for folds=1 with start_ns = end_ns = 0.
    """
def build_info() -> str:
    """
    Compiler, flags and build type of the native module.
    """
def convert_data(data: str, out: str, config: BacktestConfig) -> int:
    """
    Decode a data source into an .fmj journal, the format a backtest replays fastest, and return the number of events written. The instruments come from `config`; 'synthetic' records the synthetic market of config's [sim] and [backtest] duration_s.
    """
def data_sources() -> str:
    """
    The registered market-data sources, their options and what each one carries.
    """
def disable_logging() -> None:
    """
    Flush pending log records, stop the logger thread and close the log file.
    """
def enable_logging(level: str = 'warn', path: typing.Any = None) -> None:
    """
    Start writing C++ log records at `level` or above to `path` (appending) or to stderr. Calling it again restarts the logger with the new settings.
    """
def evaluate_signal(table: FeatureTable, values: typing.Any, name: typing.Any = None, buckets: typing.SupportsInt | typing.SupportsIndex = 10, blocks: typing.SupportsInt | typing.SupportsIndex = 10) -> dict:
    """
    Information coefficient, bucket table and conditional touch markout of a signal, per horizon of `table`.
    
    values: a float64 array with one entry per row, or the name of a built-in feature ('imbalance', 'microprice_edge_bps', 'spread_bps').
    name: label for the report; defaults to the feature name or 'signal'.
    buckets: equal-count buckets of the signal; 10 is a decile table.
    blocks: contiguous equal-sized blocks the IC is recomputed over.
    
    Each horizon reports 'ic' (Spearman), the per-block ICs, and buckets holding 'forward_bps' (the mean forward mid move), 'half_spread_bps', and 'buy_bps' / 'sell_bps': what a quote resting at the touch would have made or lost by the horizon, gross of fees, in basis points of the mid.
    """
def features(data: typing.Any, horizons: typing.Any = None, imbalance_levels: typing.SupportsInt | typing.SupportsIndex = 1, subsample: typing.SupportsFloat | typing.SupportsIndex = 0.0, sample_book_updates: bool = True, sample_trades: bool = False, instruments: typing.SupportsInt | typing.SupportsIndex = 1) -> FeatureTable:
    """
    Book features and forward mid moves from a market-data source.
    
    data: a '<source>:<args>' spec ('binance:BTCUSDT,2024-03-27'), a .fmj/.csv path, or a dict of numpy columns, the same argument run_backtest() takes.
    horizons: forward horizons in seconds; None uses 0.1, 1, 10 and 60.
    imbalance_levels: book levels summed into the imbalance column; 1 is the touch.
    subsample: minimum spacing between rows in seconds; 0 samples every book update.
    sample_book_updates / sample_trades: what emits a row. With book updates off and trades on, the table has one row per trade, at the timestamps a backtest's fills land on.
    instruments: books kept; events for a higher instrument id are ignored.
    """
def input_ring_path(engine: str, stream: str) -> str:
    """
    The ring a session named `engine` makes for its [[inputs]] stream: /dev/shm/fastmm-<engine>.in.<stream>.
    """
def inspect_journal(path: typing.Any) -> dict:
    """
    Header and message counts of an .fmj journal.
    """
def output_ring_path(engine: str, stream: str) -> str:
    """
    The ring a session makes for its [[outputs]] stream: /dev/shm/fastmm-<engine>.out.<stream>.
    """
def run_backtest(config: BacktestConfig, data: typing.Any = None, strategy: str | None = None) -> BacktestResult:
    """
    Run one backtest with the GIL released.
    
    data: None (config.source), a source spec ('synthetic', 'binance:BTCUSDT,2024-03-27'; fastmm.data_sources() lists them), a .fmj or .csv path, a list of specs or paths merged by event time (one per venue), or a dict of numpy arrays {ts: int64, type: uint8, inst: uint32, side: int8, price: int64 (raw 1e-8) | float64, qty: int64 | float64, seq: uint64 (optional)} used without copying.
    strategy: registry name; defaults to config.strategy.
    """
def strategies() -> dict:
    """
    Registered strategies and their parameter schemas: {name: [{'name', 'type', 'default', 'min', 'max', 'doc'}, ...]}.
    """
def sweep(config: BacktestConfig, grid: typing.Any, data: typing.Any = None, strategy: str | None = None, threads: typing.SupportsInt | typing.SupportsIndex = 0, summary_only: bool = False) -> list:
    """
    Parameter sweep of a registered C++ strategy on a thread pool (GIL released). grid: {name: [values]}, every combination, or a list of points [{name: value}]; a name is a strategy parameter or one of the BacktestConfig settings latency_fixed_us, latency_jitter_us, latency_md_us, latency_md_jitter_us, p_drop, queue_conservatism, maker_fee_bps and taker_fee_bps. Returns [(params, BacktestResult)] in the points' order, a grid's first name varying slowest. Every worker opens its own cursor over `data` (same forms as run_backtest). threads <= 0 uses every hardware thread. Under fill_model l2_queue or l3_queue the points share their passes over the data, with the results each gives alone (backtest/multiverse.hpp). summary_only: each result keeps its metrics, counts and markouts but not its fills, equity bars and orders. fastmm.sweep also takes a fastmm.Strategy class.
    """
def walk_forward(config: BacktestConfig, grid: typing.Any, folds: typing.SupportsInt | typing.SupportsIndex, data: typing.Any = None, metric: typing.Any = 'net_pnl', strategy: str | None = None, threads: typing.SupportsInt | typing.SupportsIndex = 0, summary_only: bool = False) -> dict:
    """
    Walk-forward sweep: the points (a grid or a list, as in sweep) run on `folds` consecutive time slices of `data`, and the best point of fold i-1 by `metric` is scored on fold i. metric: net_pnl, realized_pnl, sharpe_bar, spread_captured_bps, or a callable of a BacktestResult returning a number, higher is better. Returns a dict: metric, folds (start_ts, end_ts, best, chosen, in_sample, out_of_sample, hindsight, scores, points), mean_in_sample, mean_out_of_sample, mean_hindsight, choice_changes and table (the printable report). folds=1 runs exactly fastmm.sweep. The synthetic market needs fill_model='l2_queue' for folds > 1. This entry point runs a registered C++ strategy; fastmm.walk_forward also takes a fastmm.Strategy class.
    """
_SWEEP_SETTINGS: tuple = ('latency_fixed_us', 'latency_jitter_us', 'latency_md_us', 'latency_md_jitter_us', 'p_drop', 'queue_conservatism', 'maker_fee_bps', 'taker_fee_bps')
__version__: str = '0.14.0'
_store_schema_version: int = 16
