"""Time loads_many/count_many on files, paths and streams, with peak memory.

    THREADS=64 python3.14t bench_sources.py data.ndjson

Writes data.ndjson.zst (fastsimdjson.compress) and data.ndjson.gz next to the
file if they are missing. Each case runs in its own process; it counts the
records whose "active" is true and "score" positive (count_many, where=).
Speeds are GB/s of uncompressed JSON, the best of 3 runs; memory is the
peak resident size of the process (VmHWM on Linux), which includes the pages of
a file mapped into memory that were read.
"""
import os
import subprocess
import sys

import fastsimdjson

WHERE = {"/active": True, "/score": (">", 0)}

WRITE = r"""
import gzip, os, sys
import fastsimdjson
path = sys.argv[1]
with open(path, "rb") as f:
    raw = f.read()
with open(path + ".zst", "wb") as f:
    f.write(fastsimdjson.compress(raw, threads=os.cpu_count()))
with open(path + ".gz", "wb") as f:
    f.write(gzip.compress(raw, 6))
"""

CASE = r"""
import io, pathlib, resource, sys, time
import fastsimdjson
path, case, threads = sys.argv[1], sys.argv[2], int(sys.argv[3])
size = int(sys.argv[4])
where = {"/active": True, "/score": (">", 0)}

class Pipe(io.RawIOBase):  # a file without fileno: read in windows
    def __init__(self, f):
        self.f = f
    def readable(self):
        return True
    def readinto(self, b):
        return self.f.readinto(b)

def run():
    if case == "bytes":
        with open(path, "rb") as f:
            data = f.read()
        return fastsimdjson.count_many(data, where=where, threads=threads)
    if case in ("path", "zst path", "gz path"):
        p = {"path": path, "zst path": path + ".zst", "gz path": path + ".gz"}[case]
        return fastsimdjson.count_many(pathlib.Path(p), where=where, threads=threads)
    if case in ("zst pipe", "pipe"):
        p = path + ".zst" if case == "zst pipe" else path
        with open(p, "rb", buffering=0) as f:
            return fastsimdjson.count_many(Pipe(f), where=where, threads=threads)
    raise SystemExit(case)

best = None
for _ in range(3):
    start = time.perf_counter()
    n = run()
    t = time.perf_counter() - start
    best = t if best is None else min(best, t)
try:  # Linux: the peak since exec (ru_maxrss keeps the parent's from fork)
    with open("/proc/self/status") as f:
        rss = next(int(l.split()[1]) for l in f if l.startswith("VmHWM")) / 1e3
except OSError:  # macOS: ru_maxrss in bytes
    rss = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1e6
print(f"{n} {size / best / 1e9:.2f} {rss:.0f}")
"""


def main():
    path = sys.argv[1]
    threads = int(os.environ.get("THREADS", "1"))
    size = os.path.getsize(path)
    if not os.path.exists(path + ".zst") or not os.path.exists(path + ".gz"):
        # In a process of its own, so that the cases do not start with its memory.
        subprocess.run([sys.executable, "-P", "-c", WRITE, path], check=True)
    print(f"{size / 1e6:.0f} MB of NDJSON, {threads} threads")
    print("| input | GB/s | peak memory (MB) |")
    print("| --- | ---: | ---: |")
    want = None
    for case in ("bytes", "path", "pipe", "zst path", "zst pipe", "gz path"):
        out = subprocess.run([sys.executable, "-P", "-c", CASE, path, case, str(threads), str(size)],
                             capture_output=True, text=True, check=True).stdout.split()
        n, speed, rss = out
        want = want or n
        assert n == want, (case, n, want)
        print(f"| {case} | {speed} | {rss} |")


if __name__ == "__main__":
    main()
