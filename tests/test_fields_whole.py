# fields= and default= on whole documents: loads, load, load_file (and
# load_url in test_url.py) return the values at the pointers, as loads_many
# does for each document.
import gzip
import io
import json
import random

import pytest

import fastsimdjson

DOC = {
    "a": {"b": [1, {"c": 2}], "": "empty key"},
    "x": "y",
    "n": None,
    "big": 123456789012345678901234567890,
    "f": 2.5,
    "t": True,
    "a/b": "slash",
    "m~n": "tilde",
    "list": [[0, 1], [2, 3]],
}
RAW = json.dumps(DOC).encode()


@pytest.mark.parametrize(
    "spec,expected",
    [
        ("/x", "y"),
        ("/a/b/1/c", 2),
        ("/a/b/0", 1),
        ("/a/b", [1, {"c": 2}]),
        ("/a/", "empty key"),
        ("/a~1b", "slash"),
        ("/m~0n", "tilde"),
        ("/list/1/0", 2),
        ("/n", None),
        ("/big", 123456789012345678901234567890),
        ("/f", 2.5),
        ("/t", True),
        ("", DOC),
        ("/missing", None),
        ("/a/b/7", None),
        ("/x/0", None),  # a step into a scalar
        ("/list/x", None),
        (["/x", "/f"], ("y", 2.5)),
        (("/x", "/a", "/a/b/1"), ("y", DOC["a"], {"c": 2})),
        ([], ()),
    ],
)
def test_values(spec, expected):
    assert fastsimdjson.loads(RAW, fields=spec) == expected
    assert fastsimdjson.loads(RAW.decode(), fields=spec) == expected
    assert fastsimdjson.loads(bytearray(RAW), fields=spec) == expected
    assert fastsimdjson.loads(memoryview(RAW), fields=spec) == expected
    assert fastsimdjson.load(io.BytesIO(RAW), fields=spec) == expected
    assert fastsimdjson.load(io.StringIO(RAW.decode()), fields=spec) == expected
    assert fastsimdjson.loads(gzip.compress(RAW), fields=spec) == expected
    assert fastsimdjson.loads(fastsimdjson.compress(RAW), fields=spec) == expected


def test_default():
    assert fastsimdjson.loads(RAW, fields="/nope", default=0) == 0
    assert fastsimdjson.loads(RAW, fields=["/nope", "/n"], default="d") == ("d", None)
    marker = object()
    assert fastsimdjson.loads(RAW, fields="/nope", default=marker) is marker
    assert fastsimdjson.loads(RAW, fields="/x", default=None) == "y"
    assert fastsimdjson.loads(b"[]", fields="/0", default=[]) == []


def test_scalar_and_array_roots():
    assert fastsimdjson.loads(b"42", fields="") == 42
    assert fastsimdjson.loads(b"42", fields="/a") is None
    assert fastsimdjson.loads(b'[10, [20, 30]]', fields=["/1/1", "/0", "/2"]) == (30, 10, None)
    assert fastsimdjson.loads(b'"s"', fields=("", "/0")) == ("s", None)


def test_first_of_duplicate_keys():
    assert fastsimdjson.loads(b'{"k": 1, "k": 2}', fields="/k") == 1


def test_json_fallback():
    # Documents that simdjson rejects and json accepts: the fields are taken
    # from json's value.
    text = '{"a": NaN, "b": [Infinity, 1]}'
    got = fastsimdjson.loads(text, fields=["/a", "/b/0", "/b/1", "/c"])
    assert got[0] != got[0] and got[1] == float("inf") and got[2:] == (1, None)
    big = b'{"x": 1e999999, "y": "z"}'
    assert fastsimdjson.loads(big, fields="/y") == json.loads(big)["y"]


def test_json_fallback_first_key():
    # A repeated key: the first value, as loads_many and the tape give it,
    # also when only json accepts the document.
    for raw in (
        b'{"k": 1, "k": 1e999999, "a": {"x": 1, "x": 2}}',
        b'{"k": 1, "k": 2, "a": {"x": 1, "x": 2}}',
        '{"k": 1, "k": NaN, "a": {"x": 1, "x": 2}}',
    ):
        spec = ["/k", "/a/x"]
        assert fastsimdjson.loads(raw, fields=spec) == (1, 1), raw
        many = fastsimdjson.loads_many(raw, fields=spec, threads=1)
        assert many == [(1, 1)], raw
        assert fastsimdjson.loads(memoryview(raw.encode() if isinstance(raw, str) else raw),
                                  fields="/k") == 1
    # The whole document is still json's.
    assert fastsimdjson.loads(b'{"k": 1, "k": 1e999999}') == {"k": float("inf")}


def test_errors():
    # The whole document is validated, as with loads.
    for bad in (b'{"a": 1, "b": tru}', b'{"a": 1', b"", b'{"a": 1} x', b'{"a" 1}'):
        with pytest.raises(fastsimdjson.JSONDecodeError):
            fastsimdjson.loads(bad, fields="/a")
    with pytest.raises(TypeError, match="default requires fields"):
        fastsimdjson.loads(RAW, default=1)
    with pytest.raises(TypeError, match="default requires fields"):
        fastsimdjson.loads(RAW, fields=None, default=1)
    with pytest.raises(ValueError, match="type cannot be combined with fields"):
        fastsimdjson.loads(RAW, fields="/x", type=dict)
    with pytest.raises(TypeError):
        fastsimdjson.loads(RAW, fields=3)
    with pytest.raises(ValueError):
        fastsimdjson.loads(RAW, fields="x")  # not a pointer
    with pytest.raises(TypeError, match="unexpected keyword"):
        fastsimdjson.loads(RAW, field="/x")
    with pytest.raises(TypeError):
        fastsimdjson.loads(RAW, b"", fields="/x")
    with pytest.raises(TypeError):
        fastsimdjson.loads(12, fields="/x")
    # fields=None: the whole document, as without it.
    assert fastsimdjson.loads(RAW, fields=None) == DOC
    assert fastsimdjson.loads(RAW, fields=None, type=None) == DOC


def test_load_file(tmp_path):
    path = tmp_path / "doc.json"
    path.write_bytes(RAW)
    assert fastsimdjson.load_file(path, fields="/a/b/1/c") == 2
    assert fastsimdjson.load_file(str(path), fields=["/x", "/q"], default=0) == ("y", 0)
    zpath = tmp_path / "doc.json.zst"
    zpath.write_bytes(fastsimdjson.compress(RAW))
    assert fastsimdjson.load_file(zpath, fields="/x") == "y"
    with pytest.raises(ValueError):
        fastsimdjson.load_file(path, fields="/x", type=dict)


def test_large_document():
    # Larger than a parser that is kept (64 MiB): the parser is released after.
    item = b'{"id": 1, "s": "' + b"x" * 40 + b'"}'
    raw = b'{"items": [' + b", ".join([item] * 1_300_000) + b'], "tail": "end"}'
    assert len(raw) > 64 << 20
    assert fastsimdjson.loads(raw, fields=["/tail", "/items/1299999/id", "/items/1300000"]) == (
        "end",
        1,
        None,
    )
    assert fastsimdjson.loads(b'{"a": 1}', fields="/a") == 1


def random_value(rng, depth):
    r = rng.random()
    if depth > 3 or r < 0.4:
        return rng.choice([None, True, False, rng.randint(-5, 5), 1.5, "s", "é", 2**70])
    if r < 0.7:
        return {rng.choice("abcd"): random_value(rng, depth + 1) for _ in range(rng.randint(0, 4))}
    return [random_value(rng, depth + 1) for _ in range(rng.randint(0, 4))]


def random_pointer(rng):
    steps = [rng.choice(["a", "b", "c", "d", "0", "1", "2", "x"]) for _ in range(rng.randint(0, 4))]
    return "".join("/" + s for s in steps)


def test_matches_loads_many():
    # On valid documents, a whole document gives what loads_many gives for
    # the same document.
    rng = random.Random(7)
    for _ in range(3000):
        raw = json.dumps(random_value(rng, 0)).encode()
        spec = random_pointer(rng) if rng.random() < 0.5 else [
            random_pointer(rng) for _ in range(rng.randint(1, 4))
        ]
        expected = fastsimdjson.loads_many(raw, fields=spec, default="D", threads=1)
        assert fastsimdjson.loads(raw, fields=spec, default="D") == expected[0], (raw, spec)
