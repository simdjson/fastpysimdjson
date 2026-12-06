# fetch and load_url: downloads over urllib.request from a local HTTP server,
# which records the request headers and sends a body with a chosen
# Content-Encoding.
import gzip
import http.server
import json
import sys
import threading
import urllib.request

import pytest

import fastsimdjson

if sys.platform == "emscripten":  # Pyodide: no sockets, no threads
    pytest.skip("needs a local HTTP server", allow_module_level=True)

try:
    from compression import zstd  # Python 3.14
except ImportError:
    zstd = None

needs_zstd = pytest.mark.skipif(zstd is None, reason="compression.zstd (Python 3.14)")

DOC = {"a": [1, 2.5, "x", True, None], "b": {"c": "é"}}
RAW = json.dumps(DOC).encode()
NDJSON = b"".join(json.dumps({"i": i, "s": "x" * (i % 37)}).encode() + b"\n" for i in range(20000))


def zstd_frames(data, size):
    """data in zstd frames of about size bytes of whole lines."""
    out, pos = [], 0
    while pos < len(data):
        end = data.find(b"\n", min(pos + size, len(data)) - 1) + 1 or len(data)
        out.append(zstd.compress(data[pos:end]))
        pos = end
    return b"".join(out)


# path -> (body, Content-Encoding or None)
ROUTES = {}
SEEN = {}


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        SEEN[self.path] = dict(self.headers)
        if self.path not in ROUTES:
            self.send_error(404)
            return
        body, encoding = ROUTES[self.path]
        self.send_response(200)
        if encoding:
            self.send_header("Content-Encoding", encoding)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


@pytest.fixture(scope="module")
def server():
    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    yield f"http://127.0.0.1:{httpd.server_address[1]}"
    httpd.shutdown()
    httpd.server_close()


def route(server, path, body, encoding=None):
    ROUTES[path] = (body, encoding)
    return server + path


def test_plain(server):
    url = route(server, "/plain.json", RAW)
    assert fastsimdjson.load_url(url) == DOC
    assert fastsimdjson.fetch(url) == RAW
    assert SEEN["/plain.json"]["Accept-Encoding"] == "zstd, gzip"


def test_gzip(server):
    body = gzip.compress(RAW)
    url = route(server, "/gzip.json", body, "gzip")
    assert fastsimdjson.load_url(url) == DOC
    assert fastsimdjson.fetch(url) == body  # as sent
    url = route(server, "/xgzip.json", gzip.compress(RAW), "x-gzip")
    assert fastsimdjson.load_url(url) == DOC


def test_compressed_file_without_encoding(server):
    # A .gz file served as is: recognized from its first bytes.
    url = route(server, "/file.json.gz", gzip.compress(RAW))
    assert fastsimdjson.load_url(url) == DOC


@needs_zstd
def test_zstd(server):
    url = route(server, "/zstd.json", zstd.compress(RAW), "zstd")
    assert fastsimdjson.load_url(url) == DOC
    assert fastsimdjson.load_url(url, threads=4) == DOC


@needs_zstd
def test_zstd_frames_to_other_functions(server):
    body = zstd_frames(NDJSON, 4096)
    url = route(server, "/events.ndjson", body, "zstd")
    data = fastsimdjson.fetch(url)
    assert data == body
    expected = [json.loads(line) for line in NDJSON.splitlines()]
    assert fastsimdjson.loads_many(data, threads=4) == expected
    pa = pytest.importorskip("pyarrow")
    table = pa.table(fastsimdjson.loads_arrow(data, threads=4))
    assert table.num_rows == len(expected)
    assert table.column("i").to_pylist() == [e["i"] for e in expected]


def test_unsupported_encoding(server):
    url = route(server, "/br.json", b"\x0b\x02\x80", "br")
    with pytest.raises(ValueError, match="Content-Encoding: br"):
        fastsimdjson.load_url(url)
    url = route(server, "/two.json", gzip.compress(gzip.compress(RAW)), "gzip, gzip")
    with pytest.raises(ValueError, match="Content-Encoding"):
        fastsimdjson.fetch(url)


def test_headers(server):
    url = route(server, "/headers.json", RAW)
    fastsimdjson.fetch(url, headers={"X-Token": "abc", "accept-encoding": "identity"})
    seen = SEEN["/headers.json"]
    assert seen["X-Token"] == "abc"
    assert seen["Accept-Encoding"] == "identity"


def test_request_object(server):
    url = route(server, "/request.json", RAW)
    request = urllib.request.Request(url, headers={"X-Other": "1"})
    assert fastsimdjson.load_url(request, timeout=10) == DOC
    assert SEEN["/request.json"]["X-Other"] == "1"
    assert SEEN["/request.json"]["Accept-Encoding"] == "zstd, gzip"
    request = urllib.request.Request(url, headers={"Accept-Encoding": "gzip"})
    fastsimdjson.fetch(request)
    assert SEEN["/request.json"]["Accept-Encoding"] == "gzip"


def test_max_size(server):
    url = route(server, "/big.json", RAW)
    assert fastsimdjson.load_url(url, max_size=len(RAW)) == DOC
    with pytest.raises(ValueError, match="max_size"):
        fastsimdjson.fetch(url, max_size=len(RAW) - 1)
    with pytest.raises(ValueError, match="at least 0"):
        fastsimdjson.fetch(url, max_size=-1)


def test_max_size_bomb(server):
    # A small body that decompresses to far more than max_size.
    bomb = b"[" + b"0," * 5_000_000 + b"0]"
    body = gzip.compress(bomb)
    url = route(server, "/bomb.json", body, "gzip")
    with pytest.raises(ValueError):
        fastsimdjson.load_url(url, max_size=len(body) + 1000)
    assert fastsimdjson.load_url(url, max_size=len(bomb)) == [0] * 5_000_001


def test_errors(server):
    import urllib.error

    with pytest.raises(urllib.error.HTTPError):
        fastsimdjson.load_url(server + "/missing.json")
    url = route(server, "/bad.json", b"[1, 2")
    with pytest.raises(fastsimdjson.JSONDecodeError):
        fastsimdjson.load_url(url)
    url = route(server, "/truncated.json", gzip.compress(RAW)[:-8], "gzip")
    with pytest.raises(ValueError):
        fastsimdjson.load_url(url)


def test_file_url(tmp_path):
    path = tmp_path / "doc.json.gz"
    path.write_bytes(gzip.compress(RAW))
    assert fastsimdjson.load_url(path.as_uri()) == DOC


# open_url: the response, read by the streams as it arrives.
@pytest.mark.parametrize("encoding", [None, "gzip", "zstd"])
def test_open_url_streams(server, encoding, monkeypatch):
    monkeypatch.setattr(fastsimdjson, "_WINDOW", 100000)
    body = {None: NDJSON, "gzip": gzip.compress(NDJSON),
            "zstd": fastsimdjson.compress(NDJSON, frame_size=30000)}[encoding]
    url = route(server, f"/stream-{encoding}.ndjson", body, encoding)
    expected = [json.loads(line) for line in NDJSON.splitlines()]
    with fastsimdjson.open_url(url) as response:
        assert fastsimdjson.map_many(lambda r: r["i"], response, threads=4) == list(range(20000))
    assert SEEN[f"/stream-{encoding}.ndjson"]["Accept-Encoding"] == "zstd, gzip"
    with fastsimdjson.open_url(url, headers={"X-Test": "1"}, timeout=10) as response:
        assert list(fastsimdjson.loads_many(response)) == expected
    assert SEEN[f"/stream-{encoding}.ndjson"]["X-Test"] == "1"
    assert fastsimdjson.count_many(fastsimdjson.open_url(url), where={"/i": ("<", 10)}) == 10
    request = urllib.request.Request(url, headers={"Accept-Encoding": "identity"})
    with fastsimdjson.open_url(request) as response:
        assert fastsimdjson.count_many(response) == 20000


def test_open_url_errors(server):
    url = route(server, "/brotli.ndjson", b"xx", "br")
    with pytest.raises(ValueError, match="Content-Encoding"):
        fastsimdjson.open_url(url)
    with pytest.raises(urllib.error.HTTPError):
        fastsimdjson.open_url(server + "/missing")


def test_load_url_fields(server):
    url = route(server, "/fields.json", gzip.compress(RAW), "gzip")
    assert fastsimdjson.load_url(url, fields="/b/c") == "é"
    assert fastsimdjson.load_url(url, fields=["/a/2", "/z"], default=0) == ("x", 0)
    assert fastsimdjson.load_url(url, fields=None) == DOC
    assert fastsimdjson.load_url(url, type=dict) == DOC
    SEEN.pop("/fields.json")
    # Bad options are errors before the download.
    with pytest.raises(TypeError, match="default requires fields"):
        fastsimdjson.load_url(url, default=1)
    with pytest.raises(ValueError, match="type cannot be combined"):
        fastsimdjson.load_url(url, fields="/a", type=dict)
    with pytest.raises(ValueError):
        fastsimdjson.load_url(url, fields="a")
    assert "/fields.json" not in SEEN
