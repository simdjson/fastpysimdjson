import collections
import enum
import glob
import io
import json
import math
import os
import random
import struct
import sys

import pytest

import fastsimdjson
from test_loads import DATA, random_value

OPTIONS = [
    {},
    {"ensure_ascii": False},
    {"indent": 2},
    {"indent": "\t", "sort_keys": True},
    {"indent": 0},
    {"indent": -1},
    {"separators": (",", ":")},
    {"separators": [";", "="], "ensure_ascii": False},
    {"sort_keys": True},
    {"indent": 3, "separators": (", ", " : ")},
    {"separators": ("·", "→")},
    {"indent": " ", "ensure_ascii": False},
]


def same_result(fn):
    """fn(module) must return the same value, or raise the same exception,
    with json and fastsimdjson."""
    try:
        expected = fn(json)
    except Exception as e:  # noqa: BLE001
        with pytest.raises(type(e)) as info:
            fn(fastsimdjson)
        assert str(info.value) == str(e)
        return
    assert fn(fastsimdjson) == expected


@pytest.mark.parametrize("path", sorted(glob.glob(os.path.join(DATA, "*.json"))))
def test_files(path):
    obj = json.loads(open(path, "rb").read())
    for kw in OPTIONS:
        assert fastsimdjson.dumps(obj, **kw) == json.dumps(obj, **kw)


@pytest.mark.parametrize("seed", range(50))
def test_random(seed):
    obj = random_value(random.Random(seed))
    for kw in OPTIONS:
        assert fastsimdjson.dumps(obj, **kw) == json.dumps(obj, **kw)


def test_floats():
    rng = random.Random(7)
    values = [0.0, -0.0, 1.0, -1.5, 0.1, 1e16, 1e15, 9007199254740993.0, 1e-4, 1e-5,
              123456789.125, 5e-324, 2.2250738585072014e-308, 1.7976931348623157e308,
              1e22, 1e23, 100.0, 1e100, 3.0e-7, 0.000123]
    values += [struct.unpack("d", struct.pack("Q", rng.getrandbits(64)))[0] for _ in range(20000)]
    values += [rng.uniform(-1e9, 1e9) for _ in range(20000)]
    values += [round(rng.uniform(-1000, 1000), rng.randrange(8)) for _ in range(20000)]
    values = [v for v in values if math.isfinite(v)]
    assert fastsimdjson.dumps(values) == json.dumps(values)
    for v in values[:2000]:
        assert fastsimdjson.dumps({v: v}) == json.dumps({v: v})


def test_nan_and_infinity():
    values = [float("nan"), float("inf"), float("-inf")]
    assert fastsimdjson.dumps(values) == json.dumps(values)
    assert fastsimdjson.dumps({float("inf"): 1}) == json.dumps({float("inf"): 1})
    for v in values:
        same_result(lambda m: m.dumps([v], allow_nan=False))
        same_result(lambda m: m.dumps({v: 1}, allow_nan=False))


def test_integers():
    values = [0, -1, 1, 2**63 - 1, -(2**63), 2**63, 2**64, -(2**64) - 1, 10**100, -(10**300)]
    for v in values:
        assert fastsimdjson.dumps(v) == json.dumps(v)
        assert fastsimdjson.dumps({v: v}) == json.dumps({v: v})
    same_result(lambda m: m.dumps(10**5000))


class Color(enum.IntEnum):
    RED = 1


class LoudInt(int):
    def __repr__(self):
        return "LOUD"


class MyFloat(float):
    def __repr__(self):
        return "MYFLOAT"


class MyStr(str):
    def __str__(self):
        return "MYSTR"


class MyList(list):
    pass


class MyDict(dict):
    pass


class ItemsDict(dict):
    def items(self):
        return [("overridden", 1)]


def test_subclasses():
    objs = [Color.RED, {Color.RED: Color.RED}, LoudInt(5), {LoudInt(5): 1}, MyFloat(2.5),
            MyStr("x"), {MyStr("k"): MyStr("v")}, MyList([1, MyList([2])]),
            MyDict(a=MyDict(b=1)), ItemsDict(a=1), collections.OrderedDict([("z", 1), ("a", 2)]),
            (1, (2, 3)), True, False, None, {True: 1, False: 2, None: 3, 1.5: 4, 7: 5}]
    for o in objs:
        for kw in ({}, {"sort_keys": False, "indent": 1}):
            assert fastsimdjson.dumps(o, **kw) == json.dumps(o, **kw), o


def test_strings():
    chars = "".join(chr(c) for c in range(0x80)) + "éÿĀ☃￿\U0001f600\U0010ffff"
    strings = [chars, chars * 3, "a" * 100, "a\"b\\c" * 10, "☃" * 17, ""]
    strings += ["x" * n + "\n" for n in range(40)]
    for s in strings:
        for kw in ({}, {"ensure_ascii": False}):
            assert fastsimdjson.dumps(s, **kw) == json.dumps(s, **kw)
            assert fastsimdjson.dumps({s: s}, **kw) == json.dumps({s: s}, **kw)


def test_lone_surrogates():
    # Including a high and a low surrogate as two code points, which json
    # keeps apart (they are not a character).
    for s in ["\ud800", "a\udfffb", "\ud83d", "\ud83d\ude00", "\u6817\uda57\udf54x", "\U0001f600\ud800"]:
        for kw in ({}, {"ensure_ascii": False}):
            assert fastsimdjson.dumps([s], **kw) == json.dumps([s], **kw)


def test_errors_match_json():
    same_result(lambda m: m.dumps({1, 2}))
    same_result(lambda m: m.dumps([object()]))
    same_result(lambda m: m.dumps({(1, 2): 3}))
    same_result(lambda m: m.dumps({1: 2, "1": 3, "a": 4}, sort_keys=True))
    same_result(lambda m: m.dumps({"a": 1, 2: 3}, sort_keys=True))
    same_result(lambda m: m.dumps([1], separators=("a",)))
    same_result(lambda m: m.dumps([1], indent=[1]))
    same_result(lambda m: m.dumps([1], unknown_option=1))
    same_result(lambda m: m.dumps())
    same_result(lambda m: m.dumps(1, 2))


def test_skipkeys():
    obj = {(1, 2): 3, "a": [{"b": 1, (3,): 4}]}
    for kw in ({}, {"indent": 2}):
        assert fastsimdjson.dumps(obj, skipkeys=True, **kw) == json.dumps(obj, skipkeys=True, **kw)


def test_circular():
    a = [1]
    a.append(a)
    same_result(lambda m: m.dumps(a))
    d = {}
    d["self"] = [d]
    same_result(lambda m: m.dumps(d))
    # Unbounded recursion: under Pyodide, json too overflows the JavaScript
    # stack (a fatal error) before any RecursionError.
    if sys.platform != "emscripten":
        same_result(lambda m: m.dumps(d, check_circular=False))
    # Repeated (not circular) references are fine.
    x = [1, 2]
    assert fastsimdjson.dumps([x, x, {"k": x}]) == json.dumps([x, x, {"k": x}])


def test_default():
    def default(o):
        if isinstance(o, set):
            return sorted(o)
        if isinstance(o, complex):
            return {"re": o.real, "im": o.imag}
        raise TypeError(f"no {type(o).__name__}")

    obj = {"s": {3, 1, 2}, "c": [1 + 2j], "n": [{"x": {5}}]}
    assert fastsimdjson.dumps(obj, default=default) == json.dumps(obj, default=default)
    same_result(lambda m: m.dumps([object()], default=default))
    # default returning the object itself is a circular reference.
    same_result(lambda m: m.dumps([object()], default=lambda o: o))


def test_default_may_mutate():
    data = {"a": [1, 2, 3], "b": object()}

    def default(o):
        data["a"].clear()
        data.clear()
        return "gone"

    snapshot = dict(data)
    json_out = json.dumps(dict(snapshot, a=[1, 2, 3]), default=lambda o: "gone")
    out = fastsimdjson.dumps(data, default=default)
    assert isinstance(out, str) and json_out


def test_cls():
    class Encoder(json.JSONEncoder):
        def default(self, o):
            return "custom"

    assert fastsimdjson.dumps([object()], cls=Encoder) == '["custom"]'


def test_deep_nesting():
    for depth in (100, 500):
        deep, deep_dict = [], {}
        for _ in range(depth):
            deep, deep_dict = [deep], {"k": deep_dict}
        assert fastsimdjson.dumps(deep) == json.dumps(deep)
        assert fastsimdjson.dumps(deep_dict) == json.dumps(deep_dict)
    # Where nesting runs out depends on the Python version (a counter before
    # 3.14, the stack size since) and on each encoder's frames: the output
    # must be correct, or the error a RecursionError, never a crash.
    # Under Pyodide, the JavaScript stack runs out (a fatal error, for json
    # too) before Python raises RecursionError: only the shallower depths.
    depths = (1000,) if sys.platform == "emscripten" else (1000, 10000, 100000, 1000000)
    for depth in depths:
        deep = []
        for _ in range(depth):
            deep = [deep]
        try:
            assert fastsimdjson.dumps(deep) == "[" * (depth + 1) + "]" * (depth + 1)
        except RecursionError:
            pass

def test_roundtrip():
    obj = {"a": [1, 2.5, "é", None, True, {"b": -0.0}], "big": 2**80}
    assert fastsimdjson.loads(fastsimdjson.dumps(obj)) == obj


def test_dump():
    obj = {"a": [1, "☃"]}
    for kw in ({}, {"indent": 2, "ensure_ascii": False}):
        a, b = io.StringIO(), io.StringIO()
        fastsimdjson.dump(obj, a, **kw)
        json.dump(obj, b, **kw)
        assert a.getvalue() == b.getvalue()
    with pytest.raises(TypeError):
        fastsimdjson.dump(obj)


class Writes(io.StringIO):
    """A file that records the size of each write."""

    def __init__(self):
        super().__init__()
        self.sizes = []

    def write(self, s):
        self.sizes.append(len(s))
        return super().write(s)


def test_dump_streams():
    # A large document is written in chunks, none much larger than 64 KiB.
    obj = [{"k": "é" * 50, "n": list(range(20))} for _ in range(20000)]
    for kw in ({}, {"ensure_ascii": False}, {"indent": 2, "sort_keys": True}):
        f = Writes()
        fastsimdjson.dump(obj, f, **kw)
        assert f.getvalue() == json.dumps(obj, **kw)
        assert len(f.sizes) > 10
        assert max(f.sizes) < 80 * 1024


def test_dump_streams_dict():
    # The GIL build walks an exact dict with PyDict_Next and does not copy it.
    # A list of dicts never takes that path, so this checks the flush between
    # the dict's own items.
    obj = {str(i): i for i in range(100000)}
    nested = {str(i): {"n": i, "s": "x"} for i in range(40000)}
    for case in (obj, nested):
        for kw in ({}, {"ensure_ascii": False}, {"indent": 2}):
            f = Writes()
            fastsimdjson.dump(case, f, **kw)
            assert f.getvalue() == json.dumps(case, **kw)
            assert len(f.sizes) > 10
            assert max(f.sizes) < 80 * 1024


@pytest.mark.parametrize("kw", [{}, {"ensure_ascii": False}, {"indent": 2, "cls": None}])
def test_dump_fallback_after_writes(kw):
    # Something only json can encode, after some output is written: json's
    # encoder writes the rest, and the output is that of json.dump.
    obj = [list(range(1000)) for _ in range(200)] + ["\ud800 lone surrogate", {1.5: 2}]
    f = Writes()
    fastsimdjson.dump(obj, f, **kw)
    assert len(f.sizes) > 2
    assert f.getvalue() == json.dumps(obj, **kw)


@pytest.mark.parametrize(
    "tail, kw, exc",
    [
        (float("nan"), {"allow_nan": False}, ValueError),
        (object(), {}, TypeError),
    ],
)
def test_dump_error_after_writes(tail, kw, exc):
    obj = [list(range(1000)) for _ in range(200)] + [tail]
    with pytest.raises(exc):
        fastsimdjson.dump(obj, io.StringIO(), **kw)


def test_dump_circular_after_writes():
    obj = [list(range(1000)) for _ in range(200)]
    obj.append(obj)
    with pytest.raises(ValueError, match="Circular"):
        fastsimdjson.dump(obj, io.StringIO())


class Str(str):
    pass


LONG = [
    "é" * 2000,
    "€" * 1500 + "a",
    "\U0001f600" * 1100,
    "x" * 3000 + "é",
    "€" * 1500 + '"',  # needs an escape: transcoded
    "€" * 1500 + "\n",
    "\ud800" * 1200,  # lone surrogates, kept by json with ensure_ascii=False
    "😀" * 600,  # a pair, kept as two code points by json
    "a" * 5000,  # ASCII
    "a" * 3000 + "\x7f",  # DEL: escaped with ensure_ascii only
    "a" * 3000 + '"',  # ASCII that needs an escape
    "a" * 3000 + "\x1f",
    Str("é" * 2000),
]


@pytest.mark.parametrize("kw", [{"ensure_ascii": False},
                                {"ensure_ascii": False, "indent": 2},
                                {"ensure_ascii": False, "separators": (",", ":")},
                                {}])
def test_dumps_long_strings(kw):
    # Long strings that need no escape are not transcoded (ensure_ascii=False).
    rng = random.Random(7)
    for _ in range(200):
        obj = [rng.choice(LONG + ["é", "", 1, None]) for _ in range(rng.randrange(6))]
        obj.append({rng.choice(LONG): rng.choice(LONG), "k": rng.choice(LONG)})
        assert fastsimdjson.dumps(obj, **kw) == json.dumps(obj, **kw)
        assert fastsimdjson.dumps(obj[0], **kw) == json.dumps(obj[0], **kw)
        f = Writes()
        fastsimdjson.dump(obj, f, **kw)
        assert f.getvalue() == json.dumps(obj, **kw)


def test_dump_long_strings_stream():
    obj = [s for _ in range(100) for s in LONG]
    for kw in ({"ensure_ascii": False}, {}):
        f = Writes()
        fastsimdjson.dump(obj, f, **kw)
        assert f.getvalue() == json.dumps(obj, **kw)
        assert len(f.sizes) > 10
        assert max(f.sizes) < 80 * 1024


class Chunks:
    def __init__(self):
        self.chunks = []

    def write(self, s):
        self.chunks.append(s)


@pytest.mark.parametrize("kw", [{}, {"ensure_ascii": False}, {"separators": (",", ":")}])
def test_dump_long_ascii_string_not_copied(kw):
    # A long ASCII str that needs no escape is written as is (issue #22).
    s = "\u0020" * 100_000
    f = Chunks()
    fastsimdjson.dump([s], f, **kw)
    assert "".join(f.chunks) == json.dumps([s], **kw)
    assert any(c is s for c in f.chunks)
    assert fastsimdjson.dumps([s, s], **kw) == json.dumps([s, s], **kw)
    # DEL needs an escape with ensure_ascii.
    t = s + "\x7f"
    f = Chunks()
    fastsimdjson.dump(t, f, **kw)
    assert "".join(f.chunks) == json.dumps(t, **kw)
    assert any(c is t for c in f.chunks) == (kw.get("ensure_ascii") is False)


def test_dump_long_strings_fallback():
    # A fallback after some long strings went out as pieces.
    obj = [s for _ in range(100) for s in LONG] + [{1.5: "\ud800"}]
    f = Writes()
    fastsimdjson.dump(obj, f, ensure_ascii=False)
    assert f.getvalue() == json.dumps(obj, ensure_ascii=False)
    obj = obj[:-1] + [float("nan")]
    assert fastsimdjson.dumps(obj, ensure_ascii=False) == json.dumps(obj, ensure_ascii=False)
    with pytest.raises(ValueError):
        fastsimdjson.dumps(obj, ensure_ascii=False, allow_nan=False)


def test_dump_write_changes_dict():
    # fp.write may change the dict being encoded: no crash (the output, as
    # with json, reflects the changes).
    obj = {str(i): list(range(1000)) for i in range(200)}

    class Meddler(io.StringIO):
        def write(self, s):
            obj.clear()
            obj.update({"x" + str(i): i for i in range(500)})
            return super().write(s)

    f = Meddler()
    fastsimdjson.dump(obj, f)
    assert f.getvalue().startswith('{"0": [0, 1, 2')


def test_dump_write_error():
    class Full(io.StringIO):
        def write(self, s):
            raise OSError("disk full")

    with pytest.raises(OSError, match="disk full"):
        fastsimdjson.dump([list(range(1000)) for _ in range(200)], Full())


# dumpb has the arguments, output and errors of orjson.dumps.

class Hue(enum.Enum):
    RED = "red"


class Level(enum.IntEnum):
    HIGH = 3


class MyStr2(str):
    pass


class MyTuple(tuple):
    pass


# Expected bytes recorded from orjson 3.12 (so that the tests do not need
# orjson); each case is (object, option, expected bytes or error message).
ORJSON_CASES = [
    ({"a": [1, 2.5, "x", True, None]}, 0, b'{"a":[1,2.5,"x",true,null]}'),
    ([0.0, -0.0, 1e16, 1e15, 1e-4, 1e-5, 2.5e-5, 1e-6, 1.5e-7, 1e-100, 5e-324, 1e22],
     0, b'[0.0,-0.0,1e+16,1000000000000000.0,0.0001,0.00001,0.000025,1e-6,1.5e-7,1e-100,5e-324,1e+22]'),
    ([float("nan"), float("inf"), float("-inf")], 0, b"[null,null,null]"),
    ([0, -1, 2**63 - 1, -(2**63), 2**64 - 1], 0,
     b"[0,-1,9223372036854775807,-9223372036854775808,18446744073709551615]"),
    (2**64, 0, "Integer exceeds 64-bit range"),
    (-(2**63) - 1, 0, "Integer exceeds 64-bit range"),
    (2**53, 64, "Integer exceeds 53-bit range"),
    (2**53 - 1, 64, b"9007199254740991"),
    ("\x00\x1f\"\\/\x7f\u00e9\u2028\U0001f600\b\f\n\r\t", 0,
     b'"\\u0000\\u001f\\"\\\\/\x7f\xc3\xa9\xe2\x80\xa8\xf0\x9f\x98\x80\\b\\f\\n\\r\\t"'),
    ("\ud800", 0, "str is not valid UTF-8: surrogates not allowed"),
    ({1: 2}, 0, "Dict key must be str"),
    ({True: 1, 2.5: 2, -3: 3, None: 4, Hue.RED: 5}, 4, b'{"true":1,"2.5":2,"-3":3,"null":4,"red":5}'),
    ({"b": 1, "a": [1, {}], "\u00e9": 2, "B": []}, 32 | 1 | 1024,
     b'{\n  "B": [],\n  "a": [\n    1,\n    {}\n  ],\n  "b": 1,\n  "\xc3\xa9": 2\n}\n'),
    ([{}, [], ()], 1, b"[\n  {},\n  [],\n  []\n]"),
    ([Hue.RED, Level.HIGH, MyStr2("s"), collections.OrderedDict(a=1), (1, 2)], 0,
     b'["red",3,"s",{"a":1},[1,2]]'),
    ({1, 2}, 0, "Type is not JSON serializable: set"),
    ([MyStr2("v")], 256, "Type is not JSON serializable: MyStr2"),
    ({MyStr2("k"): 1}, 256, "Dict key must be str"),
    (1, 1 << 20, "Invalid opts"),
    # Keys: exact str only, unless OPT_NON_STR_KEYS (which ignores
    # OPT_PASSTHROUGH_SUBCLASS and OPT_STRICT_INTEGER, and converts every key
    # before writing a value).
    ({MyStr2("k"): 1}, 0, "Dict key must be str"),
    ({MyStr2("k"): 1}, 4 | 256, b'{"k":1}'),
    ({Level.HIGH: 1, 2**60: 2}, 4 | 64, b'{"3":1,"1152921504606846976":2}'),
    ({2**64: 1}, 4, "Dict integer key must be within 64-bit range"),
    ({"a": {1}, -(2**63) - 1: 1}, 4, "Dict integer key must be within 64-bit range"),
    ({MyFloat(2.5): 1}, 4, "Dict key must a type serializable with OPT_NON_STR_KEYS"),
    ({(1,): 1}, 4, "Dict key must a type serializable with OPT_NON_STR_KEYS"),
    ({"b": 1, 10: 2, "a": 3, float("nan"): 4}, 4 | 32, b'{"10":2,"a":3,"b":1,"null":4}'),
    # Values: subclasses of str, int, list and dict, not of float or tuple;
    # dict subclasses as stored (not their items()).
    ([MyFloat(1.5)], 0, "Type is not JSON serializable: MyFloat"),
    ([MyTuple((1,))], 0, "Type is not JSON serializable: MyTuple"),
    ([ItemsDict(a=1), MyList([MyDict(b=LoudInt(2))])], 0, b'[{"a":1},[{"b":2}]]'),
]


def run_dumpb(obj, option=0, **kw):
    try:
        return fastsimdjson.dumpb(obj, option=option, **kw)
    except TypeError as e:
        return str(e)


@pytest.mark.parametrize("case", range(len(ORJSON_CASES)))
def test_dumpb_recorded(case):
    obj, option, expected = ORJSON_CASES[case]
    assert run_dumpb(obj, option) == expected


def test_dumpb_options_exported():
    assert fastsimdjson.OPT_INDENT_2 == 1 and fastsimdjson.OPT_SORT_KEYS == 32
    assert fastsimdjson.OPT_NON_STR_KEYS == 4 and fastsimdjson.OPT_APPEND_NEWLINE == 1024


def test_dumpb_default_and_depth():
    assert fastsimdjson.dumpb({1, 2}, default=sorted) == b"[1,2]"
    with pytest.raises(TypeError, match="default serializer exceeds recursion limit"):
        fastsimdjson.dumpb({1}, default=lambda o: {2})
    with pytest.raises(TypeError, match="Type is not JSON serializable: set") as info:
        fastsimdjson.dumpb({1}, default=lambda o: 1 / 0)
    assert isinstance(info.value.__cause__, ZeroDivisionError)
    # As orjson, default may be any object: one that cannot be called fails
    # when needed (default=None too).
    assert fastsimdjson.dumpb([1], default=None) == b"[1]"
    for dflt in (None, 5):
        with pytest.raises(TypeError, match="Type is not JSON serializable: set") as info:
            fastsimdjson.dumpb({1}, default=dflt)
        assert isinstance(info.value.__cause__, TypeError)
    for depth, ok in ((254, True), (255, False)):
        deep = []
        for _ in range(depth - 1):
            deep = [deep]
        if ok:
            assert fastsimdjson.dumpb(deep) == b"[" * depth + b"]" * depth
        else:
            with pytest.raises(TypeError, match="Recursion limit reached"):
                fastsimdjson.dumpb(deep)
    cycle = []
    cycle.append(cycle)
    with pytest.raises(TypeError, match="Recursion limit reached"):
        fastsimdjson.dumpb(cycle)


def test_dumpb_key_cache():
    # Keys are cached by identity: different keys at the same address over
    # time, and the same key in many dicts, must be written correctly.
    for i in range(3000):
        k = "key%d" % i
        assert fastsimdjson.dumpb({k: i}) == b'{"%s":%d}' % (k.encode(), i)
    key = "shared\u00e9\n"
    obj = [{key: i} for i in range(100)]
    assert fastsimdjson.dumpb(obj) == b"[" + b",".join(b'{"shared\xc3\xa9\\n":%d}' % i for i in range(100)) + b"]"
    fastsimdjson.release()
    assert fastsimdjson.dumpb({key: 1}) == b'{"shared\xc3\xa9\\n":1}'


def _sorted_reference(obj):
    # json sorts by code point, as UTF-8 does.
    return json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode()


def test_dumpb_sort_keys():
    sort = fastsimdjson.OPT_SORT_KEYS
    rnd = random.Random(35)
    alphabets = ["ab", "ab\0\"\\\n", "a\u00e9\u00ff", "ab\u00e9\u4e2d\uffff", "a\uffee\U0001f600\U0010ffff"]
    for alphabet in alphabets:
        for n in (0, 1, 2, 5, 24, 25, 64, 65, 300):
            keys = ["".join(rnd.choices(alphabet, k=rnd.randrange(0, 20))) for _ in range(n)]
            obj = {k: i for i, k in enumerate(keys)}
            expected = _sorted_reference(obj)
            for _ in range(3):  # the keys enter the cache
                assert fastsimdjson.dumpb(obj, option=sort) == expected
            assert fastsimdjson.dumpb(obj, option=sort | fastsimdjson.OPT_NON_STR_KEYS) == expected
            assert fastsimdjson.dumpb_many([obj] * 3, option=sort) == (expected + b"\n") * 3
    # Nested dicts, more entries in all than one call has room for.
    nested = {"z": 1, "a": 2}
    for i in range(100):
        nested = {"z%d" % i: i, "b": nested, "a": [nested if i < 3 else i], "c": 0}
    assert fastsimdjson.dumpb(nested, option=sort) == _sorted_reference(nested)


def test_dumpb_sort_keys_errors():
    # The errors of the keys come before those of the values, with or without
    # other keys that are not ASCII.
    for extra in ({}, {"\u00e9": 1}, {"\u4e2d": 1}):
        with pytest.raises(TypeError, match="surrogates not allowed"):
            fastsimdjson.dumpb({"a": {1}, "\ud800": 1, **extra}, option=fastsimdjson.OPT_SORT_KEYS)
        with pytest.raises(TypeError, match="Dict key must be str"):
            fastsimdjson.dumpb({"a": {1}, 5: 1, **extra}, option=fastsimdjson.OPT_SORT_KEYS)
        with pytest.raises(TypeError, match="not JSON serializable: set"):
            fastsimdjson.dumpb({"b": 1, "a": {1}, **extra}, option=fastsimdjson.OPT_SORT_KEYS)


def test_dumpb_output_sizes():
    # A small output is built in memory kept between calls, a larger one in
    # the bytes object returned: sizes around the limits.
    for n in [*range(0, 40), *range(480, 700), *range(3960, 4200), *range(8000, 8200), 100000]:
        items = [1] * (n // 2)
        out = fastsimdjson.dumpb(items)
        assert out == b"[" + b",".join([b"1"] * len(items)) + b"]"
        text = "x" * n
        assert fastsimdjson.dumpb(text) == b'"' + text.encode() + b'"'
        assert fastsimdjson.dumpb([text, 1]) == b'["' + text.encode() + b'",1]'
    assert fastsimdjson.dumpb(1) + b"!" == b"1!"


@pytest.mark.parametrize("release", [False, True])
def test_dumpb_nested_calls(release):
    # default may call dumpb (and release) while an output is being written.
    def default(o):
        if release:
            fastsimdjson.release()
        inner = {"y": sorted(o), "x": "\u00e9"}
        return fastsimdjson.dumpb(inner, option=fastsimdjson.OPT_SORT_KEYS).decode()

    for size in (1, 3000, 5000):
        obj = {"k": {2, 1}, "text": "t" * size, "c": [{3}], "a": {"q": 1, "p": {4}}}
        for option in (0, fastsimdjson.OPT_SORT_KEYS):
            expected = json.dumps(obj, sort_keys=option != 0, separators=(",", ":"), ensure_ascii=False,
                                  default=lambda o: '{"x":"\u00e9","y":[%s]}' % ",".join(map(str, sorted(o))))
            for _ in range(3):
                assert fastsimdjson.dumpb(obj, default=default, option=option) == expected.encode()


orjson = None
try:
    import orjson
except ImportError:
    pass

ORJSON_OPTIONS = [0, 1, 32, 1 | 32, 4, 4 | 32, 1024, 64, 256]


@pytest.mark.skipif(orjson is None, reason="orjson not installed")
@pytest.mark.parametrize("path", sorted(glob.glob(os.path.join(DATA, "*.json"))))
def test_dumpb_matches_orjson_files(path):
    obj = json.loads(open(path, "rb").read())
    for option in ORJSON_OPTIONS:
        assert orjson_outcome(fastsimdjson.dumpb, obj, option=option) == \
            orjson_outcome(orjson.dumps, obj, option=option)


def orjson_outcome(fn, obj, **kw):
    try:
        return ("ok", fn(obj, **kw))
    except TypeError as e:
        return ("TypeError", str(e))


@pytest.mark.skipif(orjson is None, reason="orjson not installed")
@pytest.mark.parametrize("seed", range(30))
def test_dumpb_matches_orjson_random(seed):
    obj = random_value(random.Random(seed))
    for option in ORJSON_OPTIONS:
        assert orjson_outcome(fastsimdjson.dumpb, obj, option=option) == \
            orjson_outcome(orjson.dumps, obj, option=option)


@pytest.mark.skipif(orjson is None, reason="orjson not installed")
def test_dumpb_matches_orjson_cases():
    for obj, option, _ in ORJSON_CASES:
        assert orjson_outcome(fastsimdjson.dumpb, obj, option=option) == \
            orjson_outcome(orjson.dumps, obj, option=option), (obj, option)


@pytest.mark.requires_threads
def test_thread_exit_releases_caches():
    # A key that enters dumpb's key cache (seen twice) is referenced by the
    # cache; when the thread exits, its caches are released.
    import sys
    import threading

    key = "".join(["thread", "-exit-", "key"])  # not interned
    before = sys.getrefcount(key)

    def work():
        for _ in range(3):
            assert fastsimdjson.dumpb({key: 1}) == b'{"thread-exit-key":1}'
        fastsimdjson.loads(b'{"a": "b"}')

    t = threading.Thread(target=work)
    t.start()
    t.join()
    assert sys.getrefcount(key) == before


# dumpb_many: each record as dumpb writes it, then a newline.

def _lines(records, **kw):
    return b"".join(fastsimdjson.dumpb(r, **kw) + b"\n" for r in records)


def _error(fn):
    try:
        fn()
    except Exception as e:  # noqa: BLE001
        return type(e), str(e), type(e.__cause__)
    return None


@pytest.mark.parametrize("seed", range(10))
def test_dumpb_many_random(seed):
    rnd = random.Random(seed)
    records = [random_value(rnd) for _ in range(rnd.randrange(1, 400))]
    expected = _lines(records)
    for threads in (None, 1, 4, 7):
        kw = {} if threads is None else {"threads": threads}
        assert fastsimdjson.dumpb_many(records, **kw) == expected
        assert fastsimdjson.dumpb_many(tuple(records), **kw) == expected
        assert fastsimdjson.dumpb_many(iter(records), **kw) == expected
    # The output is NDJSON that reads back.
    assert list(fastsimdjson.loads_many(expected, format="lines")) == \
        [fastsimdjson.loads(fastsimdjson.dumpb(r)) for r in records]


def test_dumpb_many_options():
    records = [{"b": 1, "a": {1: 2}}, {"z": [3]}] * 50
    for option in (4 | 32, 32):  # OPT_NON_STR_KEYS | OPT_SORT_KEYS; OPT_SORT_KEYS
        expected = _error(lambda: _lines(records, option=option)) or _lines(records, option=option)
        for threads in (1, 4):
            got = _error(lambda: fastsimdjson.dumpb_many(records, option=option, threads=threads)) or \
                fastsimdjson.dumpb_many(records, None, option, threads=threads)
            assert got == expected
    # One newline per record, with or without OPT_APPEND_NEWLINE.
    assert fastsimdjson.dumpb_many([1, 2], option=fastsimdjson.OPT_APPEND_NEWLINE) == b"1\n2\n"
    assert fastsimdjson.dumpb_many([]) == b""
    assert fastsimdjson.dumpb_many([], threads=4) == b""
    with pytest.raises(ValueError):
        fastsimdjson.dumpb_many([1], option=fastsimdjson.OPT_INDENT_2)
    with pytest.raises(TypeError, match="Invalid opts"):
        fastsimdjson.dumpb_many([1], option="x")
    with pytest.raises(TypeError):
        fastsimdjson.dumpb_many(5)
    with pytest.raises(TypeError):
        fastsimdjson.dumpb_many()
    with pytest.raises(ValueError):
        fastsimdjson.dumpb_many([1], threads=-1)


class _Thing:
    def __init__(self, n):
        self.n = n


def test_dumpb_many_default_and_errors():
    records = [{"i": i, "t": _Thing(i)} for i in range(3000)]

    def default(o):
        if isinstance(o, _Thing):
            if o.n in (1700, 2500):
                raise ValueError(f"bad {o.n}")
            return o.n * 2
        raise TypeError

    good = records[:1700]
    for threads in (None, 1, 4, 16):
        kw = {} if threads is None else {"threads": threads}
        assert fastsimdjson.dumpb_many(good, default=default, **kw) == _lines(good, default=default)
        # The error of the first record that fails, as dumpb raises it (with
        # default's exception as its cause).
        got = _error(lambda: fastsimdjson.dumpb_many(records, default, **kw))
        assert got == _error(lambda: fastsimdjson.dumpb(records[1700], default=default))
        assert got[2] is ValueError
        bad = [1, 2, {"x": object()}, 3, [object()]]
        assert _error(lambda: fastsimdjson.dumpb_many(bad, **kw)) == \
            _error(lambda: fastsimdjson.dumpb(bad[2]))


@pytest.mark.requires_threads
def test_dumpb_many_under_mutation():
    # Another thread changes the records while they are written: the output
    # is still one valid document per record (free-threaded Python).
    import threading

    records = [{"i": i, "l": [i, "é", {"k": i}], "d": {"x": [1, 2]}} for i in range(3000)]
    stop = threading.Event()

    def mutate():
        rnd = random.Random(0)
        while not stop.is_set():
            r = records[rnd.randrange(len(records))]
            r["l"].append(rnd.random())
            if len(r["l"]) > 6:
                r["l"].clear()
            r["d"] = {"y": "é" * rnd.randrange(4), "z": [None]}
            r.pop("i", None) if rnd.random() < 0.5 else r.update(i=rnd.randrange(9))

    t = threading.Thread(target=mutate)
    t.start()
    try:
        for _ in range(20):
            out = fastsimdjson.dumpb_many(records, threads=8)
            docs = list(fastsimdjson.loads_many(out, format="lines"))
            assert len(docs) == len(records)
    finally:
        stop.set()
        t.join()


def test_dumps_nested_reuses_buffer():
    # default calls dumps while the outer dumps holds the thread's buffer;
    # the buffer is kept between calls and freed by release().
    def d(o):
        return fastsimdjson.dumps(["x" * 100000, "é" * 3000])

    for _ in range(3):
        r = fastsimdjson.dumps(["y" * 200000, object(), object()], default=d)
        assert r == json.dumps(["y" * 200000, d(0), d(0)])
    fastsimdjson.release()
    assert fastsimdjson.dumps([1]) == "[1]"


def test_escapes_at_every_position():
    """Characters to escape, at each position of strings that end around the
    size of the blocks (16 and 32 bytes), in each kind of str."""
    def check(s):
        for ascii in (True, False):
            want = json.dumps(s, ensure_ascii=ascii)
            assert fastsimdjson.dumps(s, ensure_ascii=ascii) == want
            fp = io.StringIO()
            fastsimdjson.dump(s, fp, ensure_ascii=ascii)
            assert fp.getvalue() == want
        assert fastsimdjson.dumpb(s) == want.encode()

    special = '"\\\n\x00\x1f'
    for n in (1, 7, 8, 15, 16, 17, 31, 32, 33, 47, 63, 64, 65, 100):
        for wide in ("", "\xe9", "\u20ac", "\U0001f600"):
            for i in range(n):
                c = special[i % len(special)]
                check("a" * i + c + "b" * (n - i - 1) + wide)
                check(wide + "a" * i + c * 2 + "b" * (n - i - 1) + '"')
            for c in special + "\x7f !#[]":  # and those next to them
                check(c * n + wide)
            check("".join(special[i % 5] if i % 3 else "x" for i in range(n)) + wide)


def test_escapes_in_long_strings():
    """One character to escape anywhere in a long str, or none: whether the
    str needs escaping is found many characters at a time."""
    for n in (1024, 2047, 2048, 2049, 5000):
        for fill, base in (("a", ""), ("\xe9", ""), ("\u20ac", ""), ("\U0001f600", ""),
                           ("a", "\xe9"), ("a", "\u20ac"), ("a", "\U0001f600")):
            plain = base + fill * n
            strings = [plain]
            # U+0122, U+0A22, U+5C5C...: the low byte is that of an escape.
            for c in '"\\\x00\x1f\x7f !\u0122\u015c\u2200\u5c5c\U00010022\U0001005c':
                for i in (0, 1, 15, 16, n // 2, n - 17, n - 1, n):
                    strings.append(plain[:i] + c + plain[i:])
            for s in strings:
                want = json.dumps(s, ensure_ascii=False)
                assert fastsimdjson.dumps(s, ensure_ascii=False) == want
                assert fastsimdjson.dumpb(s) == want.encode()
