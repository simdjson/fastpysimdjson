"""Time compressed JSON input against the same JSON uncompressed.

    python bench_compressed.py sizes data.ndjson
    THREADS=1,8,32,64 python bench_compressed.py decompress data.ndjson
    THREADS=1,8,32,64 python bench_compressed.py compress data.ndjson
    THREADS=1,8,32,64 python3.14t bench_compressed.py streams data.ndjson
    THREADS=1,8,32,64 python bench_compressed.py arrow data.ndjson
    python bench_compressed.py documents file.json...

The NDJSON file is compressed in memory four ways: gzip (one member, level
6), zstd in one frame, zstd in frames of 256 KiB of whole lines (each with
its size), and the same frames without their size (as pzstd and streaming
writers produce). Needs compression.zstd (Python 3.14).

* decompress: the standard library (gzip, compression.zstd; one thread)
  against fastsimdjson.decompress.
* streams: loads_many and map_many with threads= (free-threaded Python for
  several threads), with the collector disabled. The query counts the
  records whose "active" is true and "score" positive, reading only those
  two fields (fields=) in Python, then with count_many(where=...), which
  checks them without making Python objects.
* compress: the standard library (gzip.compress, compression.zstd.compress;
  one thread) against fastsimdjson.compress, at the default levels (gzip 6,
  zstd 3), with the compressed size.
* arrow: loads_arrow and json_to_msgpack(ndjson=True).
* documents: loads of each file, then of the file in gzip, against
  json.loads(gzip.decompress(...)).

Speeds are GB/s of uncompressed JSON, the best of a few runs; the rows are
Markdown.
"""
import gc
import gzip
import json
import os
import sys
import time

from compression import zstd

import fastsimdjson

THREADS = [int(t) for t in os.environ.get("THREADS", "1,8").split(",")]
ROUNDS = int(os.environ.get("ROUNDS", "3"))


def frames(data, size=256 << 10, with_size=True):
    out = []
    pos = 0
    while pos < len(data):
        end = data.find(b"\n", min(pos + size, len(data)) - 1) + 1 or len(data)
        if with_size:
            out.append(zstd.compress(data[pos:end]))
        else:
            c = zstd.ZstdCompressor()
            out.append(c.compress(data[pos:end]) + c.flush())
        pos = end
    return b"".join(out)


def encodings(raw):
    return {
        "NDJSON": raw,
        "gzip": gzip.compress(raw, 6),
        "zstd, one frame": zstd.compress(raw),
        "zstd, 256 KiB frames": frames(raw),
        "zstd frames without size": frames(raw, with_size=False),
    }


def best(fn, size, rounds=ROUNDS):
    """GB/s of the fastest call (the time to free its result is not counted)."""
    fn()
    times = []
    for _ in range(rounds):
        start = time.perf_counter()
        result = fn()
        times.append(time.perf_counter() - start)
        del result
    return size / min(times) / 1e9


def row(*cells):
    print("| " + " | ".join(cells) + " |", flush=True)


def header(*cells):
    row(*cells)
    row(*("---" if i == 0 else "---:" for i in range(len(cells))))


def gbs(x):
    return f"{x:.2f}" if x < 10 else f"{x:.1f}"


def load(path):
    with open(path, "rb") as f:
        raw = f.read()
    return raw, encodings(raw)


def sizes(path):
    raw, inputs = load(path)
    header("input", "MB", "ratio")
    for name, data in inputs.items():
        row(name, f"{len(data) / 1e6:.1f}", f"{len(raw) / len(data):.1f}")


def decompress(path):
    raw, inputs = load(path)
    del inputs["NDJSON"]
    header("input", "stdlib", *(f"`decompress`, {t}" for t in THREADS))
    for name, data in inputs.items():
        stdlib = gzip.decompress if name == "gzip" else zstd.decompress
        std = best(lambda: stdlib(data), len(raw), 1)
        row(name, gbs(std),
            *(gbs(best(lambda: fastsimdjson.decompress(data, threads=t), len(raw))) for t in THREADS))


def compress(path):
    with open(path, "rb") as f:
        raw = f.read()
    header("format", "MB", "stdlib", "MB", *(f"`compress`, {t}" for t in THREADS))
    for fmt, stdlib in (("gzip", lambda d: gzip.compress(d, 6)), ("zstd", zstd.compress)):
        std_out = stdlib(raw)
        std = best(lambda: stdlib(raw), len(raw), 1)
        ours = fastsimdjson.compress(raw, fmt)
        assert fastsimdjson.decompress(ours) == raw
        row(fmt, f"{len(std_out) / 1e6:.1f}", gbs(std), f"{len(ours) / 1e6:.1f}",
            *(gbs(best(lambda: fastsimdjson.compress(raw, fmt, threads=t), len(raw)))
              for t in THREADS))


def query(data, t):
    """The number of active records with a positive score."""
    hits = fastsimdjson.map_many(
        lambda r: True if r[0] and r[1] > 0 else None, data, fields=["/active", "/score"],
        drop_none=True, threads=t,
    )
    return len(hits)


WHERE = {"/active": True, "/score": (">", 0)}


def count(data, t):
    """The query, with no Python object made for the records."""
    return fastsimdjson.count_many(data, where=WHERE, threads=t)


def streams(path):
    raw, inputs = load(path)
    # As in the README's streams benchmark: the collector would examine the
    # millions of objects made by each call.
    gc.disable()
    want = query(raw, THREADS[-1])
    for name, data in inputs.items():
        assert query(data, THREADS[-1]) == want, name
        assert count(data, THREADS[-1]) == want, name
    for label, fn in (
        ("`loads_many`", lambda data, t: fastsimdjson.loads_many(data, threads=t)),
        ("`map_many`, query", query),
        ("`count_many`, the query as `where=`", count),
    ):
        print(f"\n{label}")
        header("input", *(f"{t} threads" for t in THREADS))
        for name, data in inputs.items():
            row(name, *(gbs(best(lambda: fn(data, t), len(raw))) for t in THREADS))


def arrow(path):
    raw, inputs = load(path)
    for label, fn in (
        ("`loads_arrow`", lambda data, t: fastsimdjson.loads_arrow(data, threads=t)),
        ("`json_to_msgpack`",
         lambda data, t: fastsimdjson.json_to_msgpack(data, ndjson=True, threads=t)),
    ):
        print(f"\n{label}")
        header("input", *(f"{t} threads" for t in THREADS))
        for name, data in inputs.items():
            row(name, *(gbs(best(lambda: fn(data, t), len(raw))) for t in THREADS))


def documents(paths):
    total = {"plain": 0.0, "gzip": 0.0, "json": 0.0}
    size = 0
    header("file", "MB", "ratio", "`loads`", "`loads`, gzip", "`json.loads(gzip.decompress())`")
    for path in paths:
        with open(path, "rb") as f:
            raw = f.read()
        gz = gzip.compress(raw, 6)
        speeds = {
            "plain": best(lambda: fastsimdjson.loads(raw), len(raw), 10),
            "gzip": best(lambda: fastsimdjson.loads(gz), len(raw), 10),
            "json": best(lambda: json.loads(gzip.decompress(gz)), len(raw), 10),
        }
        for k, v in speeds.items():
            total[k] += len(raw) / v  # time per byte, summed
        size += len(raw)
        row(os.path.basename(path), f"{len(raw) / 1e6:.2f}", f"{len(raw) / len(gz):.1f}",
            *(gbs(speeds[k]) for k in ("plain", "gzip", "json")))
    row("all", f"{size / 1e6:.1f}", "", *(gbs(size / total[k]) for k in ("plain", "gzip", "json")))


if __name__ == "__main__":
    command, *args = sys.argv[1:]
    if command == "documents":
        documents(args)
    else:
        {"sizes": sizes, "decompress": decompress, "compress": compress, "streams": streams,
         "arrow": arrow}[command](
            args[0])
