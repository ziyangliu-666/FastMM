"""fastmm.InputWriter and fastmm.OutputReader: a record written with the schema's fields is read
back with the same values, key and sequence; one writer per ring."""
import os

import pytest

import fastmm

SCHEMA = "fair:px, half:px, conf:u32, live:bool, n:i64"


@pytest.fixture
def path():
    p = f"/dev/shm/fastmm-pytest-{os.getpid()}.in.theo"
    yield p
    if os.path.exists(p):
        os.unlink(p)


def test_paths():
    assert fastmm.input_ring_path("mm", "theo") == "/dev/shm/fastmm-mm.in.theo"
    assert fastmm.output_ring_path("mm", "fair") == "/dev/shm/fastmm-mm.out.fair"


def test_a_record_comes_back_with_its_fields(path):
    w = fastmm.InputWriter.create(path, SCHEMA, ring_bytes=4096)
    r = fastmm.OutputReader(path, SCHEMA)
    assert r.read() is None
    assert w.write("binance:BTCUSDT", fair=64012.5, half=1.25, conf=3, live=True, n=-7, sent_ns=42)
    assert w.write("okx:ETHUSDT", fair=1.0)
    key, seq, sent_ns, fields = r.read()
    assert (key, seq, sent_ns) == ("binance:BTCUSDT", 1, 42)
    assert fields == {"fair": 64012.5, "half": 1.25, "conf": 3, "live": True, "n": -7}
    key, seq, _, fields = r.read()
    assert (key, seq) == ("okx:ETHUSDT", 2)
    assert fields["conf"] == 0  # a field not given is 0
    assert r.read() is None
    assert w.written == 2
    assert r.gaps == 0


def test_a_full_ring_drops_and_counts(path):
    w = fastmm.InputWriter.create(path, SCHEMA, ring_bytes=4096)
    sent = 0
    while w.write("k", conf=sent):
        sent += 1
    assert sent == 32  # 4096 bytes of 128-byte records
    assert w.dropped == 1


def test_one_writer_per_ring(path):
    w = fastmm.InputWriter.create(path, SCHEMA)
    with pytest.raises(ValueError, match="another writer"):
        fastmm.InputWriter(path, SCHEMA)
    with pytest.raises(ValueError, match="another writer"):
        fastmm.InputWriter.create(path, SCHEMA)
    del w


def test_errors(path):
    with pytest.raises(ValueError):
        fastmm.InputWriter(path, SCHEMA)  # no ring yet
    with pytest.raises(ValueError, match="schema"):
        fastmm.InputWriter.create(path, "fair:price")
    w = fastmm.InputWriter.create(path, SCHEMA)
    with pytest.raises(TypeError, match="no field 'price'"):
        w.write("k", price=1.0)
    with pytest.raises(ValueError, match="longer than"):
        w.write("x" * 41, fair=1.0)
    with pytest.raises(ValueError, match="fixed-point"):
        w.write("k", fair=float("nan"))
