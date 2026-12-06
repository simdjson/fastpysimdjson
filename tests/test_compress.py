# Compressed output: compress(), and compress= on dumpb_many and dumpb_arrow.
import gzip
import json

import pytest

import fastsimdjson

try:
    from compression import zstd  # Python 3.14
except ImportError:
    zstd = None

needs_zstd = pytest.mark.skipif(zstd is None, reason="compression.zstd (Python 3.14)")

RECORDS = [{"i": i, "s": "é" * (i % 41), "t": [i, None, i / 3]} for i in range(40000)]
NDJSON = fastsimdjson.dumpb_many(RECORDS)  # about 2 MB


def zstd_frames(data):
    """The frames of zstd data, as separate bytes objects."""
    frames = []
    while data:
        n = zstd.get_frame_size(data)
        frames.append(data[:n])
        data = data[n:]
    return frames


@pytest.mark.parametrize("fmt", ["zstd", "gzip"])
@pytest.mark.parametrize("threads", [None, 1, 4])
def test_round_trip(fmt, threads):
    kw = {} if threads is None else {"threads": threads}
    c = fastsimdjson.compress(NDJSON, fmt, **kw)
    assert len(c) < len(NDJSON) // 4
    assert fastsimdjson.decompress(c) == NDJSON
    assert fastsimdjson.decompress(c, threads=4) == NDJSON
    if fmt == "gzip":
        assert gzip.decompress(c) == NDJSON
    elif zstd is not None:
        assert zstd.decompress(c) == NDJSON
    assert list(fastsimdjson.loads_many(c)) == RECORDS
    assert fastsimdjson.loads_many(c, threads=4) == RECORDS
    # The frames are independent: the output does not depend on the threads.
    assert c == fastsimdjson.compress(NDJSON, fmt)


@pytest.mark.parametrize("fmt", ["zstd", "gzip"])
def test_inputs(fmt):
    for data in (NDJSON, bytearray(NDJSON), memoryview(NDJSON), NDJSON.decode()):
        assert fastsimdjson.decompress(fastsimdjson.compress(data, fmt)) == NDJSON
    for small in (b"", b"x", b"\n", "é", b"[1, 2]"):
        raw = small.encode() if isinstance(small, str) else small
        c = fastsimdjson.compress(small, format=fmt)
        assert c  # a valid file, even when empty
        assert fastsimdjson.decompress(c) == raw
        assert (gzip.decompress(c) if fmt == "gzip" else zstd.decompress(c) if zstd else raw) == raw


@pytest.mark.parametrize("fmt", ["zstd", "gzip"])
def test_mutable_input_changed_meanwhile(fmt):
    # compress releases the GIL: a bytearray (or a writable memoryview of
    # one) that another thread rewrites is compressed from a copy, so the
    # output is one whole version of it.
    import sys
    import threading

    if not getattr(sys, "_is_gil_enabled", lambda: True)():
        pytest.skip("a copy taken while another thread writes is a race without the GIL")
    versions = [NDJSON, NDJSON.replace(b'"i"', b'"j"')]
    buf = bytearray(versions[0])
    stop = threading.Event()

    def flip():
        k = 0
        while not stop.is_set():
            k ^= 1
            buf[:] = versions[k]  # same size: whole, under the GIL

    t = threading.Thread(target=flip)
    t.start()
    try:
        for data in (buf, memoryview(buf)):
            for _ in range(5):
                out = fastsimdjson.compress(data, fmt, threads=4)
                assert fastsimdjson.decompress(out) in versions
    finally:
        stop.set()
        t.join()
    assert fastsimdjson.compress(memoryview(NDJSON).toreadonly(), fmt) == fastsimdjson.compress(
        NDJSON, fmt
    )


@needs_zstd
def test_frames_of_whole_lines():
    c = fastsimdjson.compress(NDJSON, threads=4)
    frames = zstd_frames(c)
    assert len(frames) == pytest.approx(len(NDJSON) / (256 << 10), abs=1)
    pieces = [zstd.decompress(f) for f in frames]
    assert b"".join(pieces) == NDJSON
    for f, p in zip(frames, pieces):
        assert zstd.get_frame_info(f).decompressed_size == len(p)  # recorded
        assert p.endswith(b"\n")
        assert (256 << 10) <= len(p) < (256 << 10) + 200 or p is pieces[-1]
    # frame_size: smaller frames.
    small = fastsimdjson.compress(NDJSON, frame_size=10000)
    assert len(zstd_frames(small)) == pytest.approx(len(NDJSON) / 10000, rel=0.05)
    assert all(zstd.decompress(f).endswith(b"\n") for f in zstd_frames(small))


@needs_zstd
def test_frame_cuts():
    # No line feed within twice the frame size: the frame is cut at its size.
    data = b"a" * 10000 + b"\n" + b"b" * 50
    sizes = [len(zstd.decompress(f)) for f in zstd_frames(fastsimdjson.compress(data, frame_size=1000))]
    assert sum(sizes) == len(data) and sizes[:9] == [1000] * 9
    # A line feed within twice the frame size: the frame ends after it.
    data = (b"x" * 1500 + b"\n") * 4
    sizes = [len(zstd.decompress(f)) for f in zstd_frames(fastsimdjson.compress(data, frame_size=1000))]
    assert sizes == [1501] * 4
    data = (b"x" * 999 + b"\n") * 4
    sizes = [len(zstd.decompress(f)) for f in zstd_frames(fastsimdjson.compress(data, frame_size=1000))]
    assert sizes == [1000] * 4
    assert [zstd.decompress(f) for f in zstd_frames(fastsimdjson.compress(b"", frame_size=1))] == [b""]


def test_levels():
    sizes = {}
    for level in (-5, 1, 3, 19):
        c = fastsimdjson.compress(NDJSON, level=level)
        assert fastsimdjson.decompress(c) == NDJSON
        sizes[level] = len(c)
    assert sizes[19] < sizes[1] < sizes[-5]
    for level in (0, 1, 6, 12):
        c = fastsimdjson.compress(NDJSON, "gzip", level=level)
        assert gzip.decompress(c) == NDJSON
        sizes[level] = len(c)
    assert sizes[12] < sizes[1] and sizes[0] > len(NDJSON)  # level 0 stores


def test_errors():
    for fmt in ("lz4", "ZSTD", 1, None):
        with pytest.raises((ValueError, TypeError)):
            fastsimdjson.compress(b"x", fmt)
    for fmt, level in (("zstd", 23), ("zstd", -(2**17) - 1), ("gzip", 13), ("gzip", -1),
                       ("zstd", 2**70)):
        with pytest.raises(ValueError):
            fastsimdjson.compress(b"x", fmt, level=level)
    for level in ("3", 3.0, True):
        with pytest.raises(TypeError):
            fastsimdjson.compress(b"x", level=level)
    for fs in (0, -1):
        with pytest.raises(ValueError):
            fastsimdjson.compress(b"x", frame_size=fs)
    with pytest.raises(TypeError):
        fastsimdjson.compress(12)
    with pytest.raises(TypeError):
        fastsimdjson.compress(b"x", "zstd", 3)  # level is keyword-only
    with pytest.raises(ValueError):
        fastsimdjson.compress(b"x", threads=-1)
    with pytest.raises(TypeError):
        fastsimdjson.dumpb_many([1], level=3)
    with pytest.raises(TypeError):
        fastsimdjson.dumpb_many([1], frame_size=3)
    with pytest.raises(ValueError):
        fastsimdjson.dumpb_many([1], compress="lz4")


@pytest.mark.parametrize("fmt", ["zstd", "gzip"])
@pytest.mark.parametrize("threads", [None, 4])
def test_dumpb_many(fmt, threads):
    kw = {} if threads is None else {"threads": threads}
    c = fastsimdjson.dumpb_many(RECORDS, compress=fmt, **kw)
    assert c == fastsimdjson.compress(NDJSON, fmt)
    assert fastsimdjson.decompress(c) == NDJSON
    assert fastsimdjson.dumpb_many(RECORDS, compress=None, **kw) == NDJSON
    small = fastsimdjson.dumpb_many(RECORDS, compress=fmt, level=1, frame_size=50000, **kw)
    assert fastsimdjson.decompress(small) == NDJSON
    assert fastsimdjson.dumpb_many([], compress=fmt) == fastsimdjson.compress(b"", fmt)


def test_dumpb_many_streams_round_trip():
    c = fastsimdjson.dumpb_many(RECORDS, compress="zstd", threads=4)
    assert len(fastsimdjson.loads_many(c, fields="/i", threads=4)) == len(RECORDS)
    assert fastsimdjson.map_many(lambda r: r["i"], c, threads=4) == list(range(len(RECORDS)))


def test_dumpb_arrow():
    table = fastsimdjson.loads_arrow(NDJSON[: 200000 * 1].rsplit(b"\n", 1)[0] + b"\n")
    plain = fastsimdjson.dumpb_arrow(table)
    for fmt in ("zstd", "gzip"):
        table = fastsimdjson.loads_arrow(plain)
        c = fastsimdjson.dumpb_arrow(table, compress=fmt, threads=2)
        assert fastsimdjson.decompress(c) == plain
        assert json.loads(fastsimdjson.decompress(c).split(b"\n", 1)[0]) == json.loads(
            plain.split(b"\n", 1)[0]
        )
