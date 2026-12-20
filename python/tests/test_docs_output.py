"""The Python outputs the docs quote are the ones this version prints."""

import re
import subprocess
import sys
from pathlib import Path

import pytest

import fastmm
from fastmm._scaffold import write_project

ROOT = Path(__file__).resolve().parents[2]
pytestmark = pytest.mark.skipif(not (ROOT / "docs").is_dir(), reason="no docs beside the tests")


def quoted(page, first):
    """The lines of the page's text block that starts with `first`, without `...` lines."""
    for block in re.findall(r"^```text\n(.*?)^```", (ROOT / page).read_text(), re.M | re.S):
        if block.startswith(first):
            return [ln for ln in block.splitlines() if ln.strip() not in ("", "...")]
    raise AssertionError(f"{page}: no text block starting with {first!r}")


def assert_printed(page, lines, out):
    # In order, lines may be skipped; the wall time is the run's own.
    def norm(line):
        return re.sub(r"wall=\S+", "wall=", line.rstrip())

    printed = iter(map(norm, out.splitlines()))
    for line in lines:
        assert norm(line) in printed, f"{page} quotes a line the run does not print: {line}"


def test_the_quick_start_backtest(tmp_path):
    pytest.importorskip("numba")
    write_project(tmp_path / "my-mm")
    out = subprocess.run([sys.executable, "backtest.py"], cwd=tmp_path / "my-mm",
                         capture_output=True, text=True, check=True).stdout
    out = out.replace(f"{tmp_path / 'my-mm'}/", "")
    for page in ("README.md", "docs/README.md", "docs/getting-started/quickstart.md"):
        assert_printed(page, quoted(page, "backtest py:MyMm"), out)


def test_the_walk_forward_table():
    cfg = fastmm.BacktestConfig.from_toml(ROOT / "configs/backtest-example.toml")
    cfg.duration_s = 240
    cfg.maker_fee_bps = 0.0
    grid = {"half_spread_bps": [0.005, 0.01, 0.02, 0.04], "skew_bps_per_unit": [0.0, 0.01]}
    rep = fastmm.walk_forward(cfg, grid, folds=4, data="synthetic", metric="net_pnl")
    assert_printed("docs/python.md", quoted("docs/python.md", "walk-forward:"), rep["table"])
