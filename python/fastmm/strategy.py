"""Python strategies (ADR-0012, section 7).

A strategy is a ``fastmm.Strategy`` subclass with the C++ hook names and argument order, and
``fastmm.Param`` descriptors for its parameters::

    class SkewMM(fastmm.Strategy):
        half_spread_bps = fastmm.Param(5.0, min=0.0, max=10_000.0, doc="half spread, bps")

        def on_book(self, ctx, inst, book):
            ...

    result = fastmm.run_backtest(cfg, data="synthetic", strategy=SkewMM, params={...})

Only the hooks a class defines are called. The hooks run inside the C++ engine
(``Engine<PyStrategy, SimClock, SimTransport, InlineFeed>``), so risk checks, the OMS, the quote
manager, the journal and the outbound hash are the ones C++ strategies use.
"""

from __future__ import annotations

import functools
import inspect
import math
import operator
import os
import re
import warnings
from decimal import Decimal
from typing import (
    TYPE_CHECKING,
    Any,
    Dict,
    Generic,
    List,
    Mapping,
    Optional,
    Tuple,
    Type,
    TypeVar,
    Union,
    overload,
)

from . import _core
from ._hot import decl as _hot_decl

if TYPE_CHECKING:  # pragma: no cover
    from ._core import BacktestConfig, BacktestResult

__all__ = [
    "BUY",
    "SELL",
    "LIQUIDITY_UNKNOWN",
    "MAKER",
    "TAKER",
    "HOOKS",
    "OrderRejected",
    "Param",
    "StaleViewError",
    "Strategy",
    "StrategyError",
    "run_backtest",
]

BUY = 0
"""Side of a bid / buy order (the ``side`` columns of results use the same numbers)."""
SELL = 1
"""Side of an ask / sell order."""
LIQUIDITY_UNKNOWN = 0
MAKER = 1
TAKER = 2

StaleViewError = _core.StaleViewError
OrderRejected = _core.OrderRejected

# Hook name -> positional parameters after self (the C++ table in strategies/hooks.hpp).
HOOKS: Dict[str, Tuple[str, ...]] = {
    "on_start": ("ctx",),
    "on_stop": ("ctx",),
    "on_book": ("ctx", "inst", "book"),
    "on_book_ticker": ("ctx", "inst", "msg"),
    "on_trade": ("ctx", "inst", "trade"),
    "on_option_ticker": ("ctx", "inst", "msg"),
    "on_fill": ("ctx", "fill"),
    "on_order_update": ("ctx", "update"),
    "on_timer": ("ctx", "timer_id", "tag"),
    "on_connection": ("ctx", "msg"),
    "on_quoting": ("ctx", "enabled"),
    "on_balance": ("ctx", "msg"),
    "on_perp_state": ("ctx", "inst", "msg"),
    "on_risk_reject": ("ctx", "reject"),
    "on_instrument_rules": ("ctx", "inst"),
    "on_instrument": ("ctx", "inst", "kind", "tier"),
}

# Likely misspellings, as in the C++ checker: a warning, because a helper may use such a name.
_NEAR_MISSES: Dict[str, str] = {
    "on_fills": "on_fill",
    "on_execution": "on_fill",
    "on_trades": "on_trade",
    "on_order_book": "on_book",
    "on_orderbook": "on_book",
    "on_book_update": "on_book",
    "on_depth": "on_book",
    "on_tick": "on_book",
    "on_bbo": "on_book_ticker",
    "on_ticker": "on_book_ticker",
    "on_options_ticker": "on_option_ticker",
    "on_order": "on_order_update",
    "on_order_event": "on_order_update",
    "on_timer_fired": "on_timer",
    "on_connection_state": "on_connection",
    "on_disconnect": "on_connection",
    "on_init": "on_start",
    "on_shutdown": "on_stop",
    "on_quote": "on_quoting",
    "on_balances": "on_balance",
    "on_perp": "on_perp_state",
    "on_funding": "on_perp_state",
    "on_mark": "on_perp_state",
    "on_reject": "on_risk_reject",
    "on_risk_rejected": "on_risk_reject",
    "onBook": "on_book",
    "OnBook": "on_book",
    "onTrade": "on_trade",
    "onFill": "on_fill",
}


class StrategyError(RuntimeError):
    """A strategy hook raised. The original exception (with its traceback) is ``__cause__``;
    ``result`` is the partial BacktestResult of the run, which stopped after the failing event."""

    def __init__(self, message: str, result: "Optional[BacktestResult]" = None,
                 hook: str = "", now_ns: int = 0, events: int = 0, status: int = 0,
                 fail_code: int = 0, kill_reason: str = "", slow_failure: str = "",
                 symbol: str = "", point: Optional[Mapping[str, Any]] = None) -> None:
        super().__init__(message if point is None else f"at the point {dict(point)}: {message}")
        self.result = result
        self.hook = hook
        self.now_ns = now_ns
        self.events = events
        # Hot hooks: the hook status (1 exception, 2 ctx.fail, 3 bad float level), the code passed
        # to ctx.fail() and the kill reason.
        self.status = status
        self.fail_code = fail_code
        self.kill_reason = kill_reason
        # Hot hooks: the instrument the failing call ran for.
        self.symbol = symbol
        # Slow methods: "exception" or "fills overflow" when the slow tier stopped the run.
        self.slow_failure = slow_failure
        # In a sweep or walk-forward: the point that failed.
        self.point = point


# ---- parameters ----------------------------------------------------------------------------------

T = TypeVar("T", bool, int, float)

_INT_RE = re.compile(r"[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?\Z")
_FLOAT_RE = re.compile(r"[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?\Z")
_TRUE = ("true", "1", "yes", "on")
_FALSE = ("false", "0", "no", "off")


def _format_double(x: float) -> str:
    """std::to_chars(double) shortest form: fixed or scientific, whichever is shorter."""
    if x == 0.0:
        return "-0" if math.copysign(1.0, x) < 0 else "0"
    sign, digits, exp = Decimal(repr(x)).as_tuple()
    ds = "".join(str(d) for d in digits).rstrip("0") or "0"
    exp = int(exp) + (len(digits) - len(ds))  # value == int(ds) * 10**exp
    n = len(ds)
    if exp >= 0:
        fixed = ds + "0" * exp
    elif n + exp > 0:
        fixed = ds[: n + exp] + "." + ds[n + exp:]
    else:
        fixed = "0." + "0" * (-(n + exp)) + ds
    e10 = exp + n - 1
    sci = ds[0] + ("." + ds[1:] if n > 1 else "") + "e" + ("-" if e10 < 0 else "+")
    sci += f"{abs(e10):02d}"
    out = fixed if len(fixed) <= len(sci) else sci
    return ("-" if sign else "") + out


def _value_string(value: Any) -> str:
    """The string form the C++ parameter parser receives from Python (repr for floats)."""
    if isinstance(value, str):
        return value
    try:
        import numpy as np  # numpy scalars behave like the builtins they wrap

        if isinstance(value, np.bool_):
            value = bool(value)
        elif isinstance(value, np.integer):
            value = int(value)
        elif isinstance(value, np.floating):
            value = float(value)
    except ImportError:  # pragma: no cover
        pass
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, float):
        return repr(value)
    raise TypeError(f"parameter values must be str, int, float or bool, got {type(value).__name__}")


def _parse_int(s: str) -> Optional[int]:
    """detail::parse_scaled_decimal(s, 0): '3', '3.0', '2e3'; no fractional part may remain."""
    if not _INT_RE.match(s):
        return None
    d = Decimal(s)
    if d != d.to_integral_value():
        return None
    v = int(d)
    return v if -(2**63) <= v < 2**63 else None


def _parse_double(s: str) -> Optional[float]:
    """std::from_chars after dropping one leading '+'; finite values only."""
    if not _FLOAT_RE.match(s):
        return None
    v = float(s)
    return v if math.isfinite(v) else None


class Param(property, Generic[T]):
    """A strategy parameter: typed from its default (bool, int or float), with an optional range.

    Values from ``cfg.params`` (strings) and ``run_backtest(params=...)`` (Python scalars) are
    parsed like FASTMM_PARAM values in C++, with the same error messages. Read it as a plain
    attribute: ``self.levels``; an assignment is parsed and checked the same way.

    Hooks read parameters on every event, so a read is the C-level get of a property whose getter
    is ``operator.attrgetter("_fastmm_param_<name>")``: the instance's value, else the default the
    class holds under that name. No Python code runs.
    """

    def __init__(self, default: T, *, min: Optional[T] = None, max: Optional[T] = None,
                 doc: str = "") -> None:
        property.__init__(self)
        if isinstance(default, bool):
            self.type_name = "bool"
            self.type: type = bool
        elif isinstance(default, int):
            self.type_name, self.type = "int", int
        elif isinstance(default, float):
            self.type_name, self.type = "double", float
        else:
            raise TypeError(
                f"Param default must be bool, int or float, got {type(default).__name__}")
        if self.type is bool:
            min = False if min is None else min
            max = True if max is None else max
        self.default = default
        self.min = None if min is None else self.type(min)
        self.max = None if max is None else self.type(max)
        self.doc = doc
        self.name = ""
        self.slot = ""
        if self.type is float and not math.isfinite(default):
            raise ValueError("Param default must be finite")
        if not self._in_range(default):
            raise ValueError(f"Param default {default!r} outside [{self._bound(self.min, '-inf')}, "
                             f"{self._bound(self.max, 'inf')}]")

    def __set_name__(self, owner: type, name: str) -> None:
        self.name = name
        self.slot = "_fastmm_param_" + name
        type.__setattr__(owner, self.slot, self.default)
        property.__init__(self, operator.attrgetter(self.slot), functools.partial(Param._set, self))

    if TYPE_CHECKING:  # pragma: no cover - property's own __get__ runs
        @overload
        def __get__(self, obj: None, objtype: Optional[type] = None) -> "Param[T]": ...
        @overload
        def __get__(self, obj: object, objtype: Optional[type] = None) -> T: ...
        def __get__(self, obj: Any, objtype: Any = None) -> Any: ...

    def _set(self, obj: Any, value: Any) -> None:
        err, typed = self.parse(value)
        if err is not None:
            raise ValueError(f"parameter '{self.name}': {err}")
        self.store(obj, typed)

    def store(self, obj: Any, value: Any) -> None:
        """Sets a value parse() returned, without parsing it again."""
        obj.__dict__[self.slot] = value

    def _format(self, v: Any) -> str:
        if self.type is bool:
            return "true" if v else "false"
        if self.type is int:
            return str(v)
        return _format_double(v)

    def _in_range(self, v: Any) -> bool:
        below = self.min is not None and v < self.min
        above = self.max is not None and self.max < v
        return not (below or above)

    def _bound(self, v: Any, missing: str) -> str:
        return missing if v is None else self._format(v)

    def parse(self, value: Any) -> Tuple[Optional[str], Any]:
        """(error, typed value): error is the C++ message without the parameter name."""
        s = _value_string(value)
        if self.type is bool:
            typed: Any = True if s in _TRUE else False if s in _FALSE else None
            hint = " (true or false)"
        elif self.type is int:
            typed = _parse_int(s)
            hint = " (a whole number)"
        else:
            typed = _parse_double(s[1:] if s.startswith("+") else s)
            hint = " (a finite number)"
        if typed is None:
            return f"cannot parse '{s}' as {self.type_name}{hint}", None
        if not self._in_range(typed):
            return (f"value {s} outside [{self._bound(self.min, '-inf')}, "
                    f"{self._bound(self.max, 'inf')}]"), None
        return None, typed

    def format(self, value: Any) -> str:
        """The value in a form parse() accepts (the C++ formatter)."""
        return self._format(value)

    def describe(self) -> Dict[str, Any]:
        return {"name": self.name, "type": self.type_name, "default": self.default,
                "min": self.min, "max": self.max, "doc": self.doc}

    def __repr__(self) -> str:
        return f"Param({self.default!r}, min={self.min!r}, max={self.max!r}, doc={self.doc!r})"


# ---- strategy ------------------------------------------------------------------------------------

class Strategy:
    """Base class of Python strategies.

    Define any subset of the hooks (``on_start(self, ctx)``, ``on_book(self, ctx, inst, book)``,
    ``on_fill(self, ctx, fill)``, ... see ``HOOKS``); undefined hooks are never called. Declare
    parameters with ``Param``; override ``validate()`` for cross-field checks.

    ``state(self) -> bytes | str`` and ``restore(self, data: bytes) -> bool`` keep what the
    strategy has learnt: in ``BacktestConfig.state_file``, and in each journal checkpoint
    (``[engine] checkpoint_s``, ``ctx.request_checkpoint()``), which a backtest with
    ``[backtest] initial_state = "journal"`` and ``start_at`` restores. ``state_version = <int>``
    names the layout of those bytes (0 when absent); a state file or checkpoint of another version
    is refused.

    ``quote_context_names = ("fair", ...)`` names the values hot hooks publish with
    ``ctx.quote_context(...)``, which the store keeps with every fill (``fastmm-pnl
    fill-context``).
    """

    def __init__(self) -> None:
        self._fastmm_used = False

    # The HotSpec of a class with @fastmm.hot methods (set at class creation), else None.
    _fastmm_hot: "Optional[_hot_decl.HotSpec]" = None

    def __init_subclass__(cls, **kwargs: Any) -> None:
        super().__init_subclass__(**kwargs)
        cls._fastmm_hot = _hot_decl.check_class(cls, HOOKS, Param)

    # Silences the "did you mean" warning for helper methods named like a misspelt hook.
    fastmm_allow_near_miss_names = False

    @classmethod
    def strategy_name(cls) -> str:
        """Name in results and journals: ``py:<QualName>``."""
        return "py:" + cls.__qualname__

    @classmethod
    def params(cls) -> Dict[str, Param]:
        """Every Param of the class and its bases, in declaration order (bases first)."""
        out: Dict[str, Param] = {}
        for klass in reversed(cls.__mro__):
            for name, attr in vars(klass).items():
                if isinstance(attr, Param):
                    out.pop(name, None)
                    out[name] = attr
        return out

    @classmethod
    def schema(cls) -> list:
        """Parameter schema like fastmm.strategies(): [{'name', 'type', 'default', 'min', 'max',
        'doc'}, ...]; an unbounded side is None."""
        return [p.describe() for p in cls.params().values()]

    @classmethod
    def hooks(cls) -> Tuple[str, ...]:
        """The hooks this class defines, in table order. Raises TypeError for a hook with the wrong
        signature and warns about likely misspellings."""
        found = []
        for name, expected in HOOKS.items():
            attr = inspect.getattr_static(cls, name, None)
            if attr is None:
                continue
            fn = getattr(cls, name)
            want = f"{name}(self, {', '.join(expected)})"
            if not callable(fn) or isinstance(attr, (staticmethod, classmethod)):
                raise TypeError(
                    f"fastmm: {cls.__qualname__}.{name} must be a method; expected {want}")
            if not _accepts(fn, 1 + len(expected)):
                raise TypeError(
                    f"fastmm: {cls.__qualname__}.{name} has the wrong signature; expected {want}")
            found.append(name)
        if not getattr(cls, "fastmm_allow_near_miss_names", False):
            for miss, hook in _NEAR_MISSES.items():
                if inspect.getattr_static(cls, miss, None) is not None:
                    warnings.warn(f"fastmm: {cls.__qualname__}.{miss} is not a hook; did you mean "
                                  f"{hook}?", stacklevel=3)
        return tuple(found)

    def validate(self) -> Optional[str]:
        """Optional cross-field check after parameters are applied; return an error message."""
        return None

    def configure(self, params: Mapping[str, Any]) -> None:
        """Apply parameters (like C++ StrategyBase::configure): keys in sorted order, the first
        error raises ValueError and leaves the previous values."""
        declared = self.params()
        before = {name: getattr(self, name) for name in declared}
        try:
            for key in sorted(params):
                p = declared.get(key)
                if p is None:
                    raise ValueError(f"unknown parameter '{key}'")
                err, typed = p.parse(params[key])
                if err is not None:
                    raise ValueError(f"parameter '{key}': {err}")
                p.store(self, typed)
            err = self.validate()
            if err:
                raise ValueError(str(err))
        except BaseException:
            for name, value in before.items():
                declared[name].store(self, value)
            raise

    def param_values(self) -> Dict[str, str]:
        """Effective parameters as strings (BacktestResult.params)."""
        return {name: p.format(getattr(self, name)) for name, p in self.params().items()}

    def publish(self, inst: Any = None, **values: Any) -> bool:
        """New parameter values for a running strategy with slow methods, from any thread: the same
        checks and effect as ctx.publish(). False when no session of this instance runs or the
        session did not take the update."""
        publisher = self.__dict__.get("_fastmm_publisher")
        if publisher is None:
            return False
        return bool(publisher.publish(inst, values))


def _accepts(fn: Any, nargs: int) -> bool:
    try:
        sig = inspect.signature(fn)
    except (TypeError, ValueError):  # builtins without a signature: trust them
        return True
    required = total = 0
    for p in sig.parameters.values():
        if p.kind == p.VAR_POSITIONAL:
            return required <= nargs
        if p.kind in (p.POSITIONAL_ONLY, p.POSITIONAL_OR_KEYWORD):
            total += 1
            if p.default is p.empty:
                required += 1
        elif p.kind == p.KEYWORD_ONLY and p.default is p.empty:
            return False
    return required <= nargs <= total


# ---- running -------------------------------------------------------------------------------------

StrategyArg = Union[None, str, Type[Strategy], Strategy]
ConfigArg = Union["BacktestConfig", str, "os.PathLike[str]"]


def _config(config: Any) -> "BacktestConfig":
    """A BacktestConfig as it is, or the one the TOML file at a path gives."""
    if isinstance(config, _core.BacktestConfig):
        return config
    if isinstance(config, (str, os.PathLike)):
        return _core.BacktestConfig.from_toml(os.fspath(config))
    raise TypeError("config must be a fastmm.BacktestConfig or the path of its TOML file, got "
                    f"{type(config).__name__}")


def _instance(strategy: Any) -> Strategy:
    if isinstance(strategy, type) and issubclass(strategy, Strategy):
        return strategy()
    if isinstance(strategy, Strategy):
        if getattr(strategy, "_fastmm_used", False):
            raise ValueError("fastmm: this Strategy instance has already run; pass the class to "
                             "get a fresh instance per run")
        return strategy
    raise TypeError("strategy must be a registered strategy name, a fastmm.Strategy subclass or "
                    f"an unused instance, got {type(strategy).__name__}")


def resolve_strategy(name: str) -> Optional[Type[Strategy]]:
    """The fastmm.Strategy class a ``module:Class`` name imports, the form ``fastmm run`` and
    ``[strategy] name`` take; None for a registered C++ strategy name. ``py:Class`` (the name a
    result or journal carries) has no module to import from and raises ValueError."""
    if name.startswith("py:"):
        raise ValueError(f"strategy '{name}' names a Python class without its module: write "
                         f"'module:{name[3:]}' (as fastmm run takes it) or pass the class")
    module_name, sep, qualname = name.partition(":")
    if not sep:
        return None
    import importlib

    try:
        obj: Any = importlib.import_module(module_name)
        for part in qualname.split("."):
            obj = getattr(obj, part)
    except (ImportError, AttributeError) as e:
        raise ValueError(f"strategy '{name}': cannot load {qualname} from {module_name}: {e}") \
            from e
    if not (isinstance(obj, type) and issubclass(obj, Strategy)):
        raise TypeError(f"strategy '{name}' is not a fastmm.Strategy subclass")
    return obj


def _named(config: "BacktestConfig", strategy: Any) -> Any:
    """strategy, with a ``module:Class`` name (or config.strategy for None) imported."""
    if strategy is None:
        cls = resolve_strategy(config.strategy) if config.strategy else None
        return cls
    if isinstance(strategy, str):
        cls = resolve_strategy(strategy)
        if cls is None and strategy not in _core.strategies():
            raise ValueError(f"unknown strategy '{strategy}': neither a registered C++ strategy "
                             f"({', '.join(_core.strategies())}) nor 'module:Class'; pass a Python "
                             "strategy as its class")
        return strategy if cls is None else cls
    return strategy


def run_backtest(config: ConfigArg, data: Any = None, strategy: StrategyArg = None,
                 params: Optional[Mapping[str, Any]] = None, *,
                 hot_cache: bool = True, jit: bool = True, slow_delay_ms: float = 0,
                 max_param_age_ms: Optional[int] = None, fills_capacity: Optional[int] = None,
                 recent_rows: int = 4096) -> "BacktestResult":
    """Run one backtest.

    config: a BacktestConfig, or the path of a TOML file for BacktestConfig.from_toml.

    data: None (config.source / config.path), 'synthetic', a .fmj or .csv path, or a dict of numpy
    columns (see docs/python.md).

    strategy: None (config.strategy), a registered C++ strategy name, a ``module:Class`` name
    (imported, as ``fastmm run`` does), a fastmm.Strategy subclass (a fresh instance per run) or an
    unused Strategy instance.

    params: overrides applied on top of config.params (str, int, float or bool values).

    hot_cache: for a strategy with @fastmm.hot methods, whether compiled hooks are kept in
    FastMM's Numba cache directory; False compiles every hook afresh.

    jit: False runs @fastmm.hot methods as plain Python instead of compiling them. They send the
    same orders, more slowly, and print(), breakpoint() and tracebacks work: a hook that
    raises gives a StrategyError with the exception as its __cause__.

    C++ strategies run with the GIL released. A Python strategy holds the GIL for the whole run;
    a hook that raises stops the run and raises StrategyError (original exception as __cause__,
    partial result as .result). KeyboardInterrupt and SystemExit from a hook propagate unchanged,
    with the partial result as .result. Hot hooks run with the GIL released; a failing hot hook
    trips the kill switch and raises StrategyError with .status, .fail_code and .kill_reason.

    Slow methods (on_start, on_stop and @fastmm.every methods of a class with hot hooks) run at
    simulated times. slow_delay_ms: simulated delay before their publishes take effect.
    max_param_age_ms: overrides [strategy] max_param_age_ms (0 disables); None keeps the
    configured value, or when that is 0 uses 3 x the shortest @fastmm.every period and at least
    1000 ms. fills_capacity: fills the ring holds (None: from the order rate limit). recent_rows:
    rows per instrument that ctx.recent() keeps. A slow method that raises, or a full fills ring,
    stops the run and raises StrategyError with .slow_failure.
    """
    config = _config(config)
    strategy = _named(config, strategy)
    if strategy is None or isinstance(strategy, str):
        if params:
            config = config.copy()
            for key, value in params.items():
                config.set_param(key, value)
        return _core.run_backtest(config, data, strategy)

    instance = _instance(strategy)
    cls = type(instance)
    name = cls.strategy_name()
    spec = cls._fastmm_hot
    hooks = () if spec is not None else cls.hooks()
    merged: Dict[str, Any] = dict(config.params)
    if params:
        merged.update(params)
    try:
        instance.configure(merged)
    except ValueError as e:
        raise ValueError(f"{name}: {e}") from None
    instance._fastmm_used = True
    if spec is not None:
        return _run_hot(config, data, instance, name, spec, hot_cache, slow_delay_ms,
                        max_param_age_ms, fills_capacity, recent_rows, jit)
    result, error = _core._run_strategy(config, data, instance, name, list(hooks),
                                        instance.param_values())
    if error is None:
        return result
    exc, hook, now_ns, events = error
    if not isinstance(exc, Exception):  # KeyboardInterrupt, SystemExit
        _attach_result(exc, result)
        raise exc
    raise StrategyError(
        f"{name}.{hook} raised {type(exc).__name__}: {exc} (engine time {now_ns} ns, "
        f"after {events} engine events)",
        result=result, hook=hook, now_ns=now_ns, events=events) from exc


def _attach_result(exc: BaseException, result: "BacktestResult") -> None:
    try:
        exc.result = result  # type: ignore[attr-defined]
    except AttributeError:  # pragma: no cover
        pass


def _max_param_age_ms(config: "BacktestConfig", spec: "_hot_decl.HotSpec",
                      override: Optional[int]) -> int:
    from ._slow import decl as slow_decl

    if override is not None:
        if override < 0:
            raise ValueError("max_param_age_ms must be >= 0 (0 disables)")
        return int(override)
    if config.max_param_age_ms > 0:
        return int(config.max_param_age_ms)
    periods = spec.periods_ns()
    return slow_decl.default_max_param_age_ms(periods) if periods else 0


def _run_hot(config: "BacktestConfig", data: Any, instance: Strategy, name: str,
             spec: "_hot_decl.HotSpec", cache: bool, slow_delay_ms: float,
             max_param_age_ms: Optional[int], fills_capacity: Optional[int],
             recent_rows: int, jit: bool) -> "BacktestResult":
    from ._hot import compiler  # imports numba

    config, param_values, metadata, slow, runner = _hot_prepare(
        config, instance, spec, slow_delay_ms, max_param_age_ms, fills_capacity, recent_rows)
    try:
        result, error, _calls = compiler.run(config, data, instance, name, spec, cache,
                                             param_values, metadata, slow, jit)
    except Exception as e:
        _raise_on_start(name, [runner], e)
        raise
    return _hot_finish(name, result, error, slow, runner, slow_delay_ms)


def _run_hot_points(points: List[Tuple["BacktestConfig", Dict[str, Any]]], data: Any, cls: type,
                    threads: int, summary_only: bool,
                    labels: List[Mapping[str, Any]]) -> List["BacktestResult"]:
    """A fresh instance of a hot strategy class per point, (config, params), every point in one
    pass over the data (bt::run_multiverse), each with the result run_backtest gives it. labels:
    the points as the caller wrote them, for the errors."""
    from ._hot import compiler  # imports numba

    spec = cls._fastmm_hot
    name = cls.strategy_name()
    instances: List[Strategy] = []
    configs: List["BacktestConfig"] = []
    values: List[Dict[str, str]] = []
    slows: List[Optional[Dict[str, Any]]] = []
    runners: List[Any] = []
    for config, params in points:
        instance = cls()
        merged: Dict[str, Any] = dict(config.params)
        merged.update(params)
        try:
            instance.configure(merged)
        except ValueError as e:
            raise ValueError(f"{name}: {e}") from None
        instance._fastmm_used = True
        prepared, param_values, _meta, slow, runner = _hot_prepare(
            config, instance, spec, 0, None, None, 4096)
        instances.append(instance)
        configs.append(prepared)
        values.append(param_values)
        slows.append(slow)
        runners.append(runner)
    try:
        outs = compiler.run_many(configs, data, instances, name, spec, True, values, "", slows,
                                 threads, summary_only)
    except Exception as e:
        _raise_on_start(name, runners, e)
        raise
    return [_hot_finish(name, result, error, slow, runner, 0, label)
            for (result, error, _calls), slow, runner, label in zip(outs, slows, runners, labels)]


def _hot_prepare(config: "BacktestConfig", instance: Strategy, spec: "_hot_decl.HotSpec",
                 slow_delay_ms: float, max_param_age_ms: Optional[int],
                 fills_capacity: Optional[int], recent_rows: int) -> Tuple[Any, ...]:
    """(config, parameter values, journal metadata, slow tier settings or None, slow runner or
    None) of one run of a hot strategy instance."""
    age = _max_param_age_ms(config, spec, max_param_age_ms)
    if age != config.max_param_age_ms:
        config = config.copy()
        config.max_param_age_ms = age
    param_values = instance.param_values()
    metadata = ""
    if config.journal_out:
        from ._slow import replay as slow_replay

        metadata = slow_replay.journal_meta(type(instance), param_values, age)

    slow: Optional[Dict[str, Any]] = None
    runner = None
    if spec.has_slow:
        from ._slow import runner as slow_runner

        if not (isinstance(slow_delay_ms, (int, float)) and math.isfinite(slow_delay_ms)
                and slow_delay_ms >= 0):
            raise ValueError(f"slow_delay_ms must be a finite number >= 0, got {slow_delay_ms!r}")
        if fills_capacity is not None and fills_capacity < 1:
            raise ValueError(f"fills_capacity must be >= 1, got {fills_capacity!r}")
        if recent_rows < 1:
            raise ValueError(f"recent_rows must be >= 1, got {recent_rows!r}")
        runner = slow_runner.SlowRunner(instance, spec)
        periods = spec.periods_ns()
        timeouts = [timeout for _, _, _, timeout in runner.methods]
        gap = max([min(periods), *timeouts]) if periods else slow_runner.IDLE_WAKE_NS
        slow = {"runner": runner, "delay_ns": int(round(slow_delay_ms * 1_000_000)),
                "fills_capacity": int(fills_capacity or 0), "longest_gap_ns": int(gap),
                "recent_rows": int(recent_rows),
                "snapshot_interval_ns": slow_runner.SNAPSHOT_INTERVAL_NS}
    return config, param_values, metadata, slow, runner


def _raise_on_start(name: str, runners: List[Any], e: Exception) -> None:
    """StrategyError from `e` when a slow on_start raised it."""
    for runner in runners:
        if runner is not None and runner.failed_method == "on_start":
            raise StrategyError(f"{name}.on_start raised {type(e).__name__}: {e}",
                                hook="on_start", slow_failure="exception") from e


def _hot_finish(name: str, result: "BacktestResult", error: Optional[Dict[str, Any]],
                slow: Optional[Dict[str, Any]], runner: Any,
                slow_delay_ms: float,
                point: Optional[Mapping[str, Any]] = None) -> "BacktestResult":
    """The result of a hot strategy's run, or StrategyError when a hook or the slow tier failed."""
    if runner is not None:
        result._set_slow_methods(runner.timing_rows())
    if error is not None:
        exc = error.get("exception")
        if exc is not None and not isinstance(exc, Exception):  # KeyboardInterrupt, bdb.BdbQuit
            _attach_result(exc, result)
            raise exc
        if exc is None and error["status"] == 1:
            error["what"] += " (run_backtest(..., jit=False) shows it)"
        raise StrategyError(
            f"{name}.{error['hook']} {error['what']} on {error['symbol']} (engine time "
            f"{error['now_ns']} ns, after {error['events']} engine events); kill switch tripped: "
            f"{error['kill_reason']}",
            result=result, hook=error["hook"], now_ns=error["now_ns"], events=error["events"],
            status=error["status"], fail_code=error["fail_code"],
            kill_reason=error["kill_reason"], symbol=error["symbol"], point=point) from exc
    if slow is None or runner is None:
        return result

    events = slow["events"]
    exc = slow["error"]
    if exc is not None:
        method = runner.failed_method or "a slow method"
        if not isinstance(exc, Exception):  # KeyboardInterrupt, SystemExit
            _attach_result(exc, result)
            raise exc
        raise StrategyError(
            f"{name}.{method} raised {type(exc).__name__}: {exc} (engine time {runner.now_ns} ns, "
            f"after {events} engine events); the slow tier stopped the run",
            result=result, hook=method, now_ns=runner.now_ns, events=events,
            slow_failure="exception", point=point) from exc
    if slow["failure"] != 0:
        from ._slow import abi as slow_abi

        what = slow_abi.FAILURE_NAMES.get(slow["failure"], str(slow["failure"]))
        detail = ""
        if slow["failure"] == slow_abi.FAILURE_FILLS_OVERFLOW:
            detail = (f": the fills ring ({runner.channel.fills_capacity} fills) was full; pass a "
                      "larger fills_capacity")
        raise StrategyError(
            f"{name}: the slow tier failed ({what}){detail}; the run stopped after {events} engine "
            "events", result=result, events=events, slow_failure=what, point=point)
    try:
        runner.stop(result.end_ts)
    except Exception as e:
        raise StrategyError(f"{name}.on_stop raised {type(e).__name__}: {e}", result=result,
                            hook="on_stop", slow_failure="exception") from e
    _warn_slow_delay(name, result, slow_delay_ms)
    return result


def _warn_slow_delay(name: str, result: "BacktestResult", slow_delay_ms: float) -> None:
    """A warning per @fastmm.every method whose median wall time is at least 1 ms and above
    slow_delay_ms: live, its publishes would take effect that much later than in the backtest."""
    for method, t in result.slow_methods.items():
        p50 = t["p50_ms"]
        if t["calls"] > 0 and p50 >= 1.0 and slow_delay_ms < p50:
            warnings.warn(
                f"fastmm: {name}.{method} takes {p50:.1f} ms of wall time (p50) but "
                f"slow_delay_ms={slow_delay_ms:g}, so its publishes take effect sooner than a live "
                f"session allows; pass slow_delay_ms={math.ceil(p50)} or more",
                RuntimeWarning, stacklevel=3)
