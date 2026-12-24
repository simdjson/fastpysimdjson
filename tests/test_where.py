# where=: only the documents that satisfy a condition, checked before any
# Python object is made; count_many counts them.
import json
import math
import random
import sys

import pytest

import fastsimdjson
from test_compressed import FREE_THREADED, STREAM, STREAM_DOCS, frames_of, needs_frames

_MISSING = object()


def pointer_get(doc, pointer):
    v = doc
    if pointer == "":
        return v
    for tok in pointer[1:].split("/"):
        tok = tok.replace("~1", "/").replace("~0", "~")
        if isinstance(v, dict):
            if tok not in v:
                return _MISSING
            v = v[tok]
        elif isinstance(v, list) and tok.isdigit() and (tok == "0" or tok[0] != "0"):
            if int(tok) >= len(v):
                return _MISSING
            v = v[int(tok)]
        else:
            return _MISSING
    return v


def kind(v):
    if v is None:
        return "null"
    if isinstance(v, bool):
        return "bool"
    if isinstance(v, (int, float)):
        return "number"
    if isinstance(v, str):
        return "str"
    return None


def compare(v, operand):
    """-1, 0, 1, or None when they do not compare (as JSON values)."""
    k = kind(v)
    if k is None or k != kind(operand):
        return None
    if k == "null":
        return 0
    if v < operand:
        return -1
    if v > operand:
        return 1
    return 0 if v == operand else None


def cond_holds(v, cond):
    op, operand = cond if isinstance(cond, tuple) else ("==", cond)
    if v is _MISSING:
        return op == "exists" and not operand
    if op == "exists":
        return operand
    if op in ("in", "not in"):
        found = any(compare(v, x) == 0 for x in operand)
        return found == (op == "in")
    if op == "startswith":
        return isinstance(v, str) and v.startswith(operand)
    r = compare(v, operand)
    return {
        "==": r == 0,
        "!=": r != 0,
        "<": r == -1,
        "<=": r in (-1, 0),
        ">": r == 1,
        ">=": r in (1, 0),
    }[op]


def matches(doc, where):
    alts = where if isinstance(where, list) else [where]
    for alt in alts:
        ok = True
        for pointer, conds in alt.items():
            v = pointer_get(doc, pointer)
            for c in conds if isinstance(conds, list) else [conds]:
                if not cond_holds(v, c):
                    ok = False
        if ok:
            return True
    return False


DOCS = [
    {"a": 1, "s": "hi", "b": True},
    {"a": 2.5, "s": "ho", "b": False, "x": [1, 2]},
    {"a": "3", "s": None},
    {"a": 18446744073709551615},
    {"a": -5, "s": "hello", "x": {"1": 7}},
    {"a": -9223372036854775808, "s": "é"},
    {"a": 0.0, "b": None, "s": "€uro"},
    [1, 2, 3],
    "text",
    7,
    {"a/b": 1, "m~n": 2, "a": 1.5},
    {"a": {"deep": [0, {"k": "v"}]}},
    {"a": 123456789012345678901234567890},
    {"a": -123456789012345678901234567891},
    {"a": 1180591620717411303424.0},
]
TEXT = "\n".join(json.dumps(d) for d in DOCS) + "\n"

CASES = [
    {"/a": 1},
    {"/a": 1.0},
    {"/a": True},
    {"/b": True},
    {"/b": None},
    {"/s": None},
    {"/a": ("==", 18446744073709551615)},
    {"/a": (">", 1)},
    {"/a": (">=", 1)},
    {"/a": ("<", 0)},
    {"/a": ("<=", -9223372036854775808)},
    {"/a": ("<", -9223372036854775809)},
    {"/a": (">", 2**63)},
    {"/a": (">", 2**64)},
    {"/a": (">", 2**70)},
    {"/a": ("<", -(2**70))},
    {"/a": ("!=", 1)},
    {"/a": ("<", math.inf)},
    {"/a": ("<", math.nan)},
    {"/a": ("!=", math.nan)},
    {"/a": (">", 2.4)},
    {"/a": ("==", 18446744073709551614.5)},
    {"/a": ("<", 9007199254740993)},
    {"/a": 123456789012345678901234567890},
    {"/a": ("<", 123456789012345678901234567891)},
    {"/a": (">", -123456789012345678901234567891)},
    {"/a": ("==", 1.2345678901234568e29)},
    {"/a": (">", 1.2345678901234568e29)},
    {"/a": ("<", -1.2345678901234568e29)},
    {"/a": (">", 0.5)},
    {"/a": ("==", 2**70)},
    {"/a": ("==", 2**70 + 1)},
    {"/a": (">", 2**70 + 1)},
    {"/a": ("<", 2**70 + 1)},
    {"/a": ("<", 10**400)},
    {"/a": (">", -(10**400))},
    {"/a": ("in", [2**70, 123456789012345678901234567890])},
    {"/s": ("<", "ho")},
    {"/s": (">", "h")},
    {"/s": (">", "z")},
    {"/s": ("startswith", "h")},
    {"/s": ("startswith", "")},
    {"/s": ("startswith", "€")},
    {"/s": ("in", ["hi", "é", None])},
    {"/s": ("not in", ["hi", "é", None])},
    {"/a": ("in", [1, "3", True])},
    {"/a": ("in", (2.5,))},
    {"/a": ("in", {-5})},
    {"/x": ("exists", True)},
    {"/x": ("exists", False)},
    {"/x/1": 2},
    {"/x/1": 7},
    {"/x/01": 2},
    {"/a/deep/1/k": "v"},
    {"/a~1b": 1},
    {"/m~0n": 2},
    {"/a": [(">", 0), ("<", 2)]},
    {"/a": [(">", 0), ("<", 2)], "/s": "hi"},
    {"/s": ("exists", True), "/b": ("exists", False)},
    {"/1": 2},
    {"": 7},
    {"": ("==", "text")},
    {"": ("exists", True)},
    {},
    [{"/b": True}, {"/a": ("in", [-5, "3"])}],
    [{"/a": 1}],
    [],
]


@pytest.mark.parametrize("where", CASES, ids=[repr(c) for c in CASES])
def test_where(where):
    expected = [d for d in DOCS if matches(d, where)]
    assert list(fastsimdjson.loads_many(TEXT, where=where)) == expected
    assert fastsimdjson.count_many(TEXT, where=where) == len(expected)
    assert fastsimdjson.map_many(lambda d: d, TEXT, where=where) == expected
    assert [fastsimdjson.loads(json.dumps(d)) for d in expected] == expected
    lazy = list(fastsimdjson.parse_many(TEXT.encode(), where=where))
    assert len(lazy) == len(expected)
    assert list(fastsimdjson.loads_many(TEXT, where=where, fields="/a", default=None)) == [
        d.get("a") if isinstance(d, dict) else None for d in expected
    ]


def test_count_many_without_where():
    assert fastsimdjson.count_many(TEXT) == len(DOCS)
    assert fastsimdjson.count_many(TEXT, where=None) == len(DOCS)
    assert fastsimdjson.count_many(b"") == 0
    assert fastsimdjson.count_many(b"[1,2] [3]", format="whitespace") == 2
    assert fastsimdjson.count_many(b"[1,2,{}]", format="array") == 3


def test_where_formats():
    text = '[{"a": 1}, {"a": 2}, {"a": 3}]'
    assert list(fastsimdjson.loads_many(text, format="array", where={"/a": (">", 1)})) == [
        {"a": 2},
        {"a": 3},
    ]
    assert fastsimdjson.count_many(text, format="array", where={"/a": 2}) == 1
    seq = '\x1e{"a": 1}\n\x1e{"a": 2}\n'
    assert fastsimdjson.count_many(seq, format="json_seq", where={"/a": 2}) == 1


def test_where_with_type():
    from dataclasses import dataclass

    @dataclass
    class R:
        a: int

    text = '{"a": 1}\n{"a": 2}\n{"a": 3}\n'
    assert list(fastsimdjson.loads_many(text, type=R, where={"/a": ("!=", 2)})) == [R(1), R(3)]


def test_where_json_fallback():
    # Integers beyond 64 bits (on the tape, as digits) and numbers out of the
    # range of a double (rejected by simdjson, accepted by json, checked as
    # Python values).
    text = (
        '{"a": 123456789012345678901234567890}\n'
        '{"a": 5}\n'
        '{"a": 1e999999}\n'
        '{"a": -123456789012345678901234567890, "s": "x"}\n'
    )
    docs = [json.loads(line) for line in text.splitlines()]
    for where in (
        {"/a": (">", 10)},
        {"/a": ("<", 0)},
        {"/a": 123456789012345678901234567890},
        {"/a": ("in", [5, -123456789012345678901234567890])},
        {"/s": ("exists", True)},
        {"/s": ("startswith", "x")},
        {"/a": True},
    ):
        expected = [d for d in docs if matches(d, where)]
        assert list(fastsimdjson.loads_many(text, where=where)) == expected, where
        assert fastsimdjson.count_many(text, where=where) == len(expected), where


def test_where_huge_integers_against_floats():
    # Integers beyond 64 bits stay on the tape (as digits); against a float
    # that is not an integer they compare exactly, even past the range of a
    # double: 10**400 is less than inf, and -10**400 greater than -inf.
    ints = [10**400, -(10**400), 10**30, -(10**30), 2**64, -(2**63) - 1]
    text = "".join(f'{{"a": {i}}}\n' for i in ints)
    docs = [json.loads(line) for line in text.splitlines()]
    for operand in (math.inf, -math.inf, math.nan, 2.5, -2.5, 1e300, -1e300, 1e400 / 1e400):
        for op in ("==", "!=", "<", "<=", ">", ">="):
            where = {"/a": (op, operand)}
            expected = [d for d in docs if matches(d, where)]
            assert list(fastsimdjson.loads_many(text, where=where)) == expected, where
            assert fastsimdjson.count_many(text, where=where) == len(expected), where
    assert fastsimdjson.count_many(text, where={"/a": math.inf}) == 0
    assert fastsimdjson.count_many(text, where={"/a": ("<", math.inf)}) == len(ints)


def test_where_fallback_first_key():
    # A document that only json accepts, with a repeated key: where= and
    # fields= read the first value, as on the other paths; the document is
    # still json's (the last value).
    text = '{"k": 1, "k": 1e999999, "a": {"x": 1, "x": 2}}\n{"k": 1, "k": 2}\n'
    for kw in ({}, {"threads": 2}):
        assert fastsimdjson.count_many(text, where={"/k": 1}, **kw) == 2
        assert fastsimdjson.count_many(text, where={"/a/x": 1}, **kw) == 1
        got = list(fastsimdjson.loads_many(text, where={"/k": 1}, **kw))
        assert got == [json.loads(line) for line in text.splitlines()]
        assert list(fastsimdjson.loads_many(text, fields=["/k", "/a/x"], **kw)) == [
            (1, 1),
            (1, None),
        ]
        for fmt in ("whitespace", "array", "comma"):
            data = text if fmt == "whitespace" else (
                "[" + text.replace("\n{", ",{").strip() + "]" if fmt == "array"
                else text.replace("\n{", ",{").strip()
            )
            got = list(fastsimdjson.loads_many(data, format=fmt, fields="/k", where={"/k": 1}))
            assert got == [1, 1], fmt


def test_where_mapping():
    from types import MappingProxyType

    text = '{"a": 1}\n{"a": 2}\n'
    assert fastsimdjson.count_many(text, where=MappingProxyType({"/a": 2})) == 1
    assert fastsimdjson.count_many(text, where=(MappingProxyType({"/a": 2}), {"/a": 1})) == 2


def test_where_errors():
    bad = [
        ("x", TypeError),
        (5, TypeError),
        ({"a": 1}, ValueError),  # not a JSON pointer
        ({1: 1}, TypeError),
        ({"/a": ("~", 1)}, ValueError),
        ({"/a": ("<", 1, 2)}, TypeError),
        ({"/a": (1, 2)}, TypeError),
        ({"/a": [1]}, TypeError),
        ({"/a": []}, ValueError),
        ({"/a": ("<", [1])}, TypeError),
        ({"/a": ("in", "abc")}, TypeError),
        ({"/a": ("in", 5)}, TypeError),
        ({"/a": ("in", [[1]])}, TypeError),
        ({"/a": ("exists", 1)}, TypeError),
        ({"/a": ("startswith", 1)}, TypeError),
        ({"/a": b"x"}, TypeError),
        ({"/a": {"b": 1}}, TypeError),
        ([{"/a": 1}, 5], TypeError),
    ]
    for where, exc in bad:
        with pytest.raises(exc):
            fastsimdjson.count_many("{}", where=where)
        with pytest.raises(exc):
            fastsimdjson.loads_many("{}", where=where)
    for kw in ("fields", "default", "type"):
        with pytest.raises(TypeError):
            fastsimdjson.count_many("{}", **{kw: None})
    with pytest.raises(fastsimdjson.JSONDecodeError):
        fastsimdjson.count_many('{"a": 1}\n{"a": \n', where={"/a": 1})
    with pytest.raises(fastsimdjson.JSONDecodeError):
        fastsimdjson.count_many("[1] [", where={"/a": 1})


def random_value(rng, big=True):
    v = random_value_any(rng)
    while not big and isinstance(v, int) and not -(2**63) <= v < 2**64:
        v = random_value_any(rng)
    return v


def random_value_any(rng):
    return rng.choice(
        [
            None,
            True,
            False,
            0,
            1,
            -1,
            rng.randint(-(2**63), 2**64 - 1),
            rng.uniform(-3, 3),
            rng.choice([0.5, 1.0, -0.0, 1e300]),
            rng.choice([2**70, 2**70 + 1, -(2**65) - 3, 10**30, 2.0**70, -(2.0**65)]),
            rng.choice(["", "a", "ab", "b", "é", "ab€"]),
            [1, "a"],
            {"k": 1},
        ]
    )


def random_cond(rng):
    op = rng.choice(["==", "!=", "<", "<=", ">", ">=", "in", "not in", "exists", "startswith"])
    scalars = [v for v in (random_value(rng) for _ in range(4)) if not isinstance(v, (list, dict))]
    if op in ("in", "not in"):
        return (op, scalars)
    if op == "exists":
        return (op, rng.random() < 0.5)
    if op == "startswith":
        return (op, rng.choice(["", "a", "é"]))
    return (op, scalars[0] if scalars else None)


# Without integers beyond 64 bits, the stream stays on the On-Demand path
# (count_many, fields=); with them, it goes on with the DOM path.
@pytest.mark.parametrize("big", [False, True], ids=["on_demand", "dom"])
@pytest.mark.parametrize("seed", range(20))
def test_where_random(seed, big):
    rng = random.Random(seed)
    keys = ["x", "y", "z"]
    docs = []
    for _ in range(300):
        doc = {k: random_value(rng, big) for k in keys if rng.random() < 0.8}
        if rng.random() < 0.1:
            doc["w"] = {"x": random_value(rng, big), "v": [random_value(rng, big)]}
        docs.append(doc)
    text = "\n".join(json.dumps(d) for d in docs) + "\n"
    for _ in range(20):
        alts = [
            {
                "/" + k: (random_cond(rng) if rng.random() < 0.8 else [random_cond(rng), random_cond(rng)])
                for k in rng.sample(keys + ["w/x", "w/v/0", "w"], rng.randint(1, 2))
            }
            for _ in range(rng.randint(1, 2))
        ]
        where = alts[0] if len(alts) == 1 and rng.random() < 0.5 else alts
        expected = [d for d in docs if matches(d, where)]
        assert list(fastsimdjson.loads_many(text, where=where)) == expected, where
        assert fastsimdjson.count_many(text, where=where) == len(expected), where
        got = list(fastsimdjson.loads_many(text, where=where, fields=["/x", "/w/v/0"], default=0))
        assert got == [(d.get("x", 0), d["w"]["v"][0] if "w" in d else 0) for d in expected]


# Several threads: the documents of STREAM (whose every fifth has an integer
# beyond 64 bits, for json) in slices, and in zstd frames.
STREAM_WHERE = [
    {"/i": ("<", 30000)},
    {"/n": None},
    {"/n": (">", 10**30 + 50000)},
    {"/s": ("startswith", "éé")},
    [{"/i": 7}, {"/i": 59999}],
]


@pytest.mark.parametrize("threads", [1, 2, 8])
@pytest.mark.parametrize("where", STREAM_WHERE, ids=[repr(w) for w in STREAM_WHERE])
def test_where_threads(where, threads):
    expected = [d for d in STREAM_DOCS if matches(d, where)]
    assert fastsimdjson.count_many(STREAM, where=where, threads=threads) == len(expected)
    assert fastsimdjson.loads_many(STREAM, where=where, threads=threads) == expected
    got = fastsimdjson.map_many(lambda d: d["i"], STREAM, where=where, threads=threads)
    assert got == [d["i"] for d in expected]


@needs_frames
@pytest.mark.parametrize("with_size", [True, False], ids=["sized", "unsized"])
@pytest.mark.parametrize("threads", [None, 8])
def test_where_frames(with_size, threads):
    frames = frames_of(STREAM, 32 << 10, with_size)
    for where in STREAM_WHERE:
        expected = [d for d in STREAM_DOCS if matches(d, where)]
        assert fastsimdjson.count_many(frames, where=where, threads=threads, compressed=True) == len(expected)
        assert list(fastsimdjson.loads_many(frames, where=where, fields="/i", threads=threads, compressed=True)) == [
            d["i"] for d in expected
        ]
    assert fastsimdjson.count_many(frames, threads=threads, compressed=True) == len(STREAM_DOCS)


@pytest.mark.skipif(not FREE_THREADED, reason="threads= runs in parallel on free-threaded Python")
def test_count_many_threads_fallback_once():
    # A document that only json accepts, in the middle: counted once.
    lines = STREAM.splitlines()
    text = b"\n".join(lines[:30000] + [b'{"i": -1, "n": 1e999999}'] + lines[30000:]) + b"\n"
    assert fastsimdjson.count_many(text, threads=8) == len(lines) + 1
    assert fastsimdjson.count_many(text, where={"/n": (">", 0)}, threads=8) == 1 + sum(
        1 for d in STREAM_DOCS if d["n"] is not None
    )
