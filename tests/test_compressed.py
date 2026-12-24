# Compressed input: gzip and zstd, recognized by their first bytes, in the
# functions that read JSON from a buffer (with compressed=True) or a file, and
# decompress().
import gzip
import io
import json
import mmap
import shutil
import subprocess
import sys
import tracemalloc

import pytest

import fastsimdjson

try:
    from compression import zstd  # Python 3.14
except ImportError:
    zstd = None

needs_zstd = pytest.mark.skipif(zstd is None, reason="compression.zstd (Python 3.14)")

DOC = {"a": [1, 2.5, "x", True, None], "b": {"c": "é"}}
RAW = json.dumps(DOC).encode()
# zstd frames, made with compression.zstd: RAW with its size in the frame
# header, and b"[1, 2, 3]\n" written as a stream (without its size).
ZSTD_RAW = bytes.fromhex(
    "28b52ffd2036b101007b2261223a205b312c20322e352c202278222c20747275652c206e756c6c5d"
    "2c202262223a207b2263223a20225c7530306539227d7d"
)
ZSTD_STREAM = bytes.fromhex("28b52ffd00585100005b312c20322c20335d0a")

NDJSON = b"".join(
    json.dumps({"i": i, "s": "x" * (i % 37), "t": [i, None]}).encode() + b"\n"
    for i in range(30000)
)
LINES = [json.loads(line) for line in NDJSON.splitlines()]


def zstd_frames(data, size, with_size=True):
    """data in zstd frames of about size bytes of whole lines."""
    out = []
    pos = 0
    while pos < len(data):
        end = data.find(b"\n", min(pos + size, len(data)) - 1)
        end = len(data) if end < 0 else end + 1
        if with_size:
            out.append(zstd.compress(data[pos:end]))
        else:
            c = zstd.ZstdCompressor()
            out.append(c.compress(data[pos:end]) + c.flush())
        pos = end
    return b"".join(out)


def compressed_docs():
    yield "gzip", gzip.compress(RAW)
    yield "zstd", ZSTD_RAW


@pytest.mark.parametrize("name,comp", list(compressed_docs()))
def test_one_document(name, comp):
    assert fastsimdjson.decompress(comp) == RAW
    for data in (comp, bytearray(comp), memoryview(comp)):
        assert fastsimdjson.loads(data, compressed=True) == DOC
        assert fastsimdjson.parse(data, compressed=True)["b"]["c"] == "é"
        assert fastsimdjson.minify(data, compressed=True) == fastsimdjson.minify(RAW)
        assert fastsimdjson.json_to_msgpack(data, compressed=True) == fastsimdjson.json_to_msgpack(RAW)


def test_zstd_stream_frame():
    # A frame without its decompressed size.
    assert fastsimdjson.decompress(ZSTD_STREAM) == b"[1, 2, 3]\n"
    assert fastsimdjson.loads(ZSTD_STREAM, compressed=True) == [1, 2, 3]
    assert fastsimdjson.decompress(ZSTD_STREAM * 3, threads=4) == b"[1, 2, 3]\n" * 3


def test_typed():
    from typing import TypedDict

    class B(TypedDict):
        c: str

    assert fastsimdjson.loads(gzip.compress(b'{"c": "z"}'), type=B, compressed=True) == {"c": "z"}


def test_files(tmp_path):
    p = tmp_path / "doc.json.gz"
    p.write_bytes(gzip.compress(RAW))
    assert fastsimdjson.load_file(p) == DOC
    assert fastsimdjson.parse_file(str(p))["a"][1] == 2.5
    with open(p, "rb") as f:
        assert fastsimdjson.load(f, compressed=True) == DOC
    nd = tmp_path / "lines.ndjson.gz"
    nd.write_bytes(gzip.compress(NDJSON))
    table = fastsimdjson.load_arrow_file(nd)
    assert table.num_rows == len(LINES)
    with open(nd, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        assert fastsimdjson.loads_arrow(m, compressed=True).num_rows == len(LINES)


READERS = [
    ("loads", fastsimdjson.loads),
    ("load", lambda data, **kw: fastsimdjson.load(io.BytesIO(data), **kw)),
    ("loads typed", lambda data, **kw: fastsimdjson.loads(data, type=dict, **kw)),
    ("parse", lambda data, **kw: fastsimdjson.parse(data, **kw).as_dict()),
    ("minify", fastsimdjson.minify),
    ("json_to_msgpack", fastsimdjson.json_to_msgpack),
    ("json_to_msgpack ndjson", lambda data, **kw: fastsimdjson.json_to_msgpack(data, ndjson=True, **kw)),
    ("loads_many", lambda data, **kw: list(fastsimdjson.loads_many(data, **kw))),
    ("loads_many threads", lambda data, **kw: fastsimdjson.loads_many(data, threads=2, **kw)),
    ("parse_many", lambda data, **kw: [d.as_dict() for d in fastsimdjson.parse_many(data, **kw)]),
    ("map_many", lambda data, **kw: fastsimdjson.map_many(str, data, **kw)),
    ("count_many", fastsimdjson.count_many),
    ("loads_arrow", lambda data, **kw: fastsimdjson.loads_arrow(data, **kw).num_rows),
]


def outcome(read, data, **kw):
    try:
        return repr(read(data, **kw))
    except ValueError as e:  # RAW mixes types in a list: an error for loads_arrow
        return e.args


@pytest.mark.parametrize("read", [r for _, r in READERS], ids=[n for n, _ in READERS])
def test_bytes_are_opt_in(read):
    # Untrusted input: a few bytes must not become gigabytes unasked.
    skippable = (0x184D2A53).to_bytes(4, "little") + bytes(4)
    for kind, comp in (("gzip", gzip.compress(RAW)), ("zstd", ZSTD_RAW), ("zstd", skippable + ZSTD_RAW)):
        for kw in ({}, {"compressed": False}):
            with pytest.raises(fastsimdjson.JSONDecodeError, match=f"{kind}: pass compressed=True"):
                read(comp, **kw)
        assert outcome(read, comp, compressed=True) == outcome(read, RAW)
    # With compressed=True, data that is not compressed is read as it is.
    assert outcome(read, RAW, compressed=True) == outcome(read, RAW)
    with pytest.raises(TypeError):
        read(RAW, compresed=True)


def test_compressed_argument():
    class Bad:
        def __bool__(self):
            raise ZeroDivisionError

    for read in (fastsimdjson.loads, fastsimdjson.parse, fastsimdjson.minify):
        with pytest.raises(ZeroDivisionError):
            read(RAW, compressed=Bad())
        with pytest.raises(TypeError):
            read()
        with pytest.raises(TypeError):
            read(RAW, True)
    # The functions that take a path always read compressed files.
    for read in (fastsimdjson.load_file, fastsimdjson.load_arrow_file, fastsimdjson.parse_file):
        with pytest.raises(TypeError):
            read("missing.json", compressed=True)


def test_str_is_never_decompressed():
    # The characters of a str are text: a str that starts like gzip is
    # invalid JSON, as before.
    with pytest.raises(fastsimdjson.JSONDecodeError):
        fastsimdjson.loads("\x1f\x8b", compressed=True)


def test_gzip_streams():
    comp = gzip.compress(NDJSON)
    assert fastsimdjson.decompress(comp) == NDJSON
    assert list(fastsimdjson.loads_many(comp, compressed=True)) == LINES
    assert list(fastsimdjson.loads_many(comp, format="lines", compressed=True)) == LINES
    assert fastsimdjson.loads_many(comp, threads=4, compressed=True) == LINES
    assert fastsimdjson.loads_many(comp, fields="/i", threads=2, compressed=True) == list(range(30000))
    assert fastsimdjson.map_many(lambda d: d["i"], comp, threads=2, compressed=True) == list(range(30000))
    assert [d.as_dict() for d in fastsimdjson.parse_many(comp, compressed=True)] == LINES
    assert fastsimdjson.loads_arrow(comp, threads=4, compressed=True).num_rows == len(LINES)
    assert fastsimdjson.json_to_msgpack(comp, ndjson=True, compressed=True) == fastsimdjson.json_to_msgpack(
        NDJSON, ndjson=True
    )


def test_gzip_members():
    # Concatenated members (gzip -d accepts them, pigz writes them), each
    # decompressed in turn, the size of the last one a poor guess for the
    # whole.
    parts = [NDJSON[:1000], NDJSON[1000:500000], NDJSON[500000:], b""]
    comp = b"".join(gzip.compress(p) for p in parts)
    assert fastsimdjson.decompress(comp) == NDJSON
    assert gzip.compress(b"") != b""
    assert fastsimdjson.decompress(gzip.compress(b"")) == b""


def test_gzip_poor_ratio():
    # Random-looking data that compresses poorly: the size guess is right.
    data = bytes((i * 7919) % 251 for i in range(100000))
    assert fastsimdjson.decompress(gzip.compress(data)) == data
    # A size field of 0 (as when the size is a multiple of 4 GiB).
    comp = bytearray(gzip.compress(NDJSON))
    comp[-4:] = b"\0\0\0\0"
    with pytest.raises(ValueError, match="gzip"):  # the stored size is checked
        fastsimdjson.decompress(bytes(comp))


@needs_zstd
@pytest.mark.parametrize("with_size", [True, False])
@pytest.mark.parametrize("size", [1, 300, 65536, 1 << 30])
def test_zstd_frames(with_size, size):
    comp = zstd_frames(NDJSON, size, with_size)
    for threads in (None, 1, 3, 16):
        kw = {} if threads is None else {"threads": threads}
        assert fastsimdjson.decompress(comp, **kw) == NDJSON
    assert fastsimdjson.loads_many(comp, threads=4, compressed=True) == LINES
    assert fastsimdjson.loads_arrow(comp, threads=4, compressed=True).num_rows == len(LINES)


@needs_zstd
def test_zstd_skippable_and_empty_frames():
    skippable = (0x184D2A53).to_bytes(4, "little") + (5).to_bytes(4, "little") + b"hello"
    comp = skippable + zstd.compress(b"[1,") + zstd.compress(b"") + skippable + zstd.compress(b"2]")
    for threads in (1, 4):
        assert fastsimdjson.decompress(comp, threads=threads) == b"[1,2]"
    assert fastsimdjson.loads(comp, compressed=True) == [1, 2]
    assert fastsimdjson.decompress(skippable) == b""


@needs_zstd
def test_zstd_large_parallel():
    # Enough output (several MiB) for several threads.
    big = NDJSON * 8
    comp = zstd_frames(big, 1 << 18)
    assert fastsimdjson.decompress(comp, threads=8) == big
    assert fastsimdjson.decompress(comp, threads=0) == big
    unsized = zstd_frames(big, 1 << 18, with_size=False)
    assert fastsimdjson.decompress(unsized, threads=8) == big


@pytest.mark.parametrize("name,comp", list(compressed_docs()))
def test_corrupted(name, comp):
    for bad in (comp[:-3], comp[:6], comp + b"garbage"):
        with pytest.raises(ValueError, match=name):
            fastsimdjson.decompress(bad)
        with pytest.raises(ValueError, match=name):
            fastsimdjson.loads(bad, compressed=True)
        with pytest.raises(ValueError, match=name):
            fastsimdjson.loads_many(bad, threads=2, compressed=True)
        with pytest.raises(ValueError, match=name):
            fastsimdjson.loads_arrow(bad, compressed=True)


def test_gzip_checksum():
    # gzip records a CRC-32 of its content (this small zstd frame has none).
    flipped = bytearray(gzip.compress(RAW))
    flipped[len(flipped) // 2] ^= 0xFF
    with pytest.raises(ValueError, match="gzip"):
        fastsimdjson.decompress(bytes(flipped))


def test_max_size():
    comp = gzip.compress(NDJSON)
    assert fastsimdjson.decompress(comp, max_size=len(NDJSON)) == NDJSON
    with pytest.raises(ValueError, match="max_size"):
        fastsimdjson.decompress(comp, max_size=len(NDJSON) - 1)
    with pytest.raises(ValueError, match="max_size"):
        fastsimdjson.decompress(ZSTD_RAW, max_size=10)
    with pytest.raises(ValueError, match="max_size"):
        fastsimdjson.decompress(ZSTD_STREAM, max_size=3)
    with pytest.raises(ValueError, match="max_size"):
        fastsimdjson.decompress(ZSTD_STREAM * 2, max_size=12, threads=2)
    with pytest.raises(ValueError):
        fastsimdjson.decompress(comp, max_size=-1)


def test_decompress_arguments():
    with pytest.raises(ValueError, match="neither gzip nor zstd"):
        fastsimdjson.decompress(RAW)
    with pytest.raises(ValueError, match="neither gzip nor zstd"):
        fastsimdjson.decompress(b"")
    with pytest.raises(TypeError):
        fastsimdjson.decompress("text")
    with pytest.raises(TypeError):
        fastsimdjson.decompress(gzip.compress(RAW), level=3)
    assert fastsimdjson.decompress(bytearray(gzip.compress(RAW))) == RAW
    assert fastsimdjson.decompress(memoryview(gzip.compress(RAW))) == RAW


# Single pass: loads_arrow and json_to_msgpack(ndjson=True) read zstd data in
# blocks of frames, each decompressed and read by one thread. The results
# (and errors) must be those of the uncompressed input.
def mixed_record(i, mode):
    if mode == "flat":
        return {"i": i, "s": "x" * (i % 7), "b": i % 2 == 0}
    if mode == "late":  # fields that appear late, ints then floats, nulls first
        r = {"i": i}
        if i > 4000:
            r["extra"] = {"k": i, "tags": ["a"] * (i % 3)}
        r["v"] = None if i < 3000 else (i if i < 6000 else i + 0.5)
        if i % 1000 == 999:
            r["rare"] = "r"
        return r
    return {"v": i if i < 7000 else "s"}  # "conflict": a type conflict late


def single_pass_cases():
    for mode in ("flat", "late", "conflict"):
        for frame in (1, 500, 20000, 1 << 30):
            for block in (64, 5000, 1 << 20):
                yield mode, frame, block


@needs_zstd
@pytest.mark.parametrize("threads", [1, 4])
@pytest.mark.parametrize("mode,frame,block", list(single_pass_cases()))
def test_single_pass(mode, frame, block, threads):
    nd = b"".join(json.dumps(mixed_record(i, mode)).encode() + b"\n" for i in range(8000))
    comp = zstd_frames(nd, frame)
    kw = {"block_size": block, "threads": threads}
    assert fastsimdjson.json_to_msgpack(comp, ndjson=True, **kw, compressed=True) == fastsimdjson.json_to_msgpack(
        nd, ndjson=True, **kw
    )
    pa = pytest.importorskip("pyarrow")

    def table(data):
        try:
            return pa.table(fastsimdjson.loads_arrow(data, compressed=True, **kw))
        except ValueError as e:
            return str(e)

    want, got = table(nd), table(comp)
    if isinstance(want, str):
        assert got == want  # the same error
    else:
        assert got.schema == want.schema
        assert got.to_pylist() == want.to_pylist()


@needs_zstd
def test_single_pass_schema():
    pa = pytest.importorskip("pyarrow")
    nd = b"".join(json.dumps(mixed_record(i, "late")).encode() + b"\n" for i in range(8000))
    comp = zstd_frames(nd, 500)
    schema = pa.schema([("i", pa.int64()), ("v", pa.float64())])
    want = pa.table(fastsimdjson.loads_arrow(nd, schema, block_size=5000))
    got = pa.table(fastsimdjson.loads_arrow(comp, schema, block_size=5000, threads=4, compressed=True))
    assert got.schema == want.schema and got.to_pylist() == want.to_pylist()
    with pytest.raises(ValueError):
        fastsimdjson.loads_arrow(comp, schema, block_size=5000, threads=4,
                                 error_on_unknown_fields=True, compressed=True)


@needs_zstd
def test_single_pass_falls_back():
    # Records across lines: the blocks cannot be read alone.
    docs = [{"i": i, "a": [1, 2]} for i in range(3000)]
    pretty = b"".join(json.dumps(d, indent=1).encode() + b"\n" for d in docs)
    comp = zstd_frames(pretty, 300)
    assert fastsimdjson.json_to_msgpack(comp, ndjson=True, threads=4, compressed=True) == (
        fastsimdjson.json_to_msgpack(pretty, ndjson=True)
    )
    # A frame that ends inside a number: 1000 and 1001 must not become 10 and
    # 00, 1001.
    nums = b"\n".join(str(i).encode() for i in range(100000))
    cut = zstd.compress(nums[:1001]) + zstd.compress(nums[1001:])
    assert fastsimdjson.json_to_msgpack(cut, ndjson=True, threads=4, block_size=64, compressed=True) == (
        fastsimdjson.json_to_msgpack(nums, ndjson=True)
    )
    # Invalid JSON in one frame: the error of the uncompressed input.
    bad = NDJSON[:5000] + b'{"i": tru}\n' + NDJSON[5000:]
    comp = zstd_frames(bad, 1000)
    with pytest.raises(ValueError) as want:
        fastsimdjson.json_to_msgpack(bad, ndjson=True)
    with pytest.raises(ValueError) as got:
        fastsimdjson.json_to_msgpack(comp, ndjson=True, threads=4, block_size=2000, compressed=True)
    assert str(got.value) == str(want.value)
    # Corrupted zstd (frames with a checksum): the error of decompress.
    options = {zstd.CompressionParameter.checksum_flag: 1}
    comp = bytearray(
        b"".join(zstd.compress(NDJSON[k : k + 1000], options=options)
                 for k in range(0, len(NDJSON), 1000))
    )
    comp[len(comp) // 2] ^= 0xFF
    with pytest.raises(ValueError, match="zstd"):
        fastsimdjson.json_to_msgpack(bytes(comp), ndjson=True, threads=4, compressed=True)
    with pytest.raises(ValueError, match="zstd"):
        fastsimdjson.loads_arrow(bytes(comp), threads=4, compressed=True)


# Single pass for the streams on several threads: loads_many, parse_many and
# map_many with threads= read zstd frames in blocks, each decompressed and
# parsed by one thread (free-threaded Python; elsewhere the input is
# decompressed first). The results, and errors, must be those of the
# uncompressed input. Free-threaded builds may lack compression.zstd: the
# zstd command line then makes the frames.
def zstd_frame(data, with_size=True):
    if zstd is not None:
        if with_size:
            return zstd.compress(data)
        c = zstd.ZstdCompressor()
        return c.compress(data) + c.flush()
    args = ["zstd", "-q", "-c", "--no-check"]
    if with_size:
        args.append(f"--stream-size={len(data)}")
    return subprocess.run(args, input=data, capture_output=True, check=True).stdout


def frames_of(data, size, with_size=True):
    """data in zstd frames of about size bytes of whole lines."""
    out, pos = [], 0
    while pos < len(data):
        end = data.find(b"\n", min(pos + size, len(data)) - 1)
        end = len(data) if end < 0 else end + 1
        out.append(zstd_frame(data[pos:end], with_size))
        pos = end
    return b"".join(out)


needs_frames = pytest.mark.skipif(
    zstd is None and (sys.platform == "emscripten" or shutil.which("zstd") is None),
    reason="compression.zstd or the zstd command (Pyodide cannot run commands)",
)
FREE_THREADED = not getattr(sys, "_is_gil_enabled", lambda: True)()

STREAM = b"".join(
    json.dumps({"i": i, "s": "é" * (i % 23), "n": None if i % 5 else 10**30 + i}).encode() + b"\n"
    for i in range(60000)
)  # about 3 MB: several blocks, several threads
STREAM_DOCS = [json.loads(line) for line in STREAM.splitlines()]


@pytest.fixture(scope="module", params=[True, False], ids=["sized", "unsized"])
def stream_frames(request):
    return frames_of(STREAM, 32 << 10, request.param)


@needs_frames
@pytest.mark.parametrize("threads", [2, 8])
def test_stream_single_pass(stream_frames, threads):
    comp = stream_frames
    for fmt in ("whitespace", "lines"):
        assert fastsimdjson.loads_many(comp, threads=threads, format=fmt, compressed=True) == STREAM_DOCS
    assert fastsimdjson.loads_many(bytearray(comp), threads=threads, compressed=True) == STREAM_DOCS
    assert fastsimdjson.map_many(lambda d: d["i"], comp, threads=threads, compressed=True) == list(range(60000))
    assert fastsimdjson.map_many(
        lambda d: d["i"] if d["i"] % 7 == 0 else None, comp, threads=threads, drop_none=True, compressed=True
    ) == list(range(0, 60000, 7))
    assert fastsimdjson.map_many(lambda d: d["s"], comp, threads=threads, lazy=True, compressed=True) == [
        d["s"] for d in STREAM_DOCS
    ]
    views = fastsimdjson.parse_many(comp, threads=threads, compressed=True)
    assert [v["n"] for v in views] == [d["n"] for d in STREAM_DOCS]
    assert fastsimdjson.loads_many(comp, threads=threads, fields=["/i", "/n"], compressed=True) == [
        (d["i"], d["n"]) for d in STREAM_DOCS
    ]
    assert fastsimdjson.loads_many(comp, threads=threads, type=dict[str, object], compressed=True) == STREAM_DOCS


@needs_frames
@pytest.mark.skipif(not FREE_THREADED, reason="threads= runs on one thread with the GIL")
def test_stream_single_pass_memory(stream_frames):
    # The decompressed input never exists in full (3 MB).
    tracemalloc.start()
    try:
        fastsimdjson.map_many(lambda d: None, stream_frames, threads=4, drop_none=True, compressed=True)
        peak = tracemalloc.get_traced_memory()[1]
    finally:
        tracemalloc.stop()
    assert peak < len(STREAM) // 4


@needs_frames
def test_stream_single_pass_bom_and_blank_blocks():
    data = b"\xef\xbb\xbf" + STREAM + b"\n" * 100000 + STREAM[: STREAM.index(b"\n", 1000) + 1]
    comp = frames_of(data, 32 << 10)
    assert fastsimdjson.loads_many(comp, threads=4, compressed=True) == list(fastsimdjson.loads_many(data))


@needs_frames
def test_stream_single_pass_falls_back():
    # Documents across lines, across blocks: read on.
    pretty = b"".join(json.dumps(d, indent=1).encode() + b"\n" for d in STREAM_DOCS[:20000])
    assert fastsimdjson.loads_many(frames_of(pretty, 32 << 10), threads=4, compressed=True) == STREAM_DOCS[:20000]
    # A frame that ends inside a number.
    nums = b"\n".join(str(i).encode() for i in range(400000))
    cut = b"".join(zstd_frame(nums[k : k + 100001]) for k in range(0, len(nums), 100001))
    assert fastsimdjson.loads_many(cut, threads=4, compressed=True) == list(range(400000))
    # Invalid JSON late in the input: the error of the uncompressed input.
    bad = STREAM + b'{"i": tru}\n' + STREAM[:5000]
    with pytest.raises(fastsimdjson.JSONDecodeError) as want:
        fastsimdjson.loads_many(bad, threads=4)
    with pytest.raises(fastsimdjson.JSONDecodeError) as got:
        fastsimdjson.loads_many(frames_of(bad, 32 << 10), threads=4, compressed=True)
    assert (got.value.msg, got.value.pos, got.value.lineno) == (
        want.value.msg,
        want.value.pos,
        want.value.lineno,
    )
    # fn raises: the exception of the first document it raises on.
    def fn(d):
        if d["i"] in (41000, 52000):
            raise KeyError(d["i"])
        return d["i"]

    with pytest.raises(KeyError, match="41000"):
        fastsimdjson.map_many(fn, frames_of(STREAM, 32 << 10), threads=4, compressed=True)
    # Corrupted zstd late in the input: the error of decompress.
    comp = frames_of(STREAM, 32 << 10) + bytes.fromhex("28b52ffd") + b"\x00" * 9
    with pytest.raises(ValueError, match="zstd"):
        fastsimdjson.loads_many(comp, threads=4, compressed=True)
