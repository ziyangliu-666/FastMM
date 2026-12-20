"""FastMM - market-making engine (Python bindings; docs/python.md).

A strategy with @fastmm.hot methods (compiled with Numba) runs in backtests, replays and live:

    import fastmm

    class MyMM(fastmm.Strategy):
        @fastmm.hot
        def on_book(self, ctx, book):
            ...

    cfg = fastmm.BacktestConfig.from_toml("configs/backtest-example.toml")
    result = fastmm.run_backtest(cfg, data="synthetic", strategy=MyMM)
    print(result.summary_table())
    frames = result.to_pandas()          # fills / equity / orders / markouts DataFrames
    fastmm.run_live(MyMM, "configs/sim-local.toml")    # needs fastmm-engine-live

A class with plain fastmm.Strategy hooks (no @fastmm.hot) runs in backtests only.
"""

from ._core import (
    BacktestConfig,
    BacktestResult,
    BalanceView,
    BookTickerView,
    BookView,
    ConfigError,
    ConnectionView,
    Context,
    FeatureTable,
    FillView,
    InputWriter,
    Instrument,
    OptionTickerView,
    Order,
    OrderBook,
    OrderUpdateView,
    OutputReader,
    PerpStateView,
    Portfolio,
    PositionView,
    TradeView,
    __version__,
    build_info,
    convert_data,
    data_sources,
    disable_logging,
    enable_logging,
    evaluate_signal,
    features,
    input_ring_path,
    inspect_journal,
    output_ring_path,
    strategies,
)
from ._hot.decl import HotCompileError, State, hot
from ._hot.views import HotBook, HotContext
from ._slow.decl import every
from ._slow.replay import ReplayResult, replay
from ._shadow import shadow
from ._sweep import sweep, walk_forward
from .data import load_csv
from .live import run_live
from .report import write_report
from .results import FIXED_SCALE, markout_frame, sweep_frame, to_pandas
from .store import Store, open_store
from .strategy import (
    BUY,
    LIQUIDITY_UNKNOWN,
    MAKER,
    SELL,
    TAKER,
    OrderRejected,
    Param,
    StaleViewError,
    Strategy,
    StrategyError,
    run_backtest,
)

__all__ = [
    "BUY",
    "FIXED_SCALE",
    "HotBook",
    "HotCompileError",
    "HotContext",
    "LIQUIDITY_UNKNOWN",
    "MAKER",
    "SELL",
    "TAKER",
    "BacktestConfig",
    "BacktestResult",
    "BalanceView",
    "BookTickerView",
    "BookView",
    "ConfigError",
    "ConnectionView",
    "Context",
    "FeatureTable",
    "FillView",
    "InputWriter",
    "Instrument",
    "OptionTickerView",
    "Order",
    "OrderBook",
    "OrderRejected",
    "OrderUpdateView",
    "OutputReader",
    "PerpStateView",
    "Param",
    "Portfolio",
    "PositionView",
    "ReplayResult",
    "StaleViewError",
    "State",
    "Store",
    "Strategy",
    "StrategyError",
    "TradeView",
    "__version__",
    "build_info",
    "convert_data",
    "data_sources",
    "disable_logging",
    "enable_logging",
    "evaluate_signal",
    "every",
    "features",
    "hot",
    "input_ring_path",
    "inspect_journal",
    "load_csv",
    "open_store",
    "output_ring_path",
    "replay",
    "run_backtest",
    "run_live",
    "strategies",
    "shadow",
    "sweep",
    "sweep_frame",
    "walk_forward",
    "markout_frame",
    "to_pandas",
    "write_report",
]


def __getattr__(name: str):  # noqa: ANN202
    # fastmm.fx imports numba, so it loads on first use.
    if name == "fx":
        import importlib

        return importlib.import_module(".fx", __name__)
    raise AttributeError(f"module 'fastmm' has no attribute {name!r}")
