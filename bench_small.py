"""Time dumpb against orjson and msgspec on small objects, with and without sorted keys.

Nanoseconds per call, the best of many short runs; the libraries take turns.
The same object is encoded again and again, so its keys are in dumpb's cache.
"""
import timeit

import fastsimdjson
import msgspec
import orjson

OBJECTS = [
    1,
    {"foo": 123, "bar": "abc"},
    {"foo": 123, "bar": "abc", "abc": [1, 2, 3]},
    {f"k{i}": i for i in range(12)},
    {f"key{i * 7 % 40}": i for i in range(40)},
]


def best(timers, rounds=60, target=0.004):
    n = max(1, int(target / (timers[0].timeit(200) / 200)))
    result = [float("inf")] * len(timers)
    for _ in range(rounds):
        for i, t in enumerate(timers):
            result[i] = min(result[i], t.timeit(n) / n * 1e9)
    return result


for title, call, order in (("default", "f(o)", None), ("OPT_SORT_KEYS", "f(o, option=32)", "sorted")):
    print(f"{title:46} fastsimdjson  orjson  msgspec")
    for o in OBJECTS:
        ns = best([timeit.Timer(call, globals={"f": fastsimdjson.dumpb, "o": o}),
                   timeit.Timer(call, globals={"f": orjson.dumps, "o": o}),
                   timeit.Timer("f(o)", globals={"f": msgspec.json.Encoder(order=order).encode, "o": o})])
        print(f"{str(o)[:46]:46} {ns[0]:12.0f} {ns[1]:7.0f} {ns[2]:8.0f}")
