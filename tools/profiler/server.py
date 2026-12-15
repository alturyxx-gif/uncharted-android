"""The dashboard's HTTP server: standard library only, 127.0.0.1 by default (reach it from another
computer through an SSH tunnel: ssh -L 8765:127.0.0.1:8765 user@host).

Endpoints (all GET):
  /                                 the dashboard
  /api/captures                     local sessions
  /api/capture/<id>/summary         summary (?warmup=s&skip_loading=0|1&start=s&end=s)
  /api/capture/<id>/series          time series for the charts
  /api/capture/<id>/bottlenecks     diagnoses
  /api/capture/<id>/report.html     standalone report (download)
  /api/compare?a=<id>&b=<id>        b against a
  /api/live                         the live recorder's state (when started with --live)
Capture ids must name an existing session: no path from a request is opened directly.
"""
from __future__ import annotations

import json
import os
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, unquote, urlparse

from . import analyze as A
from . import report as R
from . import session as SS

HERE = os.path.dirname(os.path.abspath(__file__))


class Cache:
    """Parsed captures, reloaded when the file grows (live sessions)."""

    def __init__(self):
        self.lock = threading.Lock()
        self.items: dict = {}

    def get(self, sid: str):
        folder = self.folder(sid)
        path = os.path.join(folder, "capture.jsonl")
        host = os.path.join(folder, "host.jsonl")
        stamp = (os.path.getsize(path), os.path.getsize(host) if os.path.exists(host) else 0)
        with self.lock:
            it = self.items.get(sid)
            if it and it[0] == stamp:
                return it[1]
        cap = SS.load(folder)
        with self.lock:
            self.items[sid] = (stamp, cap)
        return cap

    @staticmethod
    def folder(sid: str) -> str:
        if not SS.SAFE.match(sid):
            raise KeyError(sid)
        for s, folder, _ in SS.sessions():
            if s == sid:
                return folder
        raise KeyError(sid)


def window_from(cap, q):
    warm = float(q.get("warmup", ["10"])[0] or 10)
    skip = q.get("skip_loading", ["1"])[0] != "0"
    start = q.get("start", [None])[0]
    end = q.get("end", [None])[0]
    w = A.select_window(cap, warmup_s=warm, skip_loading=skip,
                        start_s=float(start) if start not in (None, "") else None)
    if end not in (None, "") and cap.start_ns is not None:
        w["end_ns"] = min(w["end_ns"] or 0, cap.start_ns + int(float(end) * 1e9))
    return w


def make_handler(cache: Cache, live: dict):
    class H(BaseHTTPRequestHandler):
        server_version = "uncharted-profiler/1"

        def log_message(self, fmt, *args):
            pass

        def _send(self, code, body, ctype="application/json", extra=None):
            data = body if isinstance(body, bytes) else body.encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            for k, v in (extra or {}).items():
                self.send_header(k, v)
            self.end_headers()
            self.wfile.write(data)

        def _json(self, obj, code=200):
            self._send(code, json.dumps(obj, default=str, separators=(",", ":")))

        def do_GET(self):
            u = urlparse(self.path)
            q = parse_qs(u.query)
            parts = [unquote(p) for p in u.path.split("/") if p]
            try:
                if not parts:
                    with open(os.path.join(HERE, "dashboard.html"), "rb") as f:
                        return self._send(200, f.read(), "text/html; charset=utf-8")
                if parts == ["api", "captures"]:
                    return self._json([{"id": s, "mtime": m} for s, _, m in SS.sessions()])
                if parts == ["api", "live"]:
                    return self._json(dict(live))
                if parts[:2] == ["api", "compare"]:
                    a, b = q.get("a", [""])[0], q.get("b", [""])[0]
                    ca, cb = cache.get(a), cache.get(b)
                    return self._json(A.compare(A.summary(ca, window_from(ca, q)), A.summary(cb, window_from(cb, q))))
                if len(parts) == 4 and parts[:2] == ["api", "capture"]:
                    cap = cache.get(parts[2])
                    what = parts[3]
                    if what == "summary":
                        return self._json(A.summary(cap, window_from(cap, q)))
                    if what == "series":
                        return self._json(A.series(cap))
                    if what == "bottlenecks":
                        s = A.summary(cap, window_from(cap, q))
                        return self._json(A.bottlenecks(cap, s))
                    if what == "report.html":
                        s = A.summary(cap, window_from(cap, q))
                        page = R.html(s, A.series(cap), A.bottlenecks(cap, s))
                        return self._send(200, page, "text/html; charset=utf-8",
                                          {"Content-Disposition": 'attachment; filename="%s-report.html"' % parts[2]})
                return self._json({"error": "not found"}, 404)
            except KeyError:
                return self._json({"error": "unknown capture"}, 404)
            except (ValueError, OSError) as e:
                return self._json({"error": str(e)}, 400)

    return H


def serve(host: str = "127.0.0.1", port: int = 8765, live: dict | None = None):
    live = live if live is not None else {}
    httpd = ThreadingHTTPServer((host, port), make_handler(Cache(), live))
    return httpd
