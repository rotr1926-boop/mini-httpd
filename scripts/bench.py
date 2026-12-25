#!/usr/bin/env python3
"""Benchmark mini-httpd against nginx over loopback.

Serves a 1 KiB and a 100 KiB static file from temporary directories and runs
the same load generator (wrk if available, otherwise ApacheBench `ab -k`)
against both servers configured with 4 workers. Results are printed as
Markdown tables. Never runs as part of the test suite or CI.

Usage:
    ./scripts/bench.py [--wrk PATH] [--duration SECONDS] [--runs N]
                       [--skip-scaling] [--nginx PATH] [--ab PATH]

Environment:
    WRK          path to wrk (default: search PATH)
    MINI_HTTPD   path to mini-httpd binary (default: ./mini-httpd)
"""

import argparse
import os
import re
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WRK_DEFAULT_FALLBACKS = ["/tmp/opencode/wrk/wrk"]


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def port_open(port):
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=0.2):
            return True
    except OSError:
        return False


def wait_port(port, proc=None, timeout=5.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc is not None and proc.poll() is not None:
            raise RuntimeError("server exited early with rc=%s" % proc.returncode)
        if port_open(port):
            return
        time.sleep(0.02)
    raise RuntimeError("server did not open port %d" % port)


def stop_proc(proc, timeout=5.0):
    if proc is None:
        return
    if proc.poll() is None:
        try:
            os.killpg(proc.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        try:
            proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait(timeout=3)


# ---------------------------------------------------------------------------
# Servers
# ---------------------------------------------------------------------------


class MiniHttpd:
    def __init__(self, binary, www, threads):
        self.port = free_port()
        self.threads = threads
        self.proc = subprocess.Popen(
            [binary, "--bind", "127.0.0.1", "--port", str(self.port),
             "--root", www, "--threads", str(threads)],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
            text=True, start_new_session=True)
        try:
            wait_port(self.port, self.proc)
        except Exception:
            stop_proc(self.proc)
            raise
        # Drain the startup line without blocking the benchmark later.
        self.proc.stderr.close()

    def stop(self):
        stop_proc(self.proc)


class Nginx:
    def __init__(self, nginx_bin, www, prefix, threads):
        self.port = free_port()
        for sub in ("logs", "client_body", "proxy", "fastcgi", "uwsgi", "scgi"):
            os.makedirs(os.path.join(prefix, sub), exist_ok=True)
        conf = os.path.join(prefix, "nginx.conf")
        log = os.path.join(prefix, "logs", "error.log")
        pid = os.path.join(prefix, "nginx.pid")
        with open(conf, "w", encoding="utf-8") as f:
            f.write(
                "worker_processes %d;\n"
                "master_process on;\n"
                "pid %s;\n"
                "error_log %s warn;\n"
                "events { worker_connections 1024; }\n"
                "http {\n"
                "    access_log off;\n"
                "    default_type application/octet-stream;\n"
                "    sendfile on;\n"
                "    tcp_nopush on;\n"
                "    tcp_nodelay on;\n"
                "    keepalive_timeout 65;\n"
                "    server_tokens off;\n"
                "    client_body_temp_path %s/client_body;\n"
                "    proxy_temp_path %s/proxy;\n"
                "    fastcgi_temp_path %s/fastcgi;\n"
                "    uwsgi_temp_path %s/uwsgi;\n"
                "    scgi_temp_path %s/scgi;\n"
                "    server {\n"
                "        listen 127.0.0.1:%d;\n"
                "        root %s;\n"
                "        location / { }\n"
                "    }\n"
                "}\n"
                % (threads, pid, log, prefix, prefix, prefix, prefix, prefix,
                   self.port, www))
        self.conf = conf
        self.prefix = prefix
        self.log = log
        self.proc = subprocess.Popen(
            [nginx_bin, "-p", prefix + "/", "-c", conf, "-g", "daemon off;"],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
            text=True, start_new_session=True)
        try:
            wait_port(self.port, self.proc)
        except Exception:
            stop_proc(self.proc)
            err = ""
            try:
                with open(log, encoding="utf-8", errors="replace") as f:
                    err = f.read()
            except OSError:
                pass
            raise RuntimeError("nginx failed to start: %s\n%s" % (
                self.proc.stderr.read() if self.proc.stderr else "", err))

    def stop(self):
        stop_proc(self.proc)


# ---------------------------------------------------------------------------
# Load generators
# ---------------------------------------------------------------------------


def parse_wrk(text):
    def grab(pattern, flags=0):
        m = re.search(pattern, text, flags)
        return m.group(1) if m else None

    req = grab(r"Requests/sec:\s+([\d.]+)")
    if req is None:
        raise RuntimeError("could not parse wrk output:\n" + text)
    res = {
        "requests_sec": float(req),
        "transfer_sec": grab(r"Transfer/sec:\s+(\S+)"),
        "latency_avg": grab(r"Latency\s+(\S+)\s+\S+"),
        "latency_stdev": grab(r"Latency\s+\S+\s+(\S+)"),
        "latency_max": grab(r"Latency\s+\S+\s+\S+\s+(\S+)"),
        "p50": grab(r"^\s+50%\s+(\S+)", re.M),
        "p75": grab(r"^\s+75%\s+(\S+)", re.M),
        "p99": grab(r"^\s+99%\s+(\S+)", re.M),
    }
    m = re.search(r"Socket errors:\s*(.*)", text)
    errors = m.group(1).strip() if m else ""
    res["socket_errors"] = errors
    res["errors_ok"] = (errors == "" or
                        all(x.strip().endswith("0") for x in errors.split(",")))
    m = re.search(r"Non-2xx or 3xx responses:\s*(\d+)", text)
    res["non2xx"] = int(m.group(1)) if m else 0
    return res


def run_wrk(wrk, url, duration, connections=50, threads=4, warmup=2):
    if warmup > 0:
        subprocess.run([wrk, "-t2", "-c10", "-d%ds" % warmup, url],
                       check=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
    proc = subprocess.run(
        [wrk, "-t%d" % threads, "-c%d" % connections, "-d%ds" % duration,
         "--latency", url],
        check=True, capture_output=True, text=True)
    return parse_wrk(proc.stdout)


def parse_ab(text):
    def grab(pattern):
        m = re.search(pattern, text)
        return m.group(1) if m else None

    req = grab(r"Requests per second:\s+([\d.]+)")
    if req is None:
        raise RuntimeError("could not parse ab output:\n" + text)
    kb = grab(r"Transfer rate:\s+([\d.]+)\s+\[Kbytes/sec\]")
    failed = int(grab(r"Failed requests:\s+(\d+)") or 0)
    non2xx = int(grab(r"Non-2xx responses:\s+(\d+)") or 0)
    return {
        "requests_sec": float(req),
        "transfer_sec": ("%.2fMB/s" % (float(kb) / 1024.0)) if kb else None,
        "latency_avg": (grab(r"Time per request:\s+[\d.]+\s+\[ms\]\s+\(mean\)")
                        + "ms") if grab(r"Time per request:\s+[\d.]+\s+\[ms\]\s+\(mean\)") else None,
        "latency_stdev": None,
        "latency_max": None,
        "p50": None,
        "p75": None,
        "p99": None,
        "socket_errors": "failed=%d" % failed,
        "errors_ok": failed == 0,
        "non2xx": non2xx,
    }


def run_ab(ab, url, duration, runs, connections=50):
    del duration, runs
    proc = subprocess.run(
        [ab, "-k", "-n", "200000", "-c", str(connections), url],
        check=True, capture_output=True, text=True)
    return parse_ab(proc.stdout)


# ---------------------------------------------------------------------------
# Benchmark driver
# ---------------------------------------------------------------------------


def measure(tool, exe, url, duration, runs, warmup):
    results = []
    for _ in range(runs):
        if tool == "wrk":
            results.append(run_wrk(exe, url, duration, warmup=warmup))
        else:
            results.append(run_ab(exe, url, duration, runs))
        warmup = 0
    ok = [r for r in results if r["errors_ok"] and r["non2xx"] == 0]
    if not ok:
        raise RuntimeError("benchmark run had errors: %r" % results)
    # Median run by requests/sec.
    ok.sort(key=lambda r: r["requests_sec"])
    return ok[len(ok) // 2]


def fmt_row(server, size, tool, r):
    return ("| %s | %s | %s | %.0f | %s | %s | %s | %s | %s |"
            % (server, size, tool, r["requests_sec"],
               r["transfer_sec"] or "-", r["latency_avg"] or "-",
               r["p50"] or "-", r["p99"] or "-",
               r["socket_errors"] or "none"))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--wrk", default=os.environ.get("WRK", ""))
    ap.add_argument("--ab", default=shutil.which("ab") or "ab")
    ap.add_argument("--nginx", default=shutil.which("nginx") or "nginx")
    ap.add_argument("--mini-httpd", default=os.environ.get(
        "MINI_HTTPD", os.path.join(ROOT, "mini-httpd")))
    ap.add_argument("--duration", type=int, default=10)
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--scaling-duration", type=int, default=5)
    ap.add_argument("--scaling-runs", type=int, default=2)
    ap.add_argument("--skip-scaling", action="store_true")
    args = ap.parse_args()

    wrk = args.wrk or shutil.which("wrk") or ""
    if not wrk:
        for cand in WRK_DEFAULT_FALLBACKS:
            if os.path.isfile(cand) and os.access(cand, os.X_OK):
                wrk = cand
                break
    if wrk and os.path.isfile(wrk) and os.access(wrk, os.X_OK):
        tool, exe = "wrk", wrk
    else:
        tool, exe = "ab", args.ab
        if not shutil.which(exe):
            print("neither wrk nor ab is available", file=sys.stderr)
            return 2

    mini = os.path.abspath(args.mini_httpd)
    if not os.path.isfile(mini) or not os.access(mini, os.X_OK):
        print("mini-httpd binary not found: %s (run make first)" % mini,
              file=sys.stderr)
        return 2
    if not shutil.which(args.nginx):
        print("nginx not found", file=sys.stderr)
        return 2

    tmp = tempfile.mkdtemp(prefix="mini-httpd-bench-")
    www = os.path.join(tmp, "www")
    os.makedirs(www)
    try:
        sizes = {"1KB": 1024, "100KB": 100 * 1024}
        for label, size in sizes.items():
            path = os.path.join(www, "file-%s.bin" % label)
            with open(path, "wb") as f:
                f.write(bytes((i * 31 + 7) % 256 for i in range(size)))
    except Exception:
        shutil.rmtree(tmp, ignore_errors=True)
        raise

    nginx_prefix = os.path.join(tmp, "nginx")
    servers = []
    try:
        print("Hardware/tool context: %s, tool=%s, server workers=4, "
              "connections=50, duration=%ds, runs=%d (median)"
              % (os.uname().machine, tool, args.duration, args.runs))
        print()
        header = ("| Server | File | Tool | Requests/sec | Transfer/sec | "
                  "Latency avg | p50 | p99 | Socket errors |")
        sep = "|---|---|---|---:|---:|---:|---:|---:|---|"

        results = {}
        for size_label in sizes:
            url_path = "/file-%s.bin" % size_label
            mini_srv = MiniHttpd(mini, www, 4)
            servers.append(mini_srv)
            nginx_srv = Nginx(args.nginx, www, nginx_prefix, 4)
            servers.append(nginx_srv)
            for name, port in (("mini-httpd", mini_srv.port),
                               ("nginx", nginx_srv.port)):
                url = "http://127.0.0.1:%d%s" % (port, url_path)
                # Sanity-check the served payload before loading it.
                with urllib.request.urlopen(url, timeout=5) as resp:
                    body = resp.read()
                    if resp.status != 200 or len(body) != sizes[size_label]:
                        raise RuntimeError("bad response from %s: %d bytes" % (url, len(body)))
                results[(name, size_label)] = measure(
                    tool, exe, url, args.duration, args.runs, warmup=2)
                print("measured %s %s ... %.0f req/s" % (
                    name, size_label,
                    results[(name, size_label)]["requests_sec"]), file=sys.stderr)
            mini_srv.stop()
            nginx_srv.stop()
            servers.clear()

        print("### mini-httpd vs nginx (4 workers each)\n")
        print(header)
        print(sep)
        for size_label in sizes:
            for name in ("mini-httpd", "nginx"):
                print(fmt_row(name + " (4)", size_label, tool,
                              results[(name, size_label)]))
        print()

        if not args.skip_scaling:
            print("### mini-httpd thread scaling (1KB file)\n")
            print(header)
            print(sep)
            url_path = "/file-1KB.bin"
            for threads in (1, 2, 4, 8):
                if threads == 4 and ("mini-httpd", "1KB") in results:
                    r = results[("mini-httpd", "1KB")]
                else:
                    srv = MiniHttpd(mini, www, threads)
                    servers.append(srv)
                    url = "http://127.0.0.1:%d%s" % (srv.port, url_path)
                    r = measure(tool, exe, url, args.scaling_duration,
                                args.scaling_runs, warmup=1)
                    srv.stop()
                    servers.clear()
                print(fmt_row("mini-httpd (%d)" % threads, "1KB", tool, r))
            print()
    finally:
        for srv in servers:
            srv.stop()
        shutil.rmtree(tmp, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
