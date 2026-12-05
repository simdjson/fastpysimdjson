"""Time dump (writing to a file object) against json.dump, rapidjson and jsonyx.

The cases follow those of https://github.com/simdjson/fastpysimdjson/issues/19:
strings of each kind of character (time per character), scalars and small
containers (time per call), and a large list (time per item), the case where
dump writes in chunks.

All encoders write the same text (rapidjson differs in the case of hex
digits in \\u escapes): compact separators, non-ASCII characters
as UTF-8 (pass --ascii to escape them instead). rapidjson.dump(chunk_size=65536)
writes bytes, the others str. The writer discards what it receives. Each call
gets its own copy of a string (an encoder may cache the UTF-8 form of a str).

Prints a Markdown table: the time of each encoder relative to the fastest,
and the fastest time.

With --memory, writes a list of a million small dicts to /dev/null with each
writer, in its own process, and prints the best time of three and the growth
of the peak resident size (the first call).
"""
import gc
import json
import os
import resource
import subprocess
import sys
import time

import fastsimdjson

try:
    import rapidjson
except ImportError:
    rapidjson = None
try:
    import jsonyx
except ImportError:
    jsonyx = None

ASCII = "--ascii" in sys.argv
KW = {"separators": (",", ":"), "ensure_ascii": ASCII}
STRLEN = 1 << 16  # characters in a string case
BIGLEN = 1 << 18  # items in the large list


class Null:
    def write(self, s):
        pass


class Keep:
    def __init__(self):
        self.parts = []

    def write(self, s):
        self.parts.append(s.encode() if isinstance(s, str) else s)

    def text(self):
        # rapidjson's chunks may split a UTF-8 character.
        return b"".join(self.parts).decode()


ENCODERS = {
    "json": lambda o, f: json.dump(o, f, **KW),
    "fastsimdjson": lambda o, f: fastsimdjson.dump(o, f, **KW),
}
if jsonyx:
    ENCODERS["jsonyx"] = lambda o, f: jsonyx.dump(
        o, f, separators=(",", ":"), ensure_ascii=ASCII, end="", stream=True)
if rapidjson:
    ENCODERS["rapidjson"] = lambda o, f: rapidjson.dump(
        o, f, ensure_ascii=ASCII, chunk_size=65536)


def chars(c, base=""):
    """A string of STRLEN characters: base (setting the kind of str) then c."""
    return base + c * (STRLEN - len(base))


# (name, value, count): times are reported per count units.
CASES = [
    ("7-bit character", chars("a"), STRLEN),
    ("8-bit character", chars("\xe9"), STRLEN),
    ("11-bit character", chars("ā"), STRLEN),
    ("16-bit character", chars("€"), STRLEN),
    ("21-bit character", chars("\U0001f600"), STRLEN),
    ("7-in-16-bit character", chars("a", "€"), STRLEN),
    ("7-in-32-bit character", chars("a", "\U0001f600"), STRLEN),
    ("11-in-32-bit character", chars("ā", "\U0001f600"), STRLEN),
    ("16-in-32-bit character", chars("€", "\U0001f600"), STRLEN),
    ("double quote escape", chars('"'), STRLEN),
    ("backslash escape", chars("\\"), STRLEN),
    ("character escape", chars("\n"), STRLEN),
    ("7-bit escape", chars("\x1f"), STRLEN),
    ("null", [None] * BIGLEN, BIGLEN),
    ("boolean", [True] * BIGLEN, BIGLEN),
    ("empty string", [""] * BIGLEN, BIGLEN),
    ("fixed-point float", [123.456] * BIGLEN, BIGLEN),
    ("scientific float", [1.234e100] * BIGLEN, BIGLEN),
    ("minimum float", [5e-324] * BIGLEN, BIGLEN),
    ("maximum float", [1.7976931348623157e308] * BIGLEN, BIGLEN),
    ("32-bit (+) integer", [2**31 - 1] * BIGLEN, BIGLEN),
    ("32-bit (-) integer", [-(2**31)] * BIGLEN, BIGLEN),
    ("64-bit (+) integer", [2**63 - 1] * BIGLEN, BIGLEN),
    ("64-bit (-) integer", [-(2**63)] * BIGLEN, BIGLEN),
    (">64-bit (+) integer", [2**64] * BIGLEN, BIGLEN),
    (">64-bit (-) integer", [-(2**64)] * BIGLEN, BIGLEN),
    ("empty list", [[]] * BIGLEN, BIGLEN),
    ("non-empty list", [[0]] * BIGLEN, BIGLEN),
    ("empty dictionary", [{}] * BIGLEN, BIGLEN),
    ("non-empty dictionary", [{"": 0}] * BIGLEN, BIGLEN),
    ("large list", [{"id": i, "name": "item"} for i in range(BIGLEN)], BIGLEN),
]


def copies(value, n):
    if isinstance(value, str) and len(value) > 1:
        return [value[:1] + value[1:] for _ in range(n)]  # new str objects
    return [value] * n


def best(fn, value, count, target=0.02, rounds=7):
    """Nanoseconds per unit of count for fn(value, writer)."""
    f = Null()

    def run(n):
        objs = copies(value, n)
        gc.collect()
        gc.disable()
        try:
            t0 = time.perf_counter()
            for o in objs:
                fn(o, f)
            return time.perf_counter() - t0
        finally:
            gc.enable()

    n = 1
    while run(n) <= target:
        n *= 2
    return min(run(n) / n for _ in range(rounds)) * 1e9 / count


def main():
    names = list(ENCODERS)
    print("| case | " + " | ".join(names) + " | fastest time |")
    print("| :--- | " + " | ".join("---:" for _ in names) + " | ---: |")
    for case, value, count in CASES:
        outputs = []
        for fn in ENCODERS.values():
            k = Keep()
            fn(value, k)
            outputs.append(k.text())
        # The same text, but rapidjson writes \u001F where json writes \u001f.
        for name, o in zip(names, outputs):
            if name == "rapidjson":
                assert json.loads(o) == json.loads(outputs[0]), case
            else:
                assert o == outputs[0], (case, name)
        times = [best(fn, value, count) for fn in ENCODERS.values()]
        low = min(times)
        print(f"| {case} | " + " | ".join(f"{t / low:.2f}x" for t in times)
              + f" | {low:.2f} ns |", flush=True)


MEMORY_WRITERS = [
    "fastsimdjson.dump",
    "fp.write(fastsimdjson.dumps(obj))",
    "json.dump",
    "jsonyx.dump",
    "rapidjson.dump(chunk_size=65536)",
]


def peak_rss():
    r = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    return r if sys.platform == "darwin" else r * 1024  # bytes on macOS, KiB elsewhere


def memory_one(writer):
    obj = [{"name": "élément %d" % i, "vals": [i * 0.5, i, None, True], "tag": "abc" * 5}
           for i in range(1_000_000)]
    base = peak_rss()
    ft = open(os.devnull, "w", encoding="utf-8")
    fb = open(os.devnull, "wb")
    fn = {
        "fastsimdjson.dump": lambda: fastsimdjson.dump(obj, ft, **KW),
        "fp.write(fastsimdjson.dumps(obj))": lambda: ft.write(fastsimdjson.dumps(obj, **KW)),
        "json.dump": lambda: json.dump(obj, ft, **KW),
        "jsonyx.dump": lambda: jsonyx.dump(obj, ft, end="", **KW),
        "rapidjson.dump(chunk_size=65536)":
            lambda: rapidjson.dump(obj, fb, ensure_ascii=ASCII, chunk_size=65536),
    }[writer]
    fn()
    peak = peak_rss()
    times = []
    for _ in range(3):
        t0 = time.perf_counter()
        fn()
        times.append(time.perf_counter() - t0)
    mib = (peak - base) / 2**20
    mem = f"{mib:.0f} MiB" if mib >= 1 else "< 1 MiB"
    print(f"| `{writer}` | {min(times) * 1000:.0f} ms | {mem} |")


def memory():
    print("| writer | time | peak memory |")
    print("| :--- | ---: | ---: |", flush=True)
    for w in MEMORY_WRITERS:
        if (w.startswith("jsonyx") and not jsonyx) or (w.startswith("rapidjson") and not rapidjson):
            continue
        args = [sys.executable, __file__, "--memory-one", w] + ["--ascii"] * ASCII
        subprocess.run(args, check=True)


if __name__ == "__main__":
    if "--memory-one" in sys.argv:
        memory_one(sys.argv[sys.argv.index("--memory-one") + 1])
    elif "--memory" in sys.argv:
        memory()
    else:
        main()
