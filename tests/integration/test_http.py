#!/usr/bin/env python3
"""Integration tests for mini-httpd (standard library only).

Runs the real server binary on an ephemeral port against a temporary document
root and talks raw HTTP/1.1 over sockets. Set MINI_HTTPD_BIN to test another
binary (for example the sanitizer build).
"""

import hashlib
import os
import random
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BIN = os.path.abspath(os.environ.get("MINI_HTTPD_BIN", os.path.join(ROOT, "mini-httpd")))

SERVER_VERSION = "mini-httpd/1.0.0"
IMF_RE = re.compile(
    r"^(Mon|Tue|Wed|Thu|Fri|Sat|Sun), (\d{2}) "
    r"(Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec) "
    r"(\d{4}) (\d{2}):(\d{2}):(\d{2}) GMT$"
)
MONTHS = ["Jan", "Feb", "Mar", "Apr", "May", "Jun",
          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"]
DAYS = ["Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"]


def parse_imf(s):
    """Validate an IMF-fixdate strictly and return its Unix timestamp."""
    import calendar
    import datetime
    m = IMF_RE.match(s)
    if not m:
        raise AssertionError("not an IMF-fixdate: %r" % (s,))
    day_name, dd, mon, yyyy, hh, mm, ss = m.groups()
    dt = datetime.datetime(int(yyyy), MONTHS.index(mon) + 1, int(dd),
                           int(hh), int(mm), int(ss),
                           tzinfo=datetime.timezone.utc)
    if DAYS[dt.weekday()] != day_name:
        raise AssertionError("weekday mismatch in date: %r" % (s,))
    ts = calendar.timegm((int(yyyy), MONTHS.index(mon) + 1, int(dd),
                          int(hh), int(mm), int(ss), 0, 0, 0))
    return ts


def format_imf(ts):
    import datetime
    dt = datetime.datetime.fromtimestamp(ts, tz=datetime.timezone.utc)
    return (f"{DAYS[dt.weekday()]}, {dt.day:02d} {MONTHS[dt.month - 1]} "
            f"{dt.year:04d} {dt.hour:02d}:{dt.minute:02d}:{dt.second:02d} GMT")


class Server:
    def __init__(self, docroot, args=(), wait=True, timeout=10.0):
        cmd = [BIN, "--root", docroot, "--port", "0"] + list(args)
        self.cmd = cmd
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True,
                                     bufsize=1, errors="replace")
        self.lines = []
        self.port = None
        self._lock = threading.Lock()
        self._ready = threading.Event()
        self.reader = threading.Thread(target=self._read_stderr, daemon=True)
        self.reader.start()
        if wait and not self._ready.wait(timeout):
            self.proc.kill()
            raise RuntimeError("server did not start: %s" % self.log())
        if wait and self.port is None:
            self.proc.wait(timeout=5)
            raise RuntimeError("server exited early: %s" % self.log())

    def _read_stderr(self):
        try:
            for line in self.proc.stderr:
                with self._lock:
                    self.lines.append(line)
                m = re.search(r"listening on .*:(\d+) \(threads=", line)
                if m and self.port is None:
                    self.port = int(m.group(1))
                    self._ready.set()
        finally:
            self._ready.set()

    def log(self):
        self.reader.join(timeout=1)
        with self._lock:
            return "".join(self.lines)

    def stop(self, sig=signal.SIGTERM, timeout=10.0):
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
        rc = self.proc.wait(timeout=timeout)
        self.reader.join(timeout=2)
        return rc

    def cleanup(self):
        if self.proc.poll() is None:
            self.proc.kill()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                pass
        self.reader.join(timeout=1)
        for stream in (self.proc.stdout, self.proc.stderr):
            try:
                if stream:
                    stream.close()
            except OSError:
                pass


class Response:
    def __init__(self, version, status, reason, headers, raw_headers, body):
        self.version = version
        self.status = status
        self.reason = reason
        self.headers = headers
        self.raw_headers = raw_headers
        self.body = body

    def header(self, name, default=None):
        vals = self.headers.get(name.lower())
        if not vals:
            return default
        return vals[0]

    def header_all(self, name):
        return self.headers.get(name.lower(), [])


def split_head(data):
    idx = data.find(b"\r\n\r\n")
    if idx < 0:
        raise AssertionError("incomplete response head: %r" % (data[:200],))
    head = data[:idx].decode("latin1")
    lines = head.split("\r\n")
    parts = lines[0].split(" ", 2)
    if len(parts) < 2:
        raise AssertionError("bad status line: %r" % (lines[0],))
    version = parts[0]
    status = int(parts[1])
    reason = parts[2] if len(parts) > 2 else ""
    headers = {}
    raw_headers = []
    for line in lines[1:]:
        if ":" not in line:
            raise AssertionError("bad header line: %r" % (line,))
        name, value = line.split(":", 1)
        value = value.strip(" \t")
        raw_headers.append((name, value))
        headers.setdefault(name.lower(), []).append(value)
    return version, status, reason, headers, raw_headers, idx + 4


class Conn:
    """Persistent raw HTTP connection with buffered response parsing."""

    def __init__(self, port, timeout=5.0):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""

    def send(self, data):
        self.sock.sendall(data)

    def _fill(self):
        chunk = self.sock.recv(65536)
        if not chunk:
            return False
        self.buf += chunk
        return True

    def read_response(self, method="GET", timeout=None):
        if timeout is not None:
            self.sock.settimeout(timeout)
        while b"\r\n\r\n" not in self.buf:
            if not self._fill():
                raise ConnectionError("EOF before response headers; got %r" % (self.buf,))
        version, status, reason, headers, raw, body_start = split_head(self.buf)
        self.buf = self.buf[body_start:]
        if method == "HEAD" or status in (204, 304) or 100 <= status < 200:
            need = 0
            body = b""
        else:
            cls = headers.get("content-length")
            if cls is None:
                # Read until close.
                while self._fill():
                    pass
                body = self.buf
                self.buf = b""
                return Response(version, status, reason, headers, raw, body)
            need = int(cls[0])
            body = b""
        while len(self.buf) < need:
            if not self._fill():
                raise ConnectionError("EOF in body: want %d got %d" % (need, len(self.buf)))
        body = self.buf[:need]
        self.buf = self.buf[need:]
        return Response(version, status, reason, headers, raw, body)

    def expect_eof(self, timeout=3.0):
        """Wait for EOF and return any unexpected extra bytes."""
        self.sock.settimeout(timeout)
        extra = self.buf
        self.buf = b""
        while True:
            try:
                chunk = self.sock.recv(4096)
            except ConnectionResetError:
                break
            if not chunk:
                break
            extra += chunk
        return extra

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def build_request(method="GET", target="/", version="HTTP/1.1",
                  host="127.0.0.1", headers=(), body=None, close=False):
    lines = [f"{method} {target} {version}"]
    if host is not None:
        lines.append(f"Host: {host}")
    if close:
        lines.append("Connection: close")
    for k, v in headers:
        lines.append(f"{k}: {v}")
    if body is not None and not any(k.lower() == "content-length" for k, _ in headers):
        lines.append(f"Content-Length: {len(body)}")
    head = ("\r\n".join(lines) + "\r\n\r\n").encode("latin1")
    if body:
        head += body
    return head


def send_raw(port, raw, method="GET", timeout=5.0, expect_close=False):
    c = Conn(port, timeout)
    try:
        c.send(raw)
        resp = c.read_response(method=method, timeout=timeout)
        if expect_close:
            extra = c.expect_eof(timeout=timeout)
            if extra:
                raise AssertionError("unexpected extra bytes after response: %r" % (extra[:100],))
        return resp
    finally:
        c.close()


def fetch(port, target, method="GET", headers=(), body=None, close=True,
          host="127.0.0.1", version="HTTP/1.1", timeout=5.0):
    raw = build_request(method=method, target=target, version=version,
                        host=host, headers=headers, body=body, close=close)
    return send_raw(port, raw, method=method, timeout=timeout,
                    expect_close=close)


class ResponseChecks:
    def assertCommonHeaders(self, resp, status=None):
        if status is not None:
            self.assertEqual(resp.status, status, resp.body[:200])
        self.assertEqual(resp.version, "HTTP/1.1")
        self.assertEqual(resp.header("server"), SERVER_VERSION)
        self.assertIsNotNone(resp.header("date"))
        ts = parse_imf(resp.header("date"))
        self.assertLess(abs(ts - time.time()), 10)
        self.assertIn(resp.header("connection"), ("keep-alive", "close"))


# ---------------------------------------------------------------------------
# Main server test suite
# ---------------------------------------------------------------------------


class HttpServerTests(unittest.TestCase, ResponseChecks):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="mini-httpd-test-")
        cls.root = os.path.join(cls.tmp, "www")
        cls.outside = os.path.join(cls.tmp, "outside")
        os.makedirs(os.path.join(cls.root, "sub"))
        os.makedirs(os.path.join(cls.root, "noindex"))
        os.makedirs(os.path.join(cls.root, "empty_dir"))
        os.makedirs(cls.outside)

        def write(rel, data):
            path = os.path.join(cls.root, rel)
            with open(path, "wb") as f:
                f.write(data)
            return path

        cls.index_body = b"<h1>Hello mini-httpd</h1>\n"
        write("index.html", cls.index_body)
        write("sub/index.html", b"sub index\n")
        write("noindex/keep.txt", b"no index here\n")
        write("empty.txt", b"")
        write("hello world.txt", b"space name\n")
        write("hash#name.txt", b"hash name\n")
        cls.range_body = bytes(range(100))
        write("data.bin", cls.range_body)
        write("data.json", b'{"ok": true}\n')
        rng = random.Random(1234567)
        cls.binary_body = rng.randbytes(1_300_001)
        cls.binary_sha = hashlib.sha256(cls.binary_body).hexdigest()
        write("binary.bin", cls.binary_body)
        cls.cond_body = b"conditional content\n"
        write("cond.txt", cls.cond_body)
        write("mut.txt", b"one\n")

        cls.mime_map = [
            ("page.htm", "text/html"),
            ("style.css", "text/css"),
            ("app.js", "text/javascript"),
            ("mod.mjs", "text/javascript"),
            ("data.json", "application/json"),
            ("note.txt", "text/plain"),
            ("readme.md", "text/markdown"),
            ("feed.xml", "application/xml"),
            ("logo.svg", "image/svg+xml"),
            ("img.png", "image/png"),
            ("photo.jpg", "image/jpeg"),
            ("photo2.jpeg", "image/jpeg"),
            ("anim.gif", "image/gif"),
            ("pic.webp", "image/webp"),
            ("favicon.ico", "image/x-icon"),
            ("font.woff", "font/woff"),
            ("font.woff2", "font/woff2"),
            ("app.wasm", "application/wasm"),
            ("doc.pdf", "application/pdf"),
            ("archive.zip", "application/zip"),
            ("clip.mp4", "video/mp4"),
            ("song.mp3", "audio/mpeg"),
            ("clip.ogg", "audio/ogg"),
            ("mystery.xyzzy", "application/octet-stream"),
        ]
        for name, _ in cls.mime_map:
            write(name, b"mime test\n")

        # Symlinks: one escaping the root, one internal. Both must be refused
        # because every lookup uses O_NOFOLLOW.
        with open(os.path.join(cls.outside, "secret.txt"), "wb") as f:
            f.write(b"TOP SECRET OUTSIDE\n")
        os.symlink(os.path.join(cls.outside, "secret.txt"),
                   os.path.join(cls.root, "link_out.txt"))
        os.symlink(cls.outside, os.path.join(cls.root, "link_dir"))
        os.symlink(os.path.join(cls.root, "index.html"),
                   os.path.join(cls.root, "link_inside.html"))
        os.mkfifo(os.path.join(cls.root, "fifo"))

        cls.main = Server(cls.root, ["--threads", "4", "--header-timeout", "5",
                                     "--keepalive-timeout", "5"])
        cls.timeout_srv = Server(cls.root, ["--threads", "2",
                                            "--header-timeout", "0.6",
                                            "--keepalive-timeout", "0.5"])
        cls.limit_srv = Server(cls.root, ["--threads", "2", "--max-conns", "2",
                                          "--header-timeout", "5",
                                          "--keepalive-timeout", "5"])
        cls.load_srv = Server(cls.root, ["--threads", "4",
                                         "--keepalive-timeout", "15",
                                         "--header-timeout", "15",
                                         "--max-conns", "1024"])

    @classmethod
    def tearDownClass(cls):
        for srv in (cls.main, cls.timeout_srv, cls.limit_srv, cls.load_srv):
            try:
                rc = srv.stop()
                if rc != 0:
                    print("\nserver exited with rc=%s\n%s" % (rc, srv.log()),
                          file=sys.stderr)
            finally:
                srv.cleanup()
        shutil.rmtree(cls.tmp, ignore_errors=True)

    # -- basic responses ---------------------------------------------------

    def test_200_headers_and_body(self):
        p = self.main.port
        r = fetch(p, "/index.html")
        self.assertCommonHeaders(r, 200)
        self.assertEqual(r.reason, "OK")
        self.assertEqual(r.body, self.index_body)
        self.assertEqual(r.header("content-type"), "text/html")
        self.assertEqual(r.header("content-length"), str(len(self.index_body)))
        self.assertEqual(r.header("accept-ranges"), "bytes")
        self.assertEqual(r.header("connection"), "close")
        self.assertRegex(r.header("etag"), r'^"[0-9a-f]+-[0-9a-f]+-[0-9a-f]+"$')
        lm = parse_imf(r.header("last-modified"))
        st = os.stat(os.path.join(self.root, "index.html"))
        self.assertEqual(lm, int(st.st_mtime))
        self.assertEqual(r.header_all("content-length"), [str(len(self.index_body))])

    def test_mime_types(self):
        p = self.main.port
        for name, expected in self.mime_map:
            with self.subTest(name=name):
                r = fetch(p, "/" + name)
                self.assertCommonHeaders(r, 200)
                self.assertEqual(r.header("content-type"), expected)
                self.assertEqual(r.body, b"mime test\n")

    def test_binary_integrity(self):
        p = self.main.port
        r = fetch(p, "/binary.bin", timeout=15.0)
        self.assertCommonHeaders(r, 200)
        self.assertEqual(r.header("content-type"), "application/octet-stream")
        self.assertEqual(int(r.header("content-length")), len(self.binary_body))
        self.assertEqual(len(r.body), len(self.binary_body))
        self.assertEqual(hashlib.sha256(r.body).hexdigest(), self.binary_sha)
        self.assertEqual(r.body, self.binary_body)

    def test_head(self):
        p = self.main.port
        g = fetch(p, "/index.html")
        r = fetch(p, "/index.html", method="HEAD")
        self.assertCommonHeaders(r, 200)
        self.assertEqual(r.body, b"")
        self.assertEqual(r.header("content-length"), g.header("content-length"))
        self.assertEqual(r.header("content-type"), "text/html")
        self.assertEqual(r.header("etag"), g.header("etag"))
        self.assertEqual(r.header("last-modified"), g.header("last-modified"))

        r = fetch(p, "/missing", method="HEAD")
        self.assertCommonHeaders(r, 404)
        self.assertEqual(r.body, b"")
        self.assertGreater(int(r.header("content-length")), 0)

        r = fetch(p, "/data.bin", method="HEAD",
                  headers=[("Range", "bytes=0-9")])
        self.assertCommonHeaders(r, 206)
        self.assertEqual(r.body, b"")
        self.assertEqual(r.header("content-length"), "10")
        self.assertEqual(r.header("content-range"), "bytes 0-9/100")

        r = fetch(p, "/data.bin", method="HEAD",
                  headers=[("Range", "bytes=500-600")])
        self.assertCommonHeaders(r, 416)
        self.assertEqual(r.body, b"")
        self.assertGreater(int(r.header("content-length")), 0)
        self.assertEqual(r.header("content-range"), "bytes */100")

    def test_methods_405(self):
        p = self.main.port
        for method in ("POST", "PUT", "DELETE", "PATCH", "OPTIONS", "TRACE",
                       "get", "FOO"):
            with self.subTest(method=method):
                r = fetch(p, "/index.html", method=method)
                self.assertCommonHeaders(r, 405)
                self.assertEqual(r.header("allow"), "GET, HEAD")
                self.assertEqual(r.body, b"405 Method Not Allowed\n")
                self.assertEqual(r.header("connection"), "close")
        # POST with a body: body is drained, 405 answered, connection closed.
        r = fetch(p, "/index.html", method="POST", body=b"hello")
        self.assertEqual(r.status, 405)
        self.assertEqual(r.header("allow"), "GET, HEAD")
        # Non-origin-form targets are still 405 for non-GET/HEAD methods.
        for raw in (b"OPTIONS * HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
                    b"CONNECT example.com:443 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"):
            with self.subTest(raw=raw):
                r = send_raw(p, raw)
                self.assertEqual(r.status, 405)
                self.assertEqual(r.header("allow"), "GET, HEAD")

    def test_not_found_and_query(self):
        p = self.main.port
        r = fetch(p, "/missing")
        self.assertCommonHeaders(r, 404)
        self.assertEqual(r.body, b"404 Not Found\n")
        r = fetch(p, "/missing?x=1")
        self.assertEqual(r.status, 404)
        r = fetch(p, "/index.html?x=1&y=2")
        self.assertCommonHeaders(r, 200)
        self.assertEqual(r.body, self.index_body)
        r = fetch(p, "/%69ndex.html")
        self.assertEqual(r.status, 200)
        r = fetch(p, "/hello%20world.txt")
        self.assertEqual((r.status, r.body), (200, b"space name\n"))
        r = fetch(p, "/hash%23name.txt")
        self.assertEqual((r.status, r.body), (200, b"hash name\n"))
        # absolute-form request-targets are accepted for GET/HEAD.
        for raw in (
            b"GET http://example.com/index.html HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n",
            b"GET http://example.com/sub?x=1 HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n",
            b"HEAD http://example.com/ HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n",
        ):
            with self.subTest(raw=raw):
                r = send_raw(p, raw, method="HEAD" if raw.startswith(b"HEAD") else "GET")
                self.assertEqual(r.header("server"), SERVER_VERSION)
                if b"/sub" in raw:
                    self.assertEqual((r.status, r.header("location")), (301, "/sub/?x=1"))
                else:
                    self.assertIn(r.status, (200,))

    def test_directory_redirect_and_index(self):
        p = self.main.port
        r = fetch(p, "/sub")
        self.assertCommonHeaders(r, 301)
        self.assertEqual(r.header("location"), "/sub/")
        self.assertEqual(r.header("content-type"), "text/plain; charset=utf-8")
        self.assertGreater(len(r.body), 0)

        r = fetch(p, "/sub", method="HEAD")
        self.assertEqual(r.status, 301)
        self.assertEqual(r.header("location"), "/sub/")
        self.assertEqual(r.body, b"")

        r = fetch(p, "/sub?x=1&y=2")
        self.assertEqual(r.status, 301)
        self.assertEqual(r.header("location"), "/sub/?x=1&y=2")

        for path in ("/sub/", "/sub/index.html", "/"):
            r = fetch(p, path)
            self.assertCommonHeaders(r, 200)
        r = fetch(p, "/sub/")
        self.assertEqual(r.body, b"sub index\n")
        r = fetch(p, "/")
        self.assertEqual(r.body, self.index_body)
        self.assertEqual(r.header("content-type"), "text/html")
        r = fetch(p, "/sub/")
        self.assertEqual(r.header("content-type"), "text/html")
        r = fetch(p, "/", method="HEAD")
        self.assertEqual(r.header("content-type"), "text/html")

        self.assertEqual(fetch(p, "/noindex").status, 301)
        self.assertEqual(fetch(p, "/noindex/").status, 403)
        self.assertEqual(fetch(p, "/empty_dir/").status, 403)
        self.assertEqual(fetch(p, "/index.html/").status, 404)
        # Dots that stay inside the root are normalized away.
        self.assertEqual(fetch(p, "/sub/.").status, 200)
        self.assertEqual(fetch(p, "/sub/.").body, b"sub index\n")
        r = fetch(p, "/sub/..")
        self.assertEqual((r.status, r.body), (200, self.index_body))
        r = fetch(p, "/sub/../sub/index.html")
        self.assertEqual((r.status, r.body), (200, b"sub index\n"))

    def test_http10_semantics(self):
        p = self.main.port
        raw = b"GET /index.html HTTP/1.0\r\n\r\n"
        r = send_raw(p, raw, expect_close=True)
        self.assertCommonHeaders(r, 200)
        self.assertEqual(r.header("connection"), "close")
        self.assertEqual(r.body, self.index_body)

        raw = b"GET /index.html HTTP/1.0\r\nConnection: keep-alive\r\n\r\n"
        c = Conn(p)
        try:
            c.send(raw)
            r = c.read_response()
            self.assertEqual(r.status, 200)
            self.assertEqual(r.header("connection"), "keep-alive")
            c.send(b"GET /missing HTTP/1.0\r\nHost: x\r\nConnection: close\r\n\r\n")
            r = c.read_response()
            self.assertEqual(r.status, 404)
            self.assertEqual(r.header("connection"), "close")
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

    def test_keepalive_http11(self):
        p = self.main.port
        c = Conn(p)
        try:
            c.send(build_request("GET", "/index.html"))
            r = c.read_response()
            self.assertEqual(r.status, 200)
            self.assertEqual(r.header("connection"), "keep-alive")
            self.assertEqual(r.body, self.index_body)

            c.send(build_request("GET", "/data.bin",
                                 headers=[("Range", "bytes=0-3")]))
            r = c.read_response()
            self.assertEqual(r.status, 206)
            self.assertEqual(r.body, self.range_body[0:4])
            self.assertEqual(r.header("connection"), "keep-alive")

            c.send(build_request("GET", "/missing"))
            r = c.read_response()
            self.assertEqual(r.status, 404)
            self.assertEqual(r.header("connection"), "keep-alive")

            c.send(build_request("GET", "/index.html", close=True))
            r = c.read_response()
            self.assertEqual(r.status, 200)
            self.assertEqual(r.header("connection"), "close")
            self.assertEqual(c.expect_eof(), b"")
            self.assertEqual(c.buf, b"")
        finally:
            c.close()

    def test_keepalive_across_errors_and_redirects(self):
        p = self.main.port
        c = Conn(p)
        try:
            steps = [
                (build_request("GET", "/missing"), "GET", 404),
                (build_request("GET", "/sub"), "GET", 301),
                (build_request("GET", "/noindex/"), "GET", 403),
                (build_request("GET", "/data.bin",
                               headers=[("Range", "bytes=500-")]), "GET", 416),
                (build_request("GET", "/index.html", close=True), "GET", 200),
            ]
            for raw, method, status in steps:
                c.send(raw)
                r = c.read_response(method=method)
                self.assertEqual(r.status, status)
                self.assertEqual(r.header("server"), SERVER_VERSION)
                expected_conn = "close" if status == 200 else "keep-alive"
                self.assertEqual(r.header("connection"), expected_conn)
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

    def test_pipelining(self):
        p = self.main.port
        c = Conn(p)
        try:
            batch = (
                build_request("GET", "/index.html") +
                build_request("GET", "/missing") +
                build_request("HEAD", "/data.bin") +
                build_request("GET", "/data.bin",
                              headers=[("Range", "bytes=10-12")]) +
                build_request("GET", "/index.html", close=True)
            )
            c.send(batch)
            r1 = c.read_response("GET")
            r2 = c.read_response("GET")
            r3 = c.read_response("HEAD")
            r4 = c.read_response("GET")
            r5 = c.read_response("GET")
            self.assertEqual(r1.status, 200)
            self.assertEqual(r1.body, self.index_body)
            self.assertEqual(r2.status, 404)
            self.assertEqual(r2.body, b"404 Not Found\n")
            self.assertEqual(r3.status, 200)
            self.assertEqual(r3.body, b"")
            self.assertEqual(r3.header("content-length"), "100")
            self.assertEqual(r4.status, 206)
            self.assertEqual(r4.body, self.range_body[10:13])
            self.assertEqual(r5.status, 200)
            self.assertEqual(r5.header("connection"), "close")
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

    def test_pipelining_with_half_close(self):
        p = self.main.port
        c = Conn(p)
        try:
            batch = (
                build_request("GET", "/index.html") +
                build_request("GET", "/missing") +
                build_request("GET", "/sub/")
            )
            c.send(batch)
            c.sock.shutdown(socket.SHUT_WR)
            self.assertEqual(c.read_response().status, 200)
            self.assertEqual(c.read_response().status, 404)
            r = c.read_response()
            self.assertEqual((r.status, r.body), (200, b"sub index\n"))
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

    def test_get_with_body_and_pipelined_next(self):
        p = self.main.port
        c = Conn(p)
        try:
            batch = (
                b"GET /index.html HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\n"
                b"hello"
                b"GET /missing HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"
            )
            c.send(batch)
            r = c.read_response()
            self.assertEqual((r.status, r.body), (200, self.index_body))
            self.assertEqual(r.header("connection"), "keep-alive")
            r = c.read_response()
            self.assertEqual(r.status, 404)
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

    def test_large_request_body_drained(self):
        p = self.main.port
        c = Conn(p, timeout=10.0)
        try:
            body = b"x" * 200_000
            batch = (b"GET /index.html HTTP/1.1\r\nHost: x\r\n"
                     b"Content-Length: 200000\r\n\r\n" + body +
                     build_request("GET", "/missing", close=True))
            c.send(batch)
            r = c.read_response()
            self.assertEqual((r.status, r.body), (200, self.index_body))
            r = c.read_response()
            self.assertEqual(r.status, 404)
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

    def test_request_split_across_reads(self):
        p = self.main.port
        c = Conn(p)
        try:
            raw = build_request("GET", "/hello%20world.txt", close=True)
            for i in range(0, len(raw), 3):
                c.send(raw[i:i + 3])
                time.sleep(0.002)
            r = c.read_response()
            self.assertEqual((r.status, r.body), (200, b"space name\n"))
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

    def test_client_half_close_before_full_request(self):
        p = self.main.port
        c = Conn(p)
        try:
            c.send(b"GET / HT")
            c.sock.shutdown(socket.SHUT_WR)
            r = c.read_response()
            self.assertEqual(r.status, 400)
            self.assertEqual(r.header("connection"), "close")
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

    def test_connection_header_handling(self):
        p = self.main.port
        # Case-insensitive field name and token, mixed with unknown tokens.
        c = Conn(p)
        try:
            c.send(b"GET /index.html HTTP/1.1\r\nhOsT: x\r\n"
                   b"cOnNeCtIoN: foo, Keep-Alive\r\n\r\n")
            r = c.read_response()
            self.assertEqual(r.status, 200)
            self.assertEqual(r.header("connection"), "keep-alive")
            # close anywhere in the token list wins.
            c.send(b"GET /index.html HTTP/1.1\r\nHost: x\r\n"
                   b"Connection: keep-alive, close\r\n\r\n")
            r = c.read_response()
            self.assertEqual(r.status, 200)
            self.assertEqual(r.header("connection"), "close")
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

    def test_host_validation(self):
        p = self.main.port
        self.assertEqual(fetch(p, "/index.html", host=None).status, 400)
        self.assertEqual(fetch(p, "/index.html", host="").status, 400)
        self.assertEqual(fetch(p, "/index.html", host="a b").status, 400)
        self.assertEqual(fetch(p, "/index.html", host="a/b").status, 400)
        raw = (b"GET /index.html HTTP/1.1\r\nHost: a\r\nHost: b\r\n"
               b"Connection: close\r\n\r\n")
        self.assertEqual(send_raw(p, raw).status, 400)
        # Valid host forms and ignored unknown headers.
        for host in ("example.com", "127.0.0.1:8080", "[::1]:8080"):
            r = fetch(p, "/index.html", host=host)
            self.assertEqual(r.status, 200, host)
        r = fetch(p, "/index.html", headers=[
            ("User-Agent", "x"), ("Accept", "*/*"), ("X-Forwarded-For", "1.2.3.4"),
            ("Cookie", "a=b"), ("Accept-Encoding", "identity"),
        ])
        self.assertEqual(r.status, 200)

    def test_malformed_requests(self):
        p = self.main.port
        cases = [
            (b"GARBAGE\r\n\r\n", 400),
            (b"GET / HTTP/1.1\r\nBadHeader\r\nHost: x\r\n\r\n", 400),
            (b"GET / HTTP/1.1\r\nHost: x\r\nBad Header: y\r\n\r\n", 400),
            (b"GET / HTTP/1.1\r\nHost: x\r\nBad : y\r\n\r\n", 400),
            (b"GET / HTTP/1.1\r\nHost: x\r\nX: y\x00z\r\n\r\n", 400),
            (b"GET / HTTP/1.1\nHost: x\n\n", 400),
            (b"GET / HTTP/1.1\r\nHost: x\n\r\n", 400),
            (b"GET / HTTP/1.1\r\nHost: x\rX: y\r\n\r\n", 400),
            (b"GET / HTTP/1.1\r\nHost: x\r\nX: a\x01b\r\n\r\n", 400),
            (b"GET / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\n"
             b"Transfer-Encoding: chunked\r\n\r\n", 400),
            (b"GET / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\n"
             b"Content-Length: 2\r\n\r\n", 400),
            (b"GET / HTTP/1.1\r\nHost: x\r\nContent-Length: abc\r\n\r\n", 400),
            (b"GET  / HTTP/1.1\r\nHost: x\r\n\r\n", 400),
            (b"GET / HTTP/1.1 extra\r\nHost: x\r\n\r\n", 400),
            (b"GET / HTTP/1\r\nHost: x\r\n\r\n", 400),
            (b"GET / http/1.1\r\nHost: x\r\n\r\n", 400),
            (b"GET\t/ HTTP/1.1\r\nHost: x\r\n\r\n", 400),
            (b"G@T / HTTP/1.1\r\nHost: x\r\n\r\n", 400),
            (b"GET foo HTTP/1.1\r\nHost: x\r\n\r\n", 400),
            (b"GET http:// HTTP/1.1\r\nHost: x\r\n\r\n", 400),
            (b"GET http:///index.html HTTP/1.1\r\nHost: x\r\n\r\n", 400),
            (b"GET /index.html#frag HTTP/1.1\r\nHost: x\r\n\r\n", 400),
            (b"GET ftp://example.com/ HTTP/1.1\r\nHost: x\r\n\r\n", 400),
            (b"GET / HTTP/2.0\r\nHost: x\r\n\r\n", 505),
            (b"GET / HTTP/1.2\r\nHost: x\r\n\r\n", 505),
            (b"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n", 501),
        ]
        for raw, want in cases:
            with self.subTest(raw=raw[:60]):
                r = send_raw(p, raw)
                self.assertEqual(r.status, want, r.body)
                self.assertEqual(r.header("server"), SERVER_VERSION)
                self.assertEqual(r.header("connection"), "close")
        # The server is still healthy afterwards.
        self.assertEqual(fetch(p, "/index.html").status, 200)

    def test_oversized_requests(self):
        p = self.main.port
        # Header block larger than 16 KiB.
        raw = (b"GET /index.html HTTP/1.1\r\nHost: x\r\nX-Big: " +
               b"a" * 17000 + b"\r\n\r\n")
        r = send_raw(p, raw)
        self.assertEqual(r.status, 431)
        self.assertEqual(r.header("connection"), "close")

        # Oversized header stream rejected before the terminator arrives.
        c = Conn(p)
        try:
            c.send(b"GET /index.html HTTP/1.1\r\nHost: x\r\nX-Big: " + b"a" * 17000)
            r = c.read_response()
            self.assertEqual(r.status, 431)
        finally:
            c.close()

        # Request line / URI too long.
        raw = b"GET /" + b"a" * 9000 + b" HTTP/1.1\r\nHost: x\r\n\r\n"
        r = send_raw(p, raw)
        self.assertEqual(r.status, 414)
        self.assertEqual(r.header("connection"), "close")

        # Too many header fields.
        raw = (b"GET /index.html HTTP/1.1\r\nHost: x\r\n" +
               b"".join(b"X-H-%d: v\r\n" % i for i in range(101)) + b"\r\n")
        r = send_raw(p, raw)
        self.assertEqual(r.status, 431)

        # Declared body over the 1 MiB drain limit.
        raw = (b"GET /index.html HTTP/1.1\r\nHost: x\r\n"
               b"Content-Length: 99999999\r\n\r\n")
        r = send_raw(p, raw)
        self.assertEqual(r.status, 413)
        self.assertEqual(r.header("connection"), "close")
        self.assertEqual(fetch(p, "/index.html").status, 200)

    def test_traversal_and_security(self):
        p = self.main.port
        cases = [
            ("/../etc/passwd", 403),
            ("/%2e%2e/%2e%2e/etc/passwd", 403),
            ("/%2e%2e%2fetc%2fpasswd", 400),
            ("/..%2f..%2fetc/passwd", 400),
            ("/sub/../../outside_secret.txt", 403),
            ("/sub/%2e%2e%2f..%2fetc/passwd", 400),
            ("/..%5c..%5cetc/passwd", 400),
            ("/foo\\..\\..\\etc", 400),
            ("/index.html%00.txt", 400),
            ("/%00", 400),
            ("/%ZZ", 400),
            ("/%", 400),
            ("/%2", 400),
            ("/a%2fb", 400),
            ("/a%2Fb", 400),
            ("/a%5cb", 400),
            ("/./../etc/passwd", 403),
            ("/..", 403),
            ("/../../../../../../etc/passwd", 403),
            ("/%2e%2e", 403),
            ("/etc/passwd", 404),
            ("//etc/passwd", 404),
            ("/....//etc/passwd", 404),
            ("/link_out.txt", 403),
            ("/link_dir/secret.txt", 403),
            ("/link_dir/", 403),
            ("/link_inside.html", 403),
            ("/fifo", 403),
            ("/sub/%2e%2e", 200),
        ]
        for target, want in cases:
            with self.subTest(target=target):
                r = fetch(p, target, timeout=3.0)
                self.assertEqual(r.status, want, r.body)
                self.assertNotIn(b"root:", r.body)
                self.assertNotIn(b"TOP SECRET", r.body)
        # Raw NUL and control bytes in the target.
        raw = b"GET /index.html\x00.txt HTTP/1.1\r\nHost: x\r\n\r\n"
        self.assertEqual(send_raw(p, raw).status, 400)
        raw = b"GET /a\x01b HTTP/1.1\r\nHost: x\r\n\r\n"
        self.assertEqual(send_raw(p, raw).status, 400)
        # Legitimate '..' that remains inside the root still works.
        r = fetch(p, "/sub/../index.html")
        self.assertEqual((r.status, r.body), (200, self.index_body))

    def test_range_requests(self):
        p = self.main.port
        data = self.range_body

        def get_range(value, method="GET"):
            return fetch(p, "/data.bin", method=method,
                         headers=[("Range", value)])

        cases = [
            ("bytes=0-9", 206, "bytes 0-9/100", data[0:10]),
            ("bytes=90-", 206, "bytes 90-99/100", data[90:]),
            ("bytes=-10", 206, "bytes 90-99/100", data[90:]),
            ("bytes=-200", 206, "bytes 0-99/100", data),
            ("bytes=50-1000", 206, "bytes 50-99/100", data[50:]),
            ("bytes=0-99", 206, "bytes 0-99/100", data),
            ("bytes=0-", 206, "bytes 0-99/100", data),
            ("bytes=0-0", 206, "bytes 0-0/100", data[0:1]),
            ("bytes=99-99", 206, "bytes 99-99/100", data[99:]),
            ("BYTES=5-6", 206, "bytes 5-6/100", data[5:7]),
        ]
        for value, status, crange, body in cases:
            with self.subTest(value=value):
                r = get_range(value)
                self.assertCommonHeaders(r, status)
                self.assertEqual(r.header("content-range"), crange)
                self.assertEqual(r.header("accept-ranges"), "bytes")
                self.assertEqual(r.header("content-type"), "application/octet-stream")
                self.assertEqual(r.header("content-length"), str(len(body)))
                self.assertEqual(r.body, body)

        for value in ("bytes=100-", "bytes=100-200", "bytes=-0", "bytes=500-600"):
            with self.subTest(value=value):
                r = get_range(value)
                self.assertCommonHeaders(r, 416)
                self.assertEqual(r.header("content-range"), "bytes */100")
                self.assertEqual(r.body, b"416 Range Not Satisfiable\n")

        # Zero-byte representation: any range is unsatisfiable.
        r = fetch(p, "/empty.txt", headers=[("Range", "bytes=0-")])
        self.assertEqual(r.status, 416)
        self.assertEqual(r.header("content-range"), "bytes */0")
        r = fetch(p, "/empty.txt")
        self.assertEqual((r.status, r.body), (200, b""))
        self.assertEqual(r.header("content-length"), "0")

        # Syntactically invalid or multi-range requests are ignored -> 200.
        for value in ("bytes=abc", "bytes=10-5", "bytes=", "items=0-5",
                      "bytes=0-5,10-15", "bytes=0-5, 10-15", "bytes=-",
                      "bytes=5", "bytes=+1-2", "bytes=0 - 5"):
            with self.subTest(ignored=value):
                r = get_range(value)
                self.assertCommonHeaders(r, 200)
                self.assertEqual(r.header("content-length"), "100")
                self.assertIsNone(r.header("content-range"))
                self.assertEqual(r.body, data)

        # Duplicate Range headers are ignored.
        r = fetch(p, "/data.bin", headers=[("Range", "bytes=0-1"),
                                           ("Range", "bytes=2-3")])
        self.assertEqual(r.status, 200)
        self.assertEqual(r.body, data)

        # Range on a missing resource is still a 404.
        r = fetch(p, "/missing", headers=[("Range", "bytes=0-1")])
        self.assertEqual(r.status, 404)

    def test_conditional_requests(self):
        p = self.main.port
        r = fetch(p, "/cond.txt")
        self.assertEqual((r.status, r.body), (200, self.cond_body))
        etag = r.header("etag")
        lastmod = r.header("last-modified")
        self.assertIsNotNone(etag)
        parse_imf(lastmod)
        lm_ts = parse_imf(lastmod)

        # Same representation gives the same validators.
        r = fetch(p, "/cond.txt")
        self.assertEqual(r.header("etag"), etag)
        self.assertEqual(r.header("last-modified"), lastmod)

        def inm(value, method="GET"):
            return fetch(p, "/cond.txt", method=method,
                         headers=[("If-None-Match", value)])

        for value in (etag, "W/" + etag, '"nope", ' + etag, "*",
                      'W/"x", ' + etag):
            with self.subTest(inm=value):
                r = inm(value)
                self.assertEqual(r.status, 304)
                self.assertEqual(r.body, b"")
                self.assertEqual(r.header("etag"), etag)
                self.assertEqual(r.header("last-modified"), lastmod)
                self.assertEqual(r.header("server"), SERVER_VERSION)
                self.assertIsNotNone(r.header("date"))
                self.assertIsNone(r.header("content-length"))
                self.assertIsNone(r.header("content-type"))

        r = inm('"nope"')
        self.assertEqual((r.status, r.body), (200, self.cond_body))
        r = inm(etag, method="HEAD")
        self.assertEqual(r.status, 304)
        self.assertEqual(r.body, b"")

        def ims(value):
            return fetch(p, "/cond.txt", headers=[("If-Modified-Since", value)])

        r = ims(lastmod)
        self.assertEqual(r.status, 304)
        self.assertEqual(r.body, b"")
        r = ims(format_imf(lm_ts - 10))
        self.assertEqual((r.status, r.body), (200, self.cond_body))
        r = ims(format_imf(lm_ts + 3600))
        self.assertEqual(r.status, 304)
        r = ims("garbage")
        self.assertEqual((r.status, r.body), (200, self.cond_body))
        # If-None-Match takes precedence over If-Modified-Since.
        r = fetch(p, "/cond.txt", headers=[("If-None-Match", '"nope"'),
                                           ("If-Modified-Since", format_imf(lm_ts + 3600))])
        self.assertEqual(r.status, 200)
        r = fetch(p, "/cond.txt", headers=[("If-None-Match", etag),
                                           ("If-Modified-Since", format_imf(lm_ts - 10))])
        self.assertEqual(r.status, 304)

        # Keep-alive survives a 304.
        c = Conn(p)
        try:
            c.send(build_request("GET", "/cond.txt"))
            self.assertEqual(c.read_response().status, 200)
            c.send(build_request("GET", "/cond.txt",
                                 headers=[("If-None-Match", etag)]))
            r = c.read_response()
            self.assertEqual(r.status, 304)
            self.assertEqual(r.header("connection"), "keep-alive")
            c.send(build_request("GET", "/missing", close=True))
            self.assertEqual(c.read_response().status, 404)
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

        # Changing content and mtime changes the ETag.
        path = os.path.join(self.root, "mut.txt")
        r = fetch(p, "/mut.txt")
        etag1 = r.header("etag")
        self.assertEqual(r.body, b"one\n")
        st = os.stat(path)
        with open(path, "wb") as f:
            f.write(b"two\n")
        os.utime(path, (st.st_atime + 10, st.st_mtime + 10))
        r = fetch(p, "/mut.txt")
        etag2 = r.header("etag")
        self.assertEqual(r.body, b"two\n")
        self.assertNotEqual(etag1, etag2)
        r = fetch(p, "/mut.txt", headers=[("If-None-Match", etag1)])
        self.assertEqual((r.status, r.body), (200, b"two\n"))

    # -- timeouts ----------------------------------------------------------

    def test_keepalive_timeout(self):
        p = self.timeout_srv.port
        c = Conn(p)
        try:
            c.send(build_request("GET", "/index.html"))
            r = c.read_response()
            self.assertEqual(r.status, 200)
            self.assertEqual(r.header("connection"), "keep-alive")
            # A quick second request within the timeout works.
            time.sleep(0.1)
            c.send(build_request("GET", "/index.html"))
            self.assertEqual(c.read_response().status, 200)
            # Now go idle; the server must close the connection on its own.
            t0 = time.monotonic()
            extra = c.expect_eof(timeout=3.0)
            elapsed = time.monotonic() - t0
            self.assertEqual(extra, b"")
            self.assertGreater(elapsed, 0.25)
            self.assertLess(elapsed, 2.5)
        finally:
            c.close()

    def test_header_timeout_partial_request(self):
        p = self.timeout_srv.port
        c = Conn(p)
        try:
            c.send(b"GET / HTTP/1.1\r\nHost: x\r\n")
            t0 = time.monotonic()
            c.sock.settimeout(3.0)
            data = b""
            while True:
                chunk = c.sock.recv(4096)
                if not chunk:
                    break
                data += chunk
            elapsed = time.monotonic() - t0
            self.assertTrue(data.startswith(b"HTTP/1.1 408 "), data[:80])
            self.assertIn(b"Connection: close", data)
            self.assertLess(elapsed, 2.5)
            self.assertGreater(elapsed, 0.2)
        finally:
            c.close()
        # Server still healthy after a timeout.
        self.assertEqual(fetch(p, "/index.html").status, 200)

    def test_header_timeout_is_total_not_per_read(self):
        p = self.timeout_srv.port
        # One byte at a time with delays adding up past the 0.6s budget.
        c = Conn(p)
        try:
            c.send(b"G")
            time.sleep(0.3)
            c.send(b"E")
            time.sleep(0.3)
            try:
                c.send(b"T")
            except (BrokenPipeError, ConnectionResetError):
                pass
            time.sleep(0.4)
            c.sock.settimeout(2.0)
            data = b""
            while True:
                try:
                    chunk = c.sock.recv(4096)
                except ConnectionResetError:
                    break
                if not chunk:
                    break
                data += chunk
            self.assertTrue(data == b"" or data.startswith(b"HTTP/1.1 408 "),
                            data[:80])
        finally:
            c.close()
        # Completing just before the deadline still works.
        c = Conn(p)
        try:
            c.send(b"GET / HTTP/1.1\r\nHo")
            time.sleep(0.2)
            c.send(b"st: x\r\nConnection: close\r\n\r\n")
            r = c.read_response()
            self.assertEqual(r.status, 200)
            self.assertEqual(c.expect_eof(), b"")
        finally:
            c.close()

    # -- limits ------------------------------------------------------------

    def test_max_conns(self):
        p = self.limit_srv.port
        c1 = Conn(p)
        c2 = Conn(p)
        try:
            c1.send(build_request("GET", "/index.html"))
            self.assertEqual(c1.read_response().status, 200)
            c2.send(build_request("GET", "/index.html"))
            self.assertEqual(c2.read_response().status, 200)
            time.sleep(0.05)
            # Third concurrent connection is rejected with 503.
            r = fetch(p, "/index.html")
            self.assertEqual(r.status, 503)
            self.assertEqual(r.header("connection"), "close")
            # Freeing a slot lets a new connection through.
            c1.close()
            ok = False
            for _ in range(40):
                time.sleep(0.05)
                r = fetch(p, "/index.html")
                if r.status == 200:
                    ok = True
                    break
            self.assertTrue(ok, "connection slot was not released")
            # c2 is still usable.
            c2.send(build_request("GET", "/missing", close=True))
            self.assertEqual(c2.read_response().status, 404)
        finally:
            c1.close()
            c2.close()

    # -- load / concurrency ------------------------------------------------

    def test_concurrency_50_threads_100_requests(self):
        p = self.load_srv.port
        cond_etag = fetch(p, "/cond.txt").header("etag")
        nthreads = 50
        nreq = 100
        barrier = threading.Barrier(nthreads)
        errors = []
        err_lock = threading.Lock()
        status_counts = {}
        count_lock = threading.Lock()

        def bump(status):
            with count_lock:
                status_counts[status] = status_counts.get(status, 0) + 1

        def worker(tid):
            c = None
            try:
                c = Conn(p, timeout=15.0)
                barrier.wait(timeout=15)
                for i in range(nreq):
                    kind = (tid + i) % 6
                    method = "GET"
                    if kind == 0:
                        raw = build_request("GET", "/index.html")
                        exp_status, exp_body = 200, self.index_body
                    elif kind == 1:
                        raw = build_request("GET", "/missing")
                        exp_status, exp_body = 404, b"404 Not Found\n"
                    elif kind == 2:
                        method = "HEAD"
                        raw = build_request("HEAD", "/data.bin")
                        exp_status, exp_body = 200, b""
                    elif kind == 3:
                        raw = build_request("GET", "/data.bin",
                                            headers=[("Range", "bytes=10-19")])
                        exp_status, exp_body = 206, self.range_body[10:20]
                    elif kind == 4:
                        method = "POST"
                        raw = build_request("POST", "/index.html", body=b"abc")
                        exp_status = 405
                        exp_body = b"405 Method Not Allowed\n"
                    else:
                        raw = build_request("GET", "/cond.txt",
                                            headers=[("If-None-Match", cond_etag)])
                        exp_status, exp_body = 304, b""
                    c.send(raw)
                    r = c.read_response(method=method)
                    if r.status != exp_status:
                        raise AssertionError(
                            "tid=%d i=%d kind=%d: got status %d want %d"
                            % (tid, i, kind, r.status, exp_status))
                    if r.body != exp_body:
                        raise AssertionError(
                            "tid=%d i=%d kind=%d: bad body %r"
                            % (tid, i, kind, r.body[:80]))
                    if r.header("connection") != "keep-alive":
                        raise AssertionError(
                            "tid=%d i=%d: connection closed early" % (tid, i))
                    bump(r.status)
            except Exception as exc:  # noqa: BLE001
                with err_lock:
                    errors.append("tid=%d: %r" % (tid, exc))
            finally:
                if c is not None:
                    c.close()

        threads = [threading.Thread(target=worker, args=(t,)) for t in range(nthreads)]
        t0 = time.monotonic()
        for th in threads:
            th.start()
        for th in threads:
            th.join(timeout=60)
        elapsed = time.monotonic() - t0
        alive = [th for th in threads if th.is_alive()]
        self.assertEqual(alive, [], "worker threads hung")
        self.assertEqual(errors, [])
        self.assertEqual(sum(status_counts.values()), nthreads * nreq)
        self.assertEqual(status_counts.get(200, 0) + status_counts.get(404, 0) +
                         status_counts.get(206, 0) + status_counts.get(405, 0) +
                         status_counts.get(304, 0), nthreads * nreq)
        # Make sure all response classes were exercised.
        for status in (200, 404, 206, 405, 304):
            self.assertGreater(status_counts.get(status, 0), 0, status)
        self.assertLess(elapsed, 60.0)

    # -- CLI, logging, shutdown -------------------------------------------

    def test_verbose_logging(self):
        srv = Server(self.root, ["--threads", "2", "--verbose"])
        try:
            self.assertEqual(fetch(srv.port, "/index.html").status, 200)
            self.assertEqual(fetch(srv.port, "/missing").status, 404)
            self.assertEqual(fetch(srv.port, "/index.html", method="HEAD").status, 200)
            rc = srv.stop()
            self.assertEqual(rc, 0, srv.log())
            log = srv.log()
            self.assertIn("listening on", log)
            self.assertIn('"GET /index.html HTTP/1.1" 200', log)
            self.assertIn('"GET /missing HTTP/1.1" 404', log)
            self.assertIn('"HEAD /index.html HTTP/1.1" 200', log)
            self.assertIn("received signal", log)
        finally:
            srv.cleanup()

    def test_graceful_shutdown_sigterm(self):
        srv = Server(self.root, ["--threads", "4", "--header-timeout", "1",
                                 "--keepalive-timeout", "10"])
        idle = None
        partial = None
        try:
            idle = Conn(srv.port)
            idle.send(build_request("GET", "/index.html"))
            r = idle.read_response()
            self.assertEqual(r.status, 200)
            self.assertEqual(r.header("connection"), "keep-alive")

            partial = Conn(srv.port)
            partial.send(b"GET / HTTP/1.1\r\nHost: x\r\n")
            time.sleep(0.15)  # let the worker parse the first byte

            t0 = time.monotonic()
            srv.proc.send_signal(signal.SIGTERM)

            # Idle keep-alive connection is closed immediately.
            idle.sock.settimeout(3.0)
            self.assertEqual(idle.sock.recv(1024), b"")

            # The partial request gets a 408 and the connection closes.
            partial.sock.settimeout(4.0)
            data = b""
            while True:
                try:
                    chunk = partial.sock.recv(4096)
                except ConnectionResetError:
                    break
                if not chunk:
                    break
                data += chunk
            self.assertTrue(data.startswith(b"HTTP/1.1 408 "), data[:80])
            self.assertIn(b"Connection: close", data)

            rc = srv.proc.wait(timeout=6.0)
            elapsed = time.monotonic() - t0
            self.assertEqual(rc, 0, srv.log())
            self.assertLess(elapsed, 4.0)
            # The listening socket is gone.
            with self.assertRaises(OSError):
                socket.create_connection(("127.0.0.1", srv.port), timeout=0.5).close()
        finally:
            if idle:
                idle.close()
            if partial:
                partial.close()
            srv.cleanup()

    def test_graceful_shutdown_sigint_no_connections(self):
        srv = Server(self.root, ["--threads", "3"])
        try:
            c = Conn(srv.port)
            c.send(build_request("GET", "/index.html"))
            self.assertEqual(c.read_response().status, 200)
            t0 = time.monotonic()
            rc = srv.stop(signal.SIGINT, timeout=4.0)
            self.assertEqual(rc, 0, srv.log())
            self.assertLess(time.monotonic() - t0, 2.0)
            self.assertEqual(c.expect_eof(), b"")
            c.close()
            with self.assertRaises(OSError):
                socket.create_connection(("127.0.0.1", srv.port), timeout=0.5).close()
        finally:
            srv.cleanup()

        srv2 = Server(self.root, ["--threads", "4"])
        try:
            rc = srv2.stop(signal.SIGTERM, timeout=3.0)
            self.assertEqual(rc, 0, srv2.log())
        finally:
            srv2.cleanup()

    def test_cli_help_and_errors(self):
        res = subprocess.run([BIN, "--help"], capture_output=True, text=True,
                             timeout=5)
        self.assertEqual(res.returncode, 0)
        for opt in ("--port", "--bind", "--root", "--threads", "--index",
                    "--keepalive-timeout", "--header-timeout", "--max-conns",
                    "--verbose", "--help"):
            self.assertIn(opt, res.stdout + res.stderr)
        res = subprocess.run([BIN, "--threads", "0"], capture_output=True,
                             text=True, timeout=5)
        self.assertNotEqual(res.returncode, 0)
        res = subprocess.run([BIN, "--port", "0", "--root",
                              "/nonexistent/mini-httpd-test"],
                             capture_output=True, text=True, timeout=5)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("document root", res.stderr)

    def test_expect_continue_does_not_stall(self):
        p = self.main.port
        # POST with Expect: 100-continue and an unsent body must not wait for
        # the body: answer immediately and close.
        raw = (b"POST /index.html HTTP/1.1\r\nHost: x\r\n"
               b"Content-Length: 100000\r\nExpect: 100-continue\r\n\r\n")
        t0 = time.monotonic()
        r = send_raw(p, raw, timeout=2.0)
        self.assertEqual(r.status, 405)
        self.assertEqual(r.header("connection"), "close")
        self.assertLess(time.monotonic() - t0, 0.8)
        # Same for GET with a declared body and Expect.
        raw = (b"GET /index.html HTTP/1.1\r\nHost: x\r\n"
               b"Content-Length: 10\r\nExpect: 100-continue\r\n\r\n")
        t0 = time.monotonic()
        r = send_raw(p, raw, timeout=2.0)
        self.assertEqual((r.status, r.body), (200, self.index_body))
        self.assertEqual(r.header("connection"), "close")
        self.assertLess(time.monotonic() - t0, 0.8)
        # Without Expect the declared body is still drained and keep-alive kept.
        r = fetch(p, "/index.html", headers=[("Expect", "something-else")],
                  body=b"0123456789")
        self.assertEqual(r.status, 200)

    def test_server_survives_abrupt_client_close(self):
        p = self.main.port
        for payload in (b"", b"GET / HT", b"GET /index.html HTTP/1.1\r\nHost: x\r\n\r\n"):
            s = socket.create_connection(("127.0.0.1", p), timeout=3)
            if payload:
                s.sendall(payload)
            s.close()
        time.sleep(0.05)
        self.assertEqual(fetch(p, "/index.html").status, 200)


if __name__ == "__main__":
    if not os.path.exists(BIN):
        print("server binary not found: %s (run `make` first)" % BIN, file=sys.stderr)
        sys.exit(2)
    unittest.main(verbosity=2)
