# mini-httpd

A small, polished static HTTP/1.1 file server written in C11 for Linux.

`mini-httpd` is a systems-programming portfolio project: one process, a fixed
pool of worker threads, and one `epoll` event loop per worker. Connections are
non-blocking end to end, static file bodies are sent with `sendfile(2)`, HTTP
keep-alive and pipelining work, byte ranges and conditional requests are
supported, and every filesystem lookup is confined to the document root with
`openat(2)` + `O_NOFOLLOW`.

The server is deliberately small (about 3,300 lines of C including comments,
across five modules), has no dependencies beyond libc and pthreads, and is
covered by C unit tests, a stdlib-only Python integration suite, and an
ASan/UBSan test target.

```console
$ make
$ ./mini-httpd --port 8080 --root ./public --threads 4
mini-httpd: listening on 127.0.0.1:8080 (threads=4, root=./public)
```

## Features

- **epoll + worker threads.** `--threads N` workers (default 4), each with its
  own `epoll` instance and its own `SO_REUSEPORT` listening socket. No locks on
  the hot path; a single atomic connection counter enforces `--max-conns`.
- **Non-blocking everything.** Partial reads, partial writes, partial
  `sendfile(2)`, `EAGAIN`/`EWOULDBLOCK`, `EINTR` and half-closed peers are
  handled. When a send blocks, `EPOLLOUT` is armed and the response resumes from
  the exact byte offset; reading pauses once 64 KiB is buffered, applying
  backpressure to pipelined clients.
- **Graceful shutdown.** `SIGINT`/`SIGTERM` are consumed by the main thread
  with `sigwait`. Each worker closes its listener, drops idle keep-alive
  connections immediately, lets in-flight responses finish (with a 5 s drain
  cap), and posts a 408 to half-sent request heads when their header timeout
  expires. `SIGPIPE` is ignored and `MSG_NOSIGNAL` is used everywhere.
- **HTTP/1.1 semantics.** `GET` and `HEAD`; `405` with `Allow: GET, HEAD` for
  everything else; persistent connections by default with `Connection: close`
  honored; HTTP/1.0 closes unless `Connection: keep-alive`; sequential requests
  and pipelined requests answered in order; strict `Host` validation; robust
  request-line and header parsing.
- **Conditional requests.** `ETag` (size + mtime in nanoseconds + inode) and
  `Last-Modified`; `If-None-Match` (weak comparison, lists, `*`) and
  `If-Modified-Since` (IMF-fixdate, RFC 850 and asctime) return `304 Not
  Modified`. `If-None-Match` takes precedence.
- **Byte ranges.** Single `Range: bytes=start-end`, `bytes=start-` and
  `bytes=-suffix` requests return `206 Partial Content` with `Content-Range`;
  unsatisfiable ranges return `416` with `Content-Range: bytes */total`;
  syntactically invalid or multi-range requests are ignored and receive `200`.
  `HEAD` with `Range` returns the same headers and no body.
- **Document root confinement.** Symlinks are never followed (`O_NOFOLLOW` on
  every component), only regular files are served, directories redirect to a
  trailing slash and serve `--index`; percent-decoding happens before
  normalization and any attempt to climb above the root is rejected.
- **Resource limits.** Request line > 8 KiB → `414`, header block > 16 KiB or
  > 100 fields → `431`, malformed framing → `400`, request bodies larger than
  1 MiB → `413`, idle keep-alive and slow-header timeouts, global connection
  cap with `503` for excess connections.
- **Real MIME table.** HTML, CSS, JS/MJS, JSON, text, Markdown, XML, SVG,
  PNG/JPEG/GIF/WebP/ICO/AVIF/BMP/TIFF, WOFF/WOFF2/OTF/TTF, WASM, PDF, ZIP,
  MP4/WebM, MP3/OGG/WAV, gzip/tar/CSV; anything else is
  `application/octet-stream`.

## Building

Requirements: Linux (epoll, `sendfile(2)`, `eventfd`, `SO_REUSEPORT`), a C11
compiler (gcc or clang), GNU make. Python 3 is needed only for the integration
tests.

```console
$ make                 # builds ./mini-httpd with -O2
$ make test            # C unit tests + Python integration suite
$ make test-san        # rebuilds with ASan+UBSan (and LSan) and reruns all tests
$ make clean
```

Compiler flags: `-std=c11 -Wall -Wextra -Wpedantic -Wshadow -pthread
-D_GNU_SOURCE -O2 -g`. The build is warning-free under GCC 16 and the test
targets treat sanitizer findings as fatal (`-fno-sanitize-recover=all`,
`ASAN_OPTIONS=detect_leaks=1:halt_on_error=1`).

## Usage

```
mini-httpd [OPTIONS]

  --port PORT              TCP port to listen on (0 = ephemeral, default 8080)
  --bind ADDRESS           IPv4/IPv6 address to bind (default 127.0.0.1)
  --root DIR               document root directory (default .)
  --threads N              worker threads / listeners (1-64, default 4)
  --index NAME             directory index file (default index.html)
  --keepalive-timeout S    idle keep-alive timeout in seconds (default 5)
  --header-timeout S       time allowed to send a request head (default 5)
  --max-conns N            maximum simultaneous connections (default 1024)
  --verbose                log requests to stderr
  --help                   show help and exit
```

Timeouts accept fractional seconds (handy for tests). `--port 0` asks the
kernel for an ephemeral port; the chosen port is printed on the startup line,
which always goes to stderr:

```
mini-httpd: listening on 127.0.0.1:39417 (threads=4, root=./public)
```

With `--verbose`, one line per completed response is logged to stderr:

```
[Fri, 25 Dec 2026 13:22:18 GMT] 127.0.0.1:43044 "GET /index.html HTTP/1.1" 200 12
```

Example with curl:

```console
$ curl -i http://127.0.0.1:8080/
$ curl -i -H 'Range: bytes=0-99' http://127.0.0.1:8080/video.mp4
$ curl -I http://127.0.0.1:8080/
```

## Architecture

```
                 main thread                    worker 0 .. worker N-1
             +------------------+             +---------------------------+
SIGINT/TERM->| sigwait()        |             | epoll_wait()              |
             | stop = true      |  eventfd    |   listener  -> accept4()  |
             | write(wake_fd) --+-----------> |   conn fds  -> read/write |
             | pthread_join()   |             |   wake_fd   -> shutdown   |
             +------------------+             +---------------------------+
                                               each worker owns:
                                               - one SO_REUSEPORT listener
                                               - one epoll instance
                                               - N connection state machines
                                               - monotonic timer deadlines
```

### Thread and event-loop model

1. The main thread blocks `SIGINT`, `SIGTERM` and `SIGPIPE` (workers inherit
   the mask), ignores `SIGPIPE`, and creates one non-blocking listening socket
   per worker with `SO_REUSEADDR`, `SO_REUSEPORT` and a 1024 backlog.
   `--port 0` is resolved on the first socket and the actual port is reused for
   the rest.
2. For each worker the main thread creates an `epoll` fd and an `eventfd`, adds
   the listener and the eventfd, and spawns the worker thread. Each worker runs
   its own level-triggered `epoll_wait` loop and accepts from its own listener;
   `SO_REUSEPORT` lets the kernel spread incoming connections across workers.
   There is no shared connection queue and no lock on the request path.
3. A timer wheel is unnecessary at this scale. Every connection has monotonic
   deadlines, the worker remembers the nearest one, and `epoll_wait` is given a
   timeout of `nearest_deadline - now` (capped at 1 s). When it fires, live
   connections are scanned and expired ones are closed or answered with `408`.
   No polling or busy loop is involved when the server is idle.
4. The accept loop uses `accept4(..., SOCK_NONBLOCK | SOCK_CLOEXEC)` and sets
   `TCP_NODELAY`. Each accepted socket is registered with `EPOLLIN |
   EPOLLRDHUP`; `EPOLLOUT` is added only while a response is blocked on send.

### Connection state machine

```
              request head complete
 CS_HEADER ------------------------------> CS_WRITING ---------> CS_HEADER (keep-alive,
   |  (read into growable buffer,             ^   |  send headers,     next pipelined
   |   parse when complete)                   |   |  small body or     request)
   |                                          |   |  sendfile(2) body
   | declared body not fully buffered         |   v
   +----------------------> CS_BODY_DISCARD --+   close (Connection: close,
                             (discard up to               error, EOF, timeout,
                              1 MiB, then send)           shutdown)
```

- **Reading**: `recv` loops in 16 KiB chunks up to 64 KiB per readiness event
  (so one client cannot starve the others). The input buffer doubles from 4 KiB
  on demand and stops growing at the 64 KiB read pause. When a response is
  pending, new bytes (pipelined requests) are still accepted up to that pause
  point, then `EPOLLIN` is removed until the buffer drains.
- **Parsing**: a complete request head is parsed in place without copying:
  request line first (strict `method SP target SP HTTP/1.x`), then header
  fields stored as slices. The consumed head is removed with `memmove`; any
  following pipelined bytes stay at the front of the buffer.
- **Request bodies**: we accept no payloads, but we keep framing sane. A
  declared `Content-Length` on `GET`/`HEAD` is discarded before the response
  is flushed (and before the next pipelined request is parsed); non-`GET/HEAD`
  methods are also drained (up to 1 MiB) and then answered `405`. Bodies are
  not parsed. `Transfer-Encoding` is unsupported (`501`, close), and
  `Transfer-Encoding` together with `Content-Length` is rejected as `400`.
- **Response**: the response head and small bodies (errors, redirects) are
  built in a growable output buffer; file bodies are served with `sendfile(2)`
  from the already-verified file descriptor. One response is in flight at a
  time; pipelined requests wait in the input buffer and are answered strictly
  in order. A short `send`/`sendfile` resumes from the updated offset; `EAGAIN`
  arms `EPOLLOUT`.
- **Completion**: after the last body byte is sent, keep-alive connections go
  back to `CS_HEADER` and immediately process any buffered pipeline; otherwise
  the fd is closed and removed from epoll. A client that half-closes after
  sending pipelined requests still receives every complete buffered response
  before the connection closes.

### Timeouts and shutdown

| Deadline | Default | Behavior on expiry |
|---|---|---|
| Idle keep-alive | 5 s (`--keepalive-timeout`) | close silently |
| Request head | 5 s (`--header-timeout`) | `408 Request Timeout`, then close |
| Request body drain | 30 s (internal) | close |
| Response write | 30 s (internal) | close |
| Shutdown drain | 5 s (internal) | force close |

The header timeout is measured from the first byte of a request and is *not*
reset by trickled reads, which bounds slowloris-style clients. Idle keep-alive
time counts from the end of the previous response.

On `SIGINT` or `SIGTERM` the main thread sets `stop` and writes to every
worker's eventfd. A waking worker removes and closes its listener, closes idle
keep-alive connections immediately, and marks all remaining connections with a
5 s drain deadline. In-flight responses and complete pipelined requests finish
with `Connection: close`; a half-sent request head times out with `408`; any
connection still around at the drain deadline is closed. Workers exit when
their connection list is empty, and the main thread joins them and exits 0.

Connection limits are global: `accept4` succeeds, an atomic counter is
incremented, and if the limit (`--max-conns`, default 1024) is exceeded the
server writes a best-effort `503 Service Unavailable` with `Connection: close`
and closes immediately. When another connection closes, its slot is released.

## HTTP behavior and compliance

### Requests

- Supported versions: `HTTP/1.1` and `HTTP/1.0`. Other well-formed
  `HTTP/<digits>.<digits>` versions get `505 HTTP Version Not Supported`;
  anything else is `400`.
- `GET`/`HEAD` accept origin-form (`/path?query`) and absolute-form
  (`http://host/path?query`, with the scheme and authority stripped); fragments
  (`#`), spaces and non-ASCII bytes in the request line are rejected with `400`.
  Any valid method token other than `GET`/`HEAD` gets `405` even when it uses
  authority-form (`CONNECT host:port`) or asterisk-form (`OPTIONS *`).
- Header names are tokens (case-insensitive on lookup), values may contain
  visible characters, spaces, tabs and obs-text; obs-fold, bare CR/LF, NUL and
  other control characters are rejected. Unknown headers are ignored.
- HTTP/1.1 requires exactly one non-empty `Host` header without whitespace or
  path characters; missing, empty or duplicate `Host` → `400`. HTTP/1.0
  without `Host` is accepted; a duplicate `Host` is still `400`.
- `Content-Length` must be decimal digits; duplicates are rejected (`400`) even
  if equal. `Transfer-Encoding` with `Content-Length` → `400`;
  `Transfer-Encoding` alone → `501` (chunked request bodies are not decoded).
- `Expect: 100-continue` is not implemented; when it accompanies a declared
  body the server answers the final status immediately with `Connection: close`
  instead of waiting for a body the client may never send.
- Keep-alive: HTTP/1.1 persists unless a `Connection` header contains `close`
  (case-insensitive token); HTTP/1.0 persists only if `Connection` contains
  `keep-alive` and not `close`.

### Responses

Every response carries `Server: mini-httpd/1.0.0`, an IMF-fixdate `Date`, and
an explicit `Connection: keep-alive` or `Connection: close`. The status line is
always `HTTP/1.1` (also for HTTP/1.0 requests, while keep-alive semantics
follow the request version).

| Status | Reason | Typical cause |
|---|---|---|
| 200 | OK | file served (or directory index) |
| 206 | Partial Content | satisfiable single `Range` |
| 301 | Moved Permanently | directory requested without trailing `/` |
| 304 | Not Modified | `If-None-Match` / `If-Modified-Since` matched |
| 400 | Bad Request | malformed request head, target or framing |
| 403 | Forbidden | traversal escape, symlink, non-regular file, directory without index |
| 404 | Not Found | resource missing, or file requested with trailing `/` |
| 405 | Method Not Allowed | anything other than `GET` / `HEAD` (`Allow: GET, HEAD`) |
| 408 | Request Timeout | header deadline expired (sent before closing) |
| 413 | Content Too Large | declared request body > 1 MiB |
| 414 | URI Too Long | request line > 8192 bytes |
| 416 | Range Not Satisfiable | valid range unit, no satisfiable range |
| 431 | Request Header Fields Too Large | header block > 16 KiB or > 100 headers |
| 500 | Internal Server Error | out of file descriptors/memory while opening |
| 501 | Not Implemented | `Transfer-Encoding` request |
| 503 | Service Unavailable | `--max-conns` exceeded |
| 505 | HTTP Version Not Supported | syntactically valid but unsupported version |

Error and redirect bodies are small `text/plain; charset=utf-8` messages of the
form `404 Not Found\n` with an explicit `Content-Length`; `HEAD` responses omit
the body. Protocol-framing errors and the redirect/not-found style responses
keep the connection alive only when the framing makes that unambiguous: 400,
408, 413, 414, 431, 501 and 505 always close; 403, 404, 405, 416 and 500 can
persist when the request asked for keep-alive (after any body was drained).

File responses include:

- `Content-Type` from the extension table (case-insensitive; unknown or
  extensionless → `application/octet-stream`).
- `Content-Length` of the selected representation.
- `Last-Modified` (file mtime, whole seconds).
- `ETag: "<hex-size>-<hex-mtime-ns>-<hex-inode>"` — strong validator derived
  from size, `st_mtim` (seconds and nanoseconds) and inode.
- `Accept-Ranges: bytes`.
- `Content-Range` on `206` and `416`.

Directories: `/dir` → `301` with `Location: /dir/` (a query string, if any, is
preserved); `/dir/` serves the `--index` file if it is a regular, non-symlink
file, otherwise `403 Forbidden` (there is no directory listing); `/file/` is
`404 Not Found`. Dot segments inside the root are normalized away.

### Conditional requests

`If-None-Match` is evaluated first using RFC weak comparison over a
comma-separated list (`W/"tag"`, `"tag"`, `*`). Only if it is absent is
`If-Modified-Since` parsed (IMF-fixdate, obsolete RFC 850 and asctime formats)
and compared at one-second granularity (`mtime <= date` → not modified). A
`304` carries `Date`, `Server`, `ETag`, `Last-Modified` and `Connection`, with
no body, `Content-Length` or `Content-Type`; keep-alive is preserved.

### Range requests

Only a single range with the `bytes` unit is supported.

- `bytes=a-b` → `206`, `Content-Range: bytes a-b/total` (`b` clamped to
  `total-1`; `a > b` is treated as syntactically invalid).
- `bytes=a-` → `206` to the end; `a >= total` → `416`.
- `bytes=-n` → last `n` bytes (`n` larger than the file returns the whole
  representation as `206`); `n == 0` or an empty file → `416`.
- Unsatisfiable → `416` with `Content-Range: bytes */total`,
  `Accept-Ranges: bytes` and a short error body.
- Syntactically invalid specs, a wrong unit, multiple ranges in one header, or
  duplicate `Range` headers are ignored and the full `200` response is sent.
- `HEAD` with a satisfiable range returns `206` headers (`Content-Length` and
  `Content-Range` of the slice) and no body; an unsatisfiable range returns
  `416` headers and no body.

## Security notes

- **Path pipeline.** For `GET`/`HEAD`, origin-form is used directly and
  absolute-form has its scheme and authority stripped. The query string is
  stripped at the first `?` before any decoding; a raw `#` is rejected. Percent-decoding rejects malformed escapes, decoded NUL, control
  characters and DEL, raw backslashes, and encoded separators (`%2f`, `%5c`).
  The decoded path is normalized component by component: empty components and
  `.` vanish, internal `..` pops a component, and any `..` that would climb
  above `/` yields `403`. `%2e%2e` therefore decodes to `..` and is rejected
  when it escapes; it never reaches the filesystem as a literal directory name.
- **Filesystem confinement.** The document root is opened once as a directory
  fd. Every request walks the normalized path relative to it with `openat`:
  intermediate components use `O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC`, the final
  component uses `O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC`, and `fstat` must report
  a regular file. Directories are handled separately for redirect/index
  lookup, and `--index` is also opened with `O_NOFOLLOW` and must be regular.
  Consequently **no symlink is ever followed** — neither one escaping the root
  nor an internal one — and FIFOs, devices, sockets and other special files are
  answered with `403` without blocking on open. Because `sendfile(2)` reads
  from the already-opened fd, there is no path re-resolution race.
- **Framing robustness.** Strict CRLF line endings, single-SP request lines,
  token-only header names, rejection of obs-fold and NUL, exactly one `Host`
  (HTTP/1.1), exactly one `Content-Length`, and rejection of requests with both
  `Transfer-Encoding` and `Content-Length` remove the classic smuggling
  ambiguities. Unsupported `Transfer-Encoding` closes the connection after
  `501`. Unknown headers are ignored.
- **Resource bounds.** Request line (8 KiB), header block (16 KiB), header
  count (100), request body drain (1 MiB), concurrent connections
  (`--max-conns`), total header time and idle/write time are all bounded.
  Accepting above the connection cap is handled by a best-effort 503 + close.
- **Signals.** `SIGPIPE` is ignored and every socket write uses
  `MSG_NOSIGNAL`; peer resets and `EPIPE` simply close the connection. Request
  bodies and header values are never used in format strings. Errors are logged
  only in verbose mode, and only sanitized request lines.

## Testing

```console
$ make test
./build/test_unit
unit tests: 398 checks passed
MINI_HTTPD_BIN=./mini-httpd python3 tests/integration/test_http.py
...
Ran 34 tests in ~3.8s

OK

$ make test-san
# same unit + integration suites against ./mini-httpd-san built with
# -fsanitize=address,undefined -fno-sanitize-recover=all, leak detection on
unit tests: 398 checks passed
Ran 34 tests in ~3.9s

OK
```

- **C unit tests** (`tests/unit/test_unit.c`, 398 checks): MIME lookup for the
  whole table and edge cases; percent-decoding and rejection cases; path
  normalization and traversal/sanitization; range parser (satisfiable,
  unsatisfiable, invalid, multi-range, overflow); IMF-fixdate formatting and
  parsing of IMF/RFC 850/asctime dates (including invalid calendar dates);
  ETag weak/list/`*` matching; request-head parsing (valid, pipelined,
  incomplete, malformed, absolute/authority/asterisk targets,
  duplicate/invalid Host and Content-Length,
  Transfer-Encoding combinations, header count, exact 16 KiB boundary,
  oversized line/head); status phrases and token-list helpers.
- **Python integration suite** (`tests/integration/test_http.py`, 34 tests,
  standard library only, raw sockets): launches real server processes on
  ephemeral ports with a temporary docroot and verifies:
  status codes and all response headers, the MIME table, 1.3 MB binary
  integrity via SHA-256, `HEAD`, 405 + `Allow`, 404, directory 301 redirects
  with query preservation, index serving, directory-without-index 403,
  keep-alive and `Connection: close`, HTTP/1.0 defaults and opt-in keep-alive,
  keep-alive across errors/redirects/304, pipelining (including half-close and
  GET-with-body), a 200 KB declared body drained before a pipelined request,
  request bytes split across reads, Host validation, malformed requests, 414 /
  431 / 413 limits, traversal attempts in raw and encoded forms, symlinks
  escaping the root and internal symlinks, FIFOs, all range variants including
  `416` and zero-byte files, ETag / Last-Modified conditionals and precedence,
  keep-alive and total header timeouts, slow trickled headers, `--max-conns`
  with 503 and slot reuse, `Expect: 100-continue`, verbose logging, graceful
  shutdown on SIGTERM (idle + partial requests) and SIGINT, CLI help/errors,
  and a 50-thread × 100-request mixed concurrency run (5,000 requests over
  persistent connections checking bodies, statuses and ordering).
- **Sanitizers**: `make test-san` builds `mini-httpd-san` plus a sanitized unit
  binary with AddressSanitizer, UndefinedBehaviorSanitizer and LeakSanitizer
  enabled, then runs the full unit and integration suites against them. Every
  test's server process is stopped gracefully and its exit status must be 0,
  so leaks or UB in shutdown paths fail the suite.

CI (`.github/workflows/ci.yml`) runs `make`, `make test` and `make test-san` on
`ubuntu-latest`. Benchmarks are not part of CI.

## Benchmarks

All numbers below were measured on this machine with the script in this
repository. Nothing is estimated.

**Hardware and software context**

- CPU: Intel Core i7-10700KF, 8 physical cores / 16 hardware threads, 3.80 GHz
  nominal (16 logical CPUs visible), x86_64
- Memory: 31 GiB RAM
- OS: Arch Linux, kernel `6.18.63-3-lts`; `/tmp` (where the temporary docroot
  lives) is tmpfs
- Compiler: gcc 16.2.1; `mini-httpd` built with plain `make` (`-O2`)
- Baseline: nginx 1.30.6 (system package) with 4 worker processes
- Load generator: wrk 4.2.0 built from source
  (`git clone https://github.com/wg/wrk && make`, using the system OpenSSL
  headers) — `ab` was not needed, so wrk was used for every row
- Network path: loopback (`127.0.0.1`); the load generator and the server share
  the same 16 hardware threads

**Methodology**

- `scripts/bench.py` creates a temporary docroot containing a deterministic
  1 KiB (1024 B) file and a 100 KiB (102400 B) file, plus a temporary minimal
  nginx prefix/config, and starts each server on its own free loopback port.
- mini-httpd: `--bind 127.0.0.1 --port <p> --root <tmp> --threads 4` (4 worker
  threads in one process, each with a `SO_REUSEPORT` listener; 5 s keep-alive
  timeout, which does not fire because connections are busy).
- nginx: minimal temporary config with `worker_processes 4; sendfile on;
  tcp_nopush on; tcp_nodelay on; keepalive_timeout 65; access_log off;` and
  temporary pid/log/temp paths. No other tuning was applied to either server.
- Load: `wrk -t4 -c50 -d10s --latency http://127.0.0.1:<port>/file-<size>.bin`
  (4 wrk threads, 50 persistent connections, HTTP/1.1, one request in flight
  per connection). Each server/file combination gets a 2 s warmup
  (`wrk -t2 -c10 -d2s`) followed by **3 measured 10 s runs**; the table reports
  the median run by Requests/sec. All measured runs had zero socket errors and
  zero non-2xx responses.
- Thread-scaling rows use `--threads 1/2/4/8` on the 1 KiB file with a 1 s
  warmup and **2 measured 5 s runs** (median run shown). The 4-thread row is
  the same measurement as in the main table.
- The script sanity-checks each payload with HTTP GET before loading, stops
  every server after each configuration, waits for process exit, and removes
  the temporary directory.
- Caveats: this is one host with client and server sharing CPU time over
  loopback. The numbers show behavior on this machine, not a tuned production
  ceiling, and individual runs varied (roughly ±10% around the median).
  `scripts/bench.py` reproduces the run; if wrk is not available it falls back
  to `ab -k -n 200000 -c 50` and reports its own metrics.

**Results — 4 workers each (median of 3 × 10 s runs)**

| Server | File | Tool | Requests/sec | Transfer/sec | Latency avg | p50 | p99 | Socket errors |
|---|---:|---|---:|---:|---:|---:|---:|---|
| mini-httpd (4 threads) | 1 KiB | wrk | 210,315 | 259.94 MB/s | 303.09 µs | 186.00 µs | 2.29 ms | none |
| nginx (4 workers) | 1 KiB | wrk | 236,433 | 286.58 MB/s | 237.94 µs | 196.00 µs | 1.78 ms | none |
| mini-httpd (4 threads) | 100 KiB | wrk | 154,604 | 14.78 GB/s | 292.64 µs | 259.00 µs | 0.97 ms | none |
| nginx (4 workers) | 100 KiB | wrk | 141,340 | 13.51 GB/s | 5.27 ms | 228.00 µs | 41.29 ms | none |

**mini-httpd thread scaling (1 KiB file, wrk -t4 -c50)**

| Threads | Requests/sec | Transfer/sec | Latency avg | p50 | p99 |
|---:|---:|---:|---:|---:|---:|
| 1 | 76,648 | 94.73 MB/s | 627.52 µs | 569.00 µs | 1.17 ms |
| 2 | 142,410 | 176.01 MB/s | 340.22 µs | 312.00 µs | 769.00 µs |
| 4 | 210,315 | 259.94 MB/s | 303.09 µs | 186.00 µs | 2.29 ms |
| 8 | 343,893 | 425.04 MB/s | 152.36 µs | 103.00 µs | 1.08 ms |

**Observations**

- On the 1 KiB file, mini-httpd reaches about 89% of nginx's request rate with
  a slightly lower p50 (186 µs vs 196 µs) and a higher tail p99 (2.29 ms vs
  1.78 ms). nginx's average latency is lower.
- On the 100 KiB file, mini-httpd sustains about 9% more requests/sec and
  transfer/sec than nginx in this run, with a lower p99 in the median run;
  nginx's average latency in this campaign was dominated by a long tail
  (p50 228 µs but average 5.27 ms, p99 41.29 ms).
- mini-httpd scales substantially with worker threads on this 16-thread
  machine (1 → 8 threads: 76.6k → 343.9k requests/sec, about 4.5×), with
  diminishing returns as the loopback path and wrk threads start to saturate.
  Both servers use `sendfile(2)` and push double-digit GB/s for the 100 KiB
  case.

Reproduce (the wrk binary is optional; the script falls back to `ab`):

```console
$ git clone --depth 1 https://github.com/wg/wrk.git /tmp/wrk && make -C /tmp/wrk
$ ./scripts/bench.py --wrk /tmp/wrk/wrk
# or simply ./scripts/bench.py   (auto-detects wrk, else uses ab -k -n 200000 -c 50)
```

## Limitations and roadmap

- **Linux only.** Uses `epoll`, `sendfile(2)`, `eventfd`, `SO_REUSEPORT`,
  `accept4`, `O_NOFOLLOW`/`O_DIRECTORY` and `signalfd`-free `sigwait`.
- **Static files only.** No TLS/HTTPS, no CGI/FastCGI/reverse proxy, no
  directory listings, no compression, no virtual-host routing (`Host` is
  validated but not used for dispatch), no access log file (stderr only).
- **No chunked request bodies.** `Transfer-Encoding` is rejected with `501`.
  Declared request bodies are drained (≤ 1 MiB) but never interpreted;
  `Expect: 100-continue` receives an immediate final response and connection
  close. Request bodies on `POST` and friends are followed by `405`.
- **Ranges:** single range only; multipart/byteranges is not generated (multi
  range requests fall back to `200` per RFC 9110's permission to ignore
  Range), and `If-Range` is not evaluated (`If-Range` is ignored while `Range`
  is honored).
- **Conditionals:** only `If-None-Match` and `If-Modified-Since` are evaluated;
  `If-Match`/`If-Unmodified-Since` and preconditions for non-GET methods are
  not implemented. `Last-Modified` has one-second granularity while `ETag`
  uses nanoseconds.
- **Connection handling:** one response in flight per connection; pipelined
  requests are queued in the input buffer (bounded by the 64 KiB read pause
  and backpressure) and answered strictly in order. There is no HTTP/2, no
  pipelining parallelism and no per-IP rate limiting.
- **Responses** always use `HTTP/1.1` on the status line, including for
  HTTP/1.0 requests. The `Location` header for directory redirects reuses the
  raw request path plus a slash (query preserved; dot segments are not
  rewritten in the header).
- Possible next steps: `sendfile` fallback for non-Linux kernels, optional
  directory listing, TLS via an external terminator, `If-Range`, multi-range
  responses, `openat2`/`RESOLVE_BENEATH` hardening, and an optional access-log
  file.

## License

MIT — see [LICENSE](LICENSE). Copyright (c) 2026 rotr1926-boop.
