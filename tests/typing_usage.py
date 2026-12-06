# Checked by test_stubs.py with mypy --strict (not run by pytest): each
# assert_type states the type that the stubs give to a call.
import io
import pathlib
from dataclasses import dataclass
from collections.abc import Iterator
from typing import Any

import fastsimdjson
from typing_extensions import assert_type


@dataclass
class User:
    id: int
    login: str


assert_type(fastsimdjson.loads(b"[1]"), Any)
assert_type(fastsimdjson.loads(b'{"id":1,"login":"x"}', type=User), User)
assert_type(fastsimdjson.loads(b"[]", type=list[User]), list[User])
fastsimdjson.loads(b"1", type=int | str)
assert_type(fastsimdjson.load(io.BytesIO(b"1"), type=int), int)
assert_type(fastsimdjson.load_file("x.json"), Any)
assert_type(fastsimdjson.loads(b"{}", fields="/a"), Any)
assert_type(fastsimdjson.loads(b"{}", fields=["/a", "/b"], default=0), Any)
assert_type(fastsimdjson.load_file("x.json", fields=("/a",)), Any)
assert_type(fastsimdjson.load_url("http://x", fields="/a", default=None), Any)
assert_type(fastsimdjson.load_url("http://x", type=User), User)
assert_type(fastsimdjson.loads(b"{}", type=User, fields=None), User)
assert_type(fastsimdjson.load_file("x.json", type=User, fields=None), User)
assert_type(fastsimdjson.load(io.BytesIO(b"1"), type=int, fields=None), int)
assert_type(fastsimdjson.dumps({"a": 1}, indent=2, sort_keys=True), str)
fastsimdjson.dump({"a": 1}, io.StringIO(), separators=(",", ":"))
assert_type(fastsimdjson.dumpb({"a": 1}, option=fastsimdjson.OPT_INDENT_2 | fastsimdjson.OPT_SORT_KEYS), bytes)
assert_type(fastsimdjson.dumpb({1, 2}, default=sorted), bytes)
assert_type(fastsimdjson.minify(b"{ }"), bytes)
assert_type(fastsimdjson.decompress(b"\x1f\x8b", max_size=10, threads=2), bytes)
assert_type(fastsimdjson.fetch("https://example.com/x.json", headers={"A": "b"}, timeout=5.0), bytes)
assert_type(fastsimdjson.load_url("https://example.com/x.json", max_size=1 << 20, threads=4), Any)
assert_type(fastsimdjson.loads_many(b"1 2"), Iterator[Any])
assert_type(fastsimdjson.loads_many(b"1 2", format="lines", type=User), Iterator[User])
assert_type(fastsimdjson.loads_many(b"1 2", threads=4), list[Any])
assert_type(fastsimdjson.loads_many(b"1 2", threads=None, type=User), list[User])
assert_type(fastsimdjson.loads_many(b"{}", fields=["/a", "/b"], default=0), Iterator[Any])
assert_type(fastsimdjson.parse_many(b"1 2"), Iterator[Any])
assert_type(fastsimdjson.count_many(b"1 2"), int)
assert_type(fastsimdjson.count_many(open("x.ndjson.zst", "rb"), threads=8), int)
assert_type(fastsimdjson.loads_many(pathlib.Path("x.ndjson")), Iterator[Any])
assert_type(fastsimdjson.loads_many(io.BytesIO(b"1"), threads=2), list[Any])
assert_type(fastsimdjson.map_many(len, fastsimdjson.open_url("https://example.com/x"), threads=4), list[int])
assert_type(
    fastsimdjson.count_many(b"{}", where={"/a": True, "/b": (">", 0), "/c": [("<", 1.5), ("!=", 1)]}),
    int,
)
assert_type(
    fastsimdjson.loads_many(b"{}", where=[{"/s": ("startswith", "x")}, {"/t": ("in", ["a", "b"])}]),
    Iterator[Any],
)
assert_type(fastsimdjson.loads_many(b"{}", threads=2, where={"/a": ("exists", False)}), list[Any])
assert_type(fastsimdjson.parse_many(b"{}", where={"/a": None}), Iterator[Any])
assert_type(fastsimdjson.parse_many(b"1 2", threads=2), list[Any])
assert_type(fastsimdjson.map_many(lambda d: str(d), b"1 2", threads=8, drop_none=True), list[str])
assert_type(fastsimdjson.map_many(lambda d: d["a"], b"{}", where={"/a": 1}), list[Any])
doc = fastsimdjson.parse(b'{"a": [1, 2]}')
if isinstance(doc, fastsimdjson.Object):
    for k, v in doc.items():
        assert_type(k, str)
    assert_type(doc.as_dict(), dict[str, Any])
    arr = doc["a"]
    if isinstance(arr, fastsimdjson.Array):
        assert_type(arr[0:1], list[Any])
        assert_type(arr.as_list(), list[Any])
        assert_type(len(arr), int)
s = fastsimdjson.loads_arrow(b'{"a":1}\n', threads=2)
assert_type(s, fastsimdjson.ArrowStream)
assert_type(s.num_rows, int | None)
assert_type(fastsimdjson.dumpb_arrow(s), bytes)
assert_type(fastsimdjson.json_to_msgpack(b"1", ndjson=True), bytes)
assert_type(fastsimdjson.msgpack_to_json(b"\x01", stream=True), bytes)
assert_type(fastsimdjson.dumpb_many([{"a": 1}], threads=4), bytes)
assert_type(fastsimdjson.dumpb_many([{"a": 1}], compress="zstd", level=19, frame_size=1 << 20), bytes)
assert_type(fastsimdjson.compress(b"{}\n", threads=8), bytes)
assert_type(fastsimdjson.compress("{}", "gzip", level=9), bytes)
assert_type(fastsimdjson.dumpb_arrow(s, compress="gzip"), bytes)
fastsimdjson.release()
try:
    fastsimdjson.loads(b"x")
except fastsimdjson.JSONDecodeError as e:
    assert_type(e.pos, int)
except fastsimdjson.ValidationError:
    pass
