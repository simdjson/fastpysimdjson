# Sources: loads_many, map_many and count_many on binary files, paths and
# responses, mapped into memory or read in windows (decompressed as they
# come).
import gzip
import io
import json
import sys

import pytest

import fastsimdjson

try:
    from compression import zstd  # Python 3.14
except ImportError:
    zstd = None

RECORDS = [{"i": i, "s": "é" * (i % 29), "t": [i, None]} for i in range(30000)]
NDJSON = fastsimdjson.dumpb_many(RECORDS)  # about 1 MB
PRETTY = b"".join(json.dumps(r, indent=2).encode() + b"\n" for r in RECORDS[:3000])


@pytest.fixture(params=[1 << 30, 40000, 3000], ids=["one_window", "windows", "tiny_windows"])
def window(request, monkeypatch):
    monkeypatch.setattr(fastsimdjson, "_WINDOW", request.param)
    monkeypatch.setattr(fastsimdjson, "_READ", min(request.param, 1 << 20) // 3 + 1)
    # Small compressed reads: a frame larger than 4 reads (zstd_one_frame)
    # goes from the frames decompressed together to the streaming decoder.
    monkeypatch.setattr(fastsimdjson, "_ZREAD", min(request.param, 1 << 20) // 7 + 1)
    monkeypatch.setattr(fastsimdjson, "_ZSTREAM", min(request.param, 1 << 20) // 11 + 1)
    return request.param


class Reader(io.RawIOBase):
    """A binary file without fileno (as a socket or a pipe), with short reads."""

    def __init__(self, data, step=None):
        self.data = data
        self.pos = 0
        self.step = step
        self.read_bytes = 0

    def readable(self):
        return True

    def readinto(self, b):
        n = min(len(b), self.step or len(b), len(self.data) - self.pos)
        b[:n] = self.data[self.pos : self.pos + n]
        self.pos += n
        self.read_bytes += n
        return n


def sources(data):
    yield "BytesIO", lambda: io.BytesIO(data)
    yield "Reader", lambda: Reader(data, 777)
    yield "buffered", lambda: io.BufferedReader(Reader(data, 5000))


def all_forms(raw):
    yield "plain", raw
    yield "gzip", gzip.compress(raw)
    yield "gzip_members", gzip.compress(raw[: len(raw) // 2]) + gzip.compress(raw[len(raw) // 2 :])
    yield "zstd", fastsimdjson.compress(raw, frame_size=50000)
    if zstd is not None:
        yield "zstd_one_frame", zstd.compress(raw)
        c = zstd.ZstdCompressor()
        yield "zstd_unsized", c.compress(raw) + c.flush()


FORMS = list(all_forms(NDJSON))


@pytest.mark.parametrize("form,data", FORMS, ids=[f for f, _ in FORMS])
def test_forms(form, data, window):
    for name, make in sources(data):
        assert list(fastsimdjson.loads_many(make())) == RECORDS, name
    assert fastsimdjson.loads_many(io.BytesIO(data), threads=4) == RECORDS
    assert fastsimdjson.map_many(lambda r: r["i"], io.BytesIO(data), threads=4) == list(
        range(len(RECORDS))
    )
    assert fastsimdjson.count_many(io.BytesIO(data)) == len(RECORDS)
    assert fastsimdjson.count_many(Reader(data, 1000), where={"/i": ("<", 77)}, threads=2) == 77


@pytest.mark.parametrize("threads", [None, 4])
def test_documents_over_lines(window, threads):
    kw = {} if threads is None else {"threads": threads}
    got = fastsimdjson.loads_many(io.BytesIO(PRETTY), **kw)
    assert list(got) == RECORDS[:3000]
    big = b'{"big": "' + b"x" * 100000 + b'"}\n' + NDJSON[:5000].rsplit(b"\n", 1)[0] + b"\n"
    expected = [json.loads(line) for line in big.splitlines()]
    assert list(fastsimdjson.loads_many(io.BytesIO(big), **kw)) == expected
    assert fastsimdjson.count_many(io.BytesIO(gzip.compress(PRETTY)), **kw) == 3000


def test_edges(window):
    cases = [
        b"",
        b"\n\n  \n",
        b"1",
        b"1 2 3",
        b"[1]\n[2]",  # no line feed at the end
        b"\xef\xbb\xbf" + NDJSON,  # byte order mark
        NDJSON + b"   \n\n",
        b'"a\\"b"\n"c\\\\"\n{"k": "}{]["}\n[1, [2, {"x": "]"}]]',
        b"123456789012345678901234567890\n1e999999\n",  # json decides
    ]
    for raw in cases:
        expected = list(fastsimdjson.loads_many(raw))
        for _, data in all_forms(raw):
            assert list(fastsimdjson.loads_many(io.BytesIO(data))) == expected, raw[:40]
            assert fastsimdjson.count_many(Reader(data, 3)) == len(expected), raw[:40]


def test_options(window):
    src = lambda: io.BytesIO(fastsimdjson.compress(NDJSON, frame_size=30000))  # noqa: E731
    assert list(fastsimdjson.loads_many(src(), fields="/i")) == list(range(len(RECORDS)))
    assert fastsimdjson.loads_many(src(), threads=2, fields=["/i", "/t/1"]) == [
        (i, None) for i in range(len(RECORDS))
    ]
    got = fastsimdjson.map_many(lambda i: i if i % 2 else None, src(), fields="/i", drop_none=True)
    assert got == list(range(1, len(RECORDS), 2))
    assert list(fastsimdjson.loads_many(src(), where={"/i": ("in", [5, 29999])})) == [
        RECORDS[5],
        RECORDS[29999],
    ]
    from dataclasses import dataclass

    @dataclass
    class R:
        i: int
        s: str
        t: list[int | None]

    assert list(fastsimdjson.loads_many(src(), type=R))[7] == R(**RECORDS[7])
    assert list(fastsimdjson.loads_many(io.BytesIO(NDJSON), format="lines")) == RECORDS


def test_files_and_paths(tmp_path, window):
    path = tmp_path / "data.ndjson"
    path.write_bytes(NDJSON)
    zpath = tmp_path / "data.ndjson.zst"
    zpath.write_bytes(fastsimdjson.compress(NDJSON))
    gpath = tmp_path / "data.ndjson.gz"
    gpath.write_bytes(gzip.compress(NDJSON))
    empty = tmp_path / "empty"
    empty.write_bytes(b"")
    for p in (path, zpath, gpath):
        assert list(fastsimdjson.loads_many(p)) == RECORDS
        assert fastsimdjson.count_many(p, threads=4) == len(RECORDS)
        assert fastsimdjson.map_many(len, p, threads=3) == [3] * len(RECORDS)
        with open(p, "rb") as f:
            assert fastsimdjson.loads_many(f, threads=2) == RECORDS
        with open(p, "rb", buffering=0) as f:
            assert fastsimdjson.count_many(f) == len(RECORDS)
    assert list(fastsimdjson.loads_many(empty)) == []
    assert fastsimdjson.count_many(empty) == 0
    # A file read from where it is.
    with open(path, "rb") as f:
        first = f.readline()
        assert fastsimdjson.count_many(f) == len(RECORDS) - 1
        assert json.loads(first) == RECORDS[0]
    # The iterator keeps the mapped file after the file is closed.
    with open(path, "rb") as f:
        it = fastsimdjson.loads_many(f)
    assert next(iter(it)) == RECORDS[0]
    assert sum(1 for _ in it) == len(RECORDS) - 1


def test_errors(window):
    # Broken in its structure (a missing colon): count_many, which skips the
    # values that no pointer reaches, sees it too.
    cut = NDJSON.index(b"\n", 2000) + 1
    bad = NDJSON[:cut] + b'{"i" 1}\n' + NDJSON[cut:]
    for _, data in all_forms(bad):
        with pytest.raises(fastsimdjson.JSONDecodeError):
            list(fastsimdjson.loads_many(io.BytesIO(data)))
        with pytest.raises(fastsimdjson.JSONDecodeError):
            fastsimdjson.count_many(io.BytesIO(data), threads=2)
    for truncated in (b'{"a": 1}\n{"a": ', b'{"a": 1}\n"abc', b'[1, 2'):
        with pytest.raises(fastsimdjson.JSONDecodeError):
            fastsimdjson.count_many(io.BytesIO(truncated))
    with pytest.raises(ValueError, match="truncated zstd"):
        fastsimdjson.count_many(io.BytesIO(fastsimdjson.compress(NDJSON)[:-10]))
    with pytest.raises(ValueError, match="truncated gzip"):
        fastsimdjson.count_many(io.BytesIO(gzip.compress(NDJSON)[:-10]))
    with pytest.raises(ValueError, match="zstd data"):
        fastsimdjson.count_many(io.BytesIO(b"\x28\xb5\x2f\xfd" + b"\x00" * 100))
    for threads in (None, 4):
        kw = {} if threads is None else {"threads": threads}
        with pytest.raises(ValueError, match="zstd data"):
            fastsimdjson.count_many(io.BytesIO(fastsimdjson.compress(NDJSON)[:-10]), **kw)
        frames = fastsimdjson.compress(NDJSON, frame_size=20000)
        with pytest.raises(ValueError, match="zstd data"):
            fastsimdjson.count_many(io.BytesIO(frames[:5000] + b"\xff" * 64 + frames[5000:]), **kw)
    with pytest.raises(ValueError):
        fastsimdjson.count_many(io.BytesIO(gzip.compress(NDJSON) + b"garbage!"))
    with pytest.raises(TypeError):
        fastsimdjson.count_many(io.StringIO("{}"))
    for obj in (12, None, [b"{}"], object()):
        with pytest.raises(TypeError):
            fastsimdjson.count_many(obj)
    with pytest.raises(ValueError):
        fastsimdjson.loads_many(io.BytesIO(b"[1]"), format="array")

    def boom(r):
        if r["i"] == 20000:
            raise KeyError("boom")
        return r

    with pytest.raises(KeyError):
        fastsimdjson.map_many(boom, io.BytesIO(NDJSON), threads=2)


def test_invalid_document_stops_early(monkeypatch):
    # An invalid document that closes is an error at once: the rest of the
    # input is not read (it would be, if it were carried over).
    monkeypatch.setattr(fastsimdjson, "_WINDOW", 10000)
    monkeypatch.setattr(fastsimdjson, "_READ", 4000)
    reader = Reader(b'{"a": 1}\n{"a" 1}\n' + NDJSON)
    with pytest.raises(fastsimdjson.JSONDecodeError):
        fastsimdjson.count_many(reader)
    assert reader.read_bytes < 30000


@pytest.mark.skipif(sys.platform == "emscripten", reason="no mmap")
def test_mapped_in_place(tmp_path):
    # An uncompressed file is not copied: a 64 MB file is read without the
    # memory of a copy.
    import tracemalloc

    path = tmp_path / "big.ndjson"
    data = NDJSON * 64
    path.write_bytes(data)
    tracemalloc.start()
    assert fastsimdjson.count_many(path, threads=4) == len(RECORDS) * 64
    peak = tracemalloc.get_traced_memory()[1]
    tracemalloc.stop()
    assert peak < len(data) // 8
