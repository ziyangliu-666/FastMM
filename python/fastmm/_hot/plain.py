"""Hot hooks as plain Python (``run_backtest(..., jit=False)``): print(), pdb and the exception a
hook raises, for the price of an interpreted call per event.

The engine calls each hook through the pointer it would call the compiled one through, here a ctypes
callback that takes the GIL. ``self``, ``ctx`` and ``book`` are views of the same C structs, with the
fields and methods Numba gives the records, so a hook sends the same orders either way.
"""

from __future__ import annotations

import ctypes
import operator
import types as pytypes
from typing import Any, Dict, List, Optional

import numpy as np
from numba.core.dispatcher import Dispatcher

from . import abi, compiler
from .decl import HotSpec
from .views import HotBook, HotContext

_CTYPES = {"?": ctypes.c_bool, "u1": ctypes.c_uint8, "i4": ctypes.c_int32, "i8": ctypes.c_int64,
           "f8": ctypes.c_double}
_HOOK = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p)


class _Levels(np.ndarray):
    """An array field: a numpy view whose elements are Python numbers, so that a division by zero
    raises as it does in the compiled hook."""

    def __getitem__(self, i: Any) -> Any:
        v = super().__getitem__(i)
        return v.item() if isinstance(v, np.generic) else v


class _Record(ctypes.Structure):
    """A struct of the engine's. Array fields are numpy views; a name that is no field is an
    AttributeError, on a write too."""

    @classmethod
    def at(cls, address: int) -> Any:
        rec = cls.from_address(address)
        for name, code in cls._arrays_.items():  # type: ignore[attr-defined]
            rec.__dict__[name] = np.frombuffer(getattr(rec, "_" + name), code).view(_Levels)
        return rec

    def __getattr__(self, name: str) -> Any:
        raise AttributeError(f"{self._role_} has no '{name}'")

    def __setattr__(self, name: str, value: Any) -> None:
        code = self._scalars_.get(name)  # type: ignore[attr-defined]
        if code is None:
            raise AttributeError(f"{self._role_} has no '{name}'")
        if code == "f8":
            value = float(value)
        elif code != "?":
            if isinstance(value, (float, np.floating)):
                raise TypeError(f"{self._role_}.{name} is an int field; writing the float {value!r} "
                                "would drop its fraction")
            value = operator.index(value)
        super().__setattr__(name, value)


def _record_class(role: str, bases: Any, dtype: np.dtype) -> Any:
    fields, scalars, arrays = [], {}, {}
    for name in dtype.names or ():
        dt = dtype.fields[name][0]  # type: ignore[index]
        if dt.subdtype is None:
            code = "?" if dt.kind == "b" else dt.str[1:]
            fields.append((name, _CTYPES[code]))
            scalars[name] = code
        else:
            item, (n,) = dt.subdtype
            fields.append(("_" + name, _CTYPES[item.str[1:]] * n))
            arrays[name] = item.str[1:]
    cls = type(role, bases, {"_fields_": fields, "_scalars_": scalars, "_arrays_": arrays,
                             "_role_": role})
    assert ctypes.sizeof(cls) == dtype.itemsize  # C's alignment is numpy's
    return cls


_CTX = _record_class("ctx", (HotContext, _Record), abi.CTX_DTYPE)
_BOOK = _record_class("book", (HotBook, _Record), abi.BOOK_DTYPE)


class _Module:
    """A module global of a hook, its numba.njit functions as plain ones."""

    def __init__(self, module: Any, memo: Dict[int, Any]) -> None:
        self._module, self._memo = module, memo

    def __getattr__(self, name: str) -> Any:
        return _plain(getattr(self._module, name), self._memo)


def _plain(value: Any, memo: Dict[int, Any]) -> Any:
    """`value` with every numba.njit function it reaches replaced by its Python function: a compiled
    helper takes Numba records, not these."""
    if isinstance(value, pytypes.ModuleType):
        root = value.__name__.partition(".")[0]
        return value if root in ("numpy", "math", "numba", "fastmm") else _Module(value, memo)
    if not isinstance(value, Dispatcher):
        return value
    return _plain_function(value.py_func, memo)


def _plain_function(fn: Any, memo: Dict[int, Any]) -> Any:
    if id(fn) in memo:
        return memo[id(fn)]
    scope: Dict[str, Any] = {}
    cells = tuple(pytypes.CellType() for _ in fn.__closure__ or ())
    out = pytypes.FunctionType(fn.__code__, scope, fn.__name__, fn.__defaults__, cells or None)
    out.__kwdefaults__ = fn.__kwdefaults__
    memo[id(fn)] = out  # before its globals: helpers may call each other
    scope.update((k, _plain(v, memo)) for k, v in fn.__globals__.items())
    for new, old in zip(cells, fn.__closure__ or ()):
        try:
            new.cell_contents = _plain(old.cell_contents, memo)
        except ValueError:  # an empty cell
            continue
    return out


class PlainHot:
    """The hooks of one run, uncompiled. `error` is the first exception a hook raised."""

    def __init__(self, spec: HotSpec) -> None:
        self.spec = spec
        self.error: Optional[BaseException] = None
        self.failed_hook = ""
        dtype, _ = spec.record_dtype()
        self._self_type = _record_class("self", (_Record,), dtype)
        self._views: Dict[Any, Any] = {}
        memo: Dict[int, Any] = {}
        self._callbacks = {name: _HOOK(self._entry(name, _plain_function(hook.fn, memo)))
                           for name, hook in {**spec.hooks, **spec.timers}.items()}

    def _view(self, cls: Any, address: int) -> Any:
        view = self._views.get((cls, address))
        if view is None:
            view = self._views[(cls, address)] = cls.at(address)
        return view

    def _entry(self, name: str, fn: Any) -> Any:
        def entry(self_p: int, ctx_p: int, book_p: int) -> int:
            try:
                ctx = self._view(_CTX, ctx_p)
                fn(self._view(self._self_type, self_p), ctx, self._view(_BOOK, book_p))
                return int(ctx.status)
            except BaseException as e:  # noqa: BLE001 - raised again once the run is over
                self.error, self.failed_hook = e, name
                return abi.EXCEPTION
        return entry

    def program(self, instance: Any) -> Dict[str, Any]:
        """The dict fastmm._core._run_hot_strategy takes."""
        addresses: Dict[str, int] = {
            name: ctypes.cast(cb, ctypes.c_void_p).value or 0
            for name, cb in self._callbacks.items()}
        out = compiler.program(self.spec, instance, addresses, book_depth=True)
        out["warm_up"] = False  # its scratch calls would print and raise
        return out


__all__: List[str] = ["PlainHot"]
