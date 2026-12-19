import numpy as np
import pytest

import fastmm

pd = pytest.importorskip("pandas")


def test_to_pandas_round_trip(example_config):
    cfg = example_config.copy()
    cfg.duration_s = 10
    r = fastmm.run_backtest(cfg, data="synthetic")
    frames = r.to_pandas()
    assert set(frames) == {"fills", "equity", "orders", "markouts"}
    fills, equity, orders = frames["fills"], frames["equity"], frames["orders"]

    assert len(fills) == len(r.fills["ts"]) > 0
    assert fills.index.dtype == "datetime64[ns]"
    assert fills.index.asi8.tolist() == r.fills["ts"].tolist()
    np.testing.assert_array_equal(
        np.round(fills["price"].to_numpy() * 1e8).astype(np.int64), r.fills["price"]
    )
    np.testing.assert_array_equal(
        np.round(fills["qty"].to_numpy() * 1e8).astype(np.int64), r.fills["qty"]
    )
    assert set(fills["side"].astype(str)) <= {"buy", "sell"}

    assert len(equity) == len(r.equity["ts"])
    assert equity["equity"].iloc[-1] == pytest.approx(r.stats()["net_pnl"], abs=1e-6)
    assert len(orders) == len(r.orders["ts"])
    assert set(orders["kind"].astype(str)) <= {"new", "cancel", "replace"}

    assert fastmm.to_pandas(r)["fills"].equals(fills)


def test_sweep_frame(example_config):
    cfg = example_config.copy()
    cfg.duration_s = 5
    points = fastmm.sweep(cfg, {"half_spread_bps": [0.01, 0.02]}, data="synthetic", threads=2)
    df = fastmm.sweep_frame(points)
    assert list(df["half_spread_bps"]) == [0.01, 0.02]
    assert {"net_pnl", "fills", "sharpe_bar", "kill_reason", "markout_bps_1s",
            "outbound_sha256"} <= set(df.columns)
    assert df["markout_bps_1s"].tolist() == [p[1].markouts()[0]["total"]["markout_bps"]
                                             for p in points]
    assert df["net_pnl"].tolist() == [p[1].stats()["net_pnl"] for p in points]


def test_a_fill_without_a_venue_mid_has_no_capture(example_config):
    """r.fills holds 0 where a side of the venue's book was empty; the frame holds NaN."""

    class OneSidedBook(fastmm.Strategy):
        def on_book(self, ctx, inst, book):
            if book.best_ask[1] > 0 and not ctx.position(inst).qty:
                ctx.send(inst, fastmm.BUY, book.best_ask[0], 0.001, ioc=True)

    ts = np.arange(4, dtype=np.int64) * 1_000_000 + 1_700_000_000_000_000_000
    data = {"ts": ts, "type": np.zeros(4, np.uint8), "inst": np.zeros(4, np.uint32),
            "side": np.ones(4, np.int8), "price": np.full(4, 60_000.0), "qty": np.ones(4)}
    cfg = example_config.copy()
    cfg.clear_params()
    cfg.fill_model = "l2_queue"
    r = fastmm.run_backtest(cfg, data=data, strategy=OneSidedBook)
    fills = r.to_pandas()["fills"]
    assert len(fills) == 1 and r.fills["mid"][0] == 0
    assert fills[["mid", "best_bid", "capture"]].isna().all(axis=None)
    assert fills["best_ask"].iloc[0] == 60_000.0


def test_horizon_columns_come_in_time_order(example_config):
    cfg = example_config.copy()
    cfg.duration_s = 5
    columns = fastmm.run_backtest(cfg, data="synthetic").to_pandas()["fills"].columns
    assert [c for c in columns if c.startswith("markout_")] == ["markout_1s", "markout_10s",
                                                                "markout_1m"]
