# Type information for fastsimdjson (PEP 561 stub-only package). Python never
# imports this file: it is read by type checkers (mypy, pyright...) only.
import json
import os
from http.client import HTTPResponse
from urllib.request import Request
from collections.abc import Callable, Iterable, Iterator, Mapping, Sequence
from typing import Any, Final, Literal, Protocol, TypeVar, final, overload

from _typeshed import ReadableBuffer, StrOrBytesPath, SupportsRead, SupportsWrite

_T = TypeVar("_T")
_R = TypeVar("_R")

# A JSON document: bytes, bytearray, memoryview or str.
_Input = str | bytes | bytearray | memoryview
_Format = Literal["whitespace", "lines", "json_seq", "comma", "array"]
_Fields = str | Sequence[str]
_Compression = Literal["zstd", "gzip"]
# loads_many, map_many and count_many also read a binary file (or an HTTP
# response) and a path, in windows.
_Source = SupportsRead[bytes] | os.PathLike[str] | os.PathLike[bytes]
# where=: {JSON pointer: condition}, all of which must hold, or a list of
# such mappings, one of which must hold.
_WhereScalar = bool | int | float | str | None
_WhereOp = (
    tuple[Literal["==", "!=", "<", "<=", ">", ">="], _WhereScalar]
    | tuple[Literal["in", "not in"], Iterable[_WhereScalar]]
    | tuple[Literal["exists"], bool]
    | tuple[Literal["startswith"], str]
)
_WhereCondition = _WhereScalar | _WhereOp | list[_WhereOp]
_Where = Mapping[str, _WhereCondition] | Sequence[Mapping[str, _WhereCondition]]

class _ArrowSchemaExportable(Protocol):
    def __arrow_c_schema__(self) -> object: ...

class JSONDecodeError(json.JSONDecodeError): ...

class ValidationError(ValueError):
    """The JSON is valid but does not match the type given to loads(type=...)."""

@final
class Object(Mapping[str, Any]):
    """Read-only view of a JSON object (a Mapping); values are converted on access."""

    def __getitem__(self, key: str, /) -> Any: ...
    def __contains__(self, key: object, /) -> bool: ...
    def __iter__(self) -> Iterator[str]: ...
    def __len__(self) -> int: ...
    @overload
    def get(self, key: str, /) -> Any | None: ...
    @overload
    def get(self, key: str, default: Any, /) -> Any: ...
    def keys(self) -> Iterator[str]: ...  # type: ignore[override]
    def values(self) -> Iterator[Any]: ...  # type: ignore[override]
    def items(self) -> Iterator[tuple[str, Any]]: ...  # type: ignore[override]
    def at_pointer(self, pointer: str, /) -> Any: ...
    def as_dict(self) -> dict[str, Any]: ...

@final
class Array(Sequence[Any]):
    """Read-only view of a JSON array (a Sequence); elements are converted on access."""

    @overload
    def __getitem__(self, index: int, /) -> Any: ...
    @overload
    def __getitem__(self, index: slice, /) -> list[Any]: ...
    def __iter__(self) -> Iterator[Any]: ...
    def __len__(self) -> int: ...
    def at_pointer(self, pointer: str, /) -> Any: ...
    def as_list(self) -> list[Any]: ...

@final
class ArrowStream:
    """Record batches read by loads_arrow, for the Arrow PyCapsule interface."""

    @property
    def num_rows(self) -> int | None: ...
    def __arrow_c_schema__(self) -> object: ...
    def __arrow_c_stream__(self, requested_schema: object | None = None) -> object: ...

OPT_APPEND_NEWLINE: Final[int]
OPT_INDENT_2: Final[int]
OPT_NAIVE_UTC: Final[int]
OPT_NON_STR_KEYS: Final[int]
OPT_OMIT_MICROSECONDS: Final[int]
OPT_PASSTHROUGH_DATACLASS: Final[int]
OPT_PASSTHROUGH_DATETIME: Final[int]
OPT_PASSTHROUGH_SUBCLASS: Final[int]
OPT_SERIALIZE_DATACLASS: Final[int]
OPT_SERIALIZE_NUMPY: Final[int]
OPT_SERIALIZE_UUID: Final[int]
OPT_SORT_KEYS: Final[int]
OPT_STRICT_INTEGER: Final[int]
OPT_UTC_Z: Final[int]

# Whole documents. With type=T (a dataclass, TypedDict, NamedTuple, enum,
# container, union, literal or scalar type), an instance of T.
@overload
def loads(data: _Input, /, *, type: None = None) -> Any: ...
@overload
def loads(data: _Input, /, *, type: type[_T], fields: None = None) -> _T: ...
@overload
def loads(data: _Input, /, *, type: Any, fields: None = None) -> Any: ...
@overload
def loads(
    data: _Input, /, *, type: None = None, fields: _Fields | None, default: Any = None
) -> Any: ...
@overload
def load(fp: SupportsRead[str | bytes], /, *, type: None = None) -> Any: ...
@overload
def load(
    fp: SupportsRead[str | bytes], /, *, type: type[_T], fields: None = None
) -> _T: ...
@overload
def load(
    fp: SupportsRead[str | bytes], /, *, type: Any, fields: None = None
) -> Any: ...
@overload
def load(
    fp: SupportsRead[str | bytes],
    /,
    *,
    type: None = None,
    fields: _Fields | None,
    default: Any = None,
) -> Any: ...
@overload
def load_file(path: StrOrBytesPath, /, *, type: None = None) -> Any: ...
@overload
def load_file(
    path: StrOrBytesPath, /, *, type: type[_T], fields: None = None
) -> _T: ...
@overload
def load_file(
    path: StrOrBytesPath, /, *, type: Any, fields: None = None
) -> Any: ...
@overload
def load_file(
    path: StrOrBytesPath, /, *, type: None = None, fields: _Fields | None, default: Any = None
) -> Any: ...

# Lazy views: an Object, an Array, or a plain value for a scalar root.
def parse(data: _Input, /) -> Any: ...
def parse_file(path: StrOrBytesPath, /) -> Any: ...

# Serialization.
def dumps(
    obj: Any,
    *,
    skipkeys: bool = False,
    ensure_ascii: bool = True,
    check_circular: bool = True,
    allow_nan: bool = True,
    cls: type[json.JSONEncoder] | None = None,
    indent: None | int | str = None,
    separators: tuple[str, str] | None = None,
    default: Callable[[Any], Any] | None = None,
    sort_keys: bool = False,
    **kwds: Any,
) -> str: ...
def dump(
    obj: Any,
    fp: SupportsWrite[str],
    *,
    skipkeys: bool = False,
    ensure_ascii: bool = True,
    check_circular: bool = True,
    allow_nan: bool = True,
    cls: type[json.JSONEncoder] | None = None,
    indent: None | int | str = None,
    separators: tuple[str, str] | None = None,
    default: Callable[[Any], Any] | None = None,
    sort_keys: bool = False,
    **kwds: Any,
) -> None: ...
def dumpb(
    obj: Any, /, default: Callable[[Any], Any] | None = None, option: int | None = None
) -> bytes: ...
def dumpb_many(
    records: Iterable[Any],
    /,
    default: Callable[[Any], Any] | None = None,
    option: int | None = None,
    *,
    threads: int | None = None,
    compress: _Compression | None = None,
    level: int | None = None,
    frame_size: int | None = None,
) -> bytes: ...
def minify(data: _Input, /) -> bytes: ...
def _parse_only(data: bytes, /) -> int: ...  # benchmarks: parse, build nothing; the error code

# Compressed input: every function that reads JSON from bytes, bytearray or
# memoryview also reads gzip or zstd data, recognized by its first bytes.
def decompress(
    data: ReadableBuffer, /, *, max_size: int | None = None, threads: int | None = None
) -> bytes: ...
def compress(
    data: ReadableBuffer | str,
    /,
    format: _Compression = "zstd",
    *,
    level: int | None = None,
    threads: int | None = None,
    frame_size: int | None = None,
) -> bytes: ...

def _decompressed(data: ReadableBuffer, max_size: int, threads: int, /) -> Any: ...
def _zstd_stream() -> Any: ...
def _zstd_feed(decoder: Any, data: ReadableBuffer, limit: int, /) -> tuple[bytes, int, bool]: ...

# Remote input over urllib.request, asking for zstd or gzip.
def open_url(
    url: str | Request, *, headers: Mapping[str, str] | None = None, timeout: float | None = None
) -> HTTPResponse: ...
def fetch(
    url: str | Request,
    *,
    headers: Mapping[str, str] | None = None,
    timeout: float | None = None,
    max_size: int | None = None,
) -> bytes: ...
@overload
def load_url(
    url: str | Request,
    *,
    headers: Mapping[str, str] | None = None,
    timeout: float | None = None,
    max_size: int | None = None,
    threads: int | None = None,
    type: None = None,
    fields: _Fields | None = None,
    default: Any = ...,
) -> Any: ...
@overload
def load_url(
    url: str | Request,
    *,
    headers: Mapping[str, str] | None = None,
    timeout: float | None = None,
    max_size: int | None = None,
    threads: int | None = None,
    type: type[_T],
    fields: None = None,
) -> _T: ...
@overload
def load_url(
    url: str | Request,
    *,
    headers: Mapping[str, str] | None = None,
    timeout: float | None = None,
    max_size: int | None = None,
    threads: int | None = None,
    type: Any,
    fields: None = None,
) -> Any: ...

# Streams of documents: an iterator, or with threads= (even None) a list.
@overload
def loads_many(
    data: _Input | _Source,
    *,
    format: _Format = "whitespace",
    batch_size: int = ...,
    where: _Where | None = None,
    fields: _Fields | None = None,
    default: Any = None,
    type: None = None,
) -> Iterator[Any]: ...
@overload
def loads_many(
    data: _Input | _Source,
    *,
    format: _Format = "whitespace",
    batch_size: int = ...,
    where: _Where | None = None,
    fields: None = None,
    type: type[_T],
) -> Iterator[_T]: ...
@overload
def loads_many(
    data: _Input | _Source,
    *,
    format: _Format = "whitespace",
    batch_size: int = ...,
    where: _Where | None = None,
    fields: _Fields | None = None,
    default: Any = None,
    type: Any = None,
) -> Iterator[Any]: ...
@overload
def loads_many(
    data: _Input | _Source,
    *,
    format: _Format = "whitespace",
    batch_size: int = ...,
    threads: int | None,
    where: _Where | None = None,
    fields: None = None,
    type: type[_T],
) -> list[_T]: ...
@overload
def loads_many(
    data: _Input | _Source,
    *,
    format: _Format = "whitespace",
    batch_size: int = ...,
    threads: int | None,
    where: _Where | None = None,
    fields: _Fields | None = None,
    default: Any = None,
    type: Any = None,
) -> list[Any]: ...
@overload
def parse_many(
    data: _Input,
    *,
    format: _Format = "whitespace",
    batch_size: int = ...,
    where: _Where | None = None,
) -> Iterator[Any]: ...
@overload
def parse_many(
    data: _Input,
    *,
    format: _Format = "whitespace",
    batch_size: int = ...,
    threads: int | None,
    where: _Where | None = None,
) -> list[Any]: ...
def count_many(
    data: _Input | _Source,
    *,
    format: _Format = "whitespace",
    batch_size: int = ...,
    threads: int | None = None,
    where: _Where | None = None,
) -> int: ...
def map_many(
    fn: Callable[[Any], _R],
    data: _Input | _Source,
    /,
    *,
    format: _Format = "whitespace",
    batch_size: int = ...,
    threads: int | None = None,
    lazy: bool = False,
    where: _Where | None = None,
    fields: _Fields | None = None,
    default: Any = None,
    type: Any = None,
    drop_none: bool = False,
) -> list[_R]: ...

# Arrow.
def loads_arrow(
    data: _Input,
    /,
    schema: _ArrowSchemaExportable | None = None,
    *,
    block_size: int = 1048576,
    error_on_unknown_fields: bool = False,
    validate_skipped: bool = True,
    threads: int | None = None,
) -> ArrowStream: ...
def load_arrow_file(
    path: StrOrBytesPath,
    /,
    schema: _ArrowSchemaExportable | None = None,
    *,
    block_size: int = 1048576,
    error_on_unknown_fields: bool = False,
    validate_skipped: bool = True,
    threads: int | None = None,
) -> ArrowStream: ...
def dumpb_arrow(
    data: Any,
    /,
    *,
    write_nulls: bool = True,
    threads: int | None = None,
    compress: _Compression | None = None,
    level: int | None = None,
    frame_size: int | None = None,
) -> bytes: ...

# MessagePack.
def json_to_msgpack(
    data: _Input, /, *, ndjson: bool = False, block_size: int = 1048576, threads: int | None = None
) -> bytes: ...
def msgpack_to_json(
    data: ReadableBuffer,
    /,
    *,
    stream: bool = False,
    validate_utf8: bool = True,
    binary_as_base64: bool = True,
    ext_as_null: bool = False,
    block_size: int = 1048576,
    threads: int | None = None,
) -> bytes: ...

def release() -> None: ...
