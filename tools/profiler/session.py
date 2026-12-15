"""Local sessions: one folder per capture under PROFILER_HOME (default ~/uncharted-profiles, never
inside the repository): capture.jsonl (pulled from the phone, appended as it grows), host.jsonl
(telemetry read over adb by this tool), session.json (name, device, window, notes).
"""
from __future__ import annotations

import json
import os
import re
import threading
import time

from . import adbio
from . import capture as C

SAFE = re.compile(r"^[A-Za-z0-9._-]{1,120}$")


def home() -> str:
    h = os.environ.get("PROFILER_HOME") or os.path.join(os.path.expanduser("~"), "uncharted-profiles")
    os.makedirs(h, exist_ok=True)
    return h


def safe_name(name: str) -> str:
    n = re.sub(r"[^A-Za-z0-9._-]+", "-", name).strip(".-")[:120]
    return n or "capture"


def sessions() -> list:
    """[(id, folder, mtime)], newest first."""
    h = home()
    rows = []
    for d in os.listdir(h):
        p = os.path.join(h, d)
        if SAFE.match(d) and os.path.isfile(os.path.join(p, "capture.jsonl")):
            rows.append((d, p, os.path.getmtime(os.path.join(p, "capture.jsonl"))))
    rows.sort(key=lambda r: -r[2])
    return rows


def resolve(ident: str) -> str:
    """A session folder from an id, "latest", "latest~1", or a path. Ids are checked against the
    sessions that exist (no path from outside is joined blindly)."""
    if ident.startswith("latest"):
        n = int(ident.split("~")[1]) if "~" in ident else 0
        rows = sessions()
        if len(rows) <= n:
            raise SystemExit("no session %s (%d sessions in %s)" % (ident, len(rows), home()))
        return rows[n][1]
    if os.path.isdir(ident) and os.path.isfile(os.path.join(ident, "capture.jsonl")):
        return ident
    if os.path.isfile(ident):
        return ident
    for sid, folder, _ in sessions():
        if sid == ident:
            return folder
    matches = [r for r in sessions() if ident in r[0]]
    if len(matches) == 1:
        return matches[0][1]
    raise SystemExit("unknown session %r (cli.py list)" % ident)


def read_meta(folder: str) -> dict:
    p = os.path.join(folder, "session.json")
    if os.path.isfile(p):
        with open(p) as f:
            return json.load(f)
    return {}


def write_meta(folder: str, meta: dict) -> None:
    tmp = os.path.join(folder, "session.json.tmp")
    with open(tmp, "w") as f:
        json.dump(meta, f, indent=1)
    os.replace(tmp, os.path.join(folder, "session.json"))


def load(folder: str) -> C.Capture:
    return C.load(folder)


def new_session(name: str, remote_capture: str, dev: adbio.Device) -> str:
    sid = safe_name(name) if name else safe_name(remote_capture.replace(".jsonl", ""))
    folder = os.path.join(home(), sid)
    if os.path.exists(folder) and read_meta(folder).get("remote") != remote_capture:
        sid = "%s-%s" % (sid, time.strftime("%H%M%S"))
        folder = os.path.join(home(), sid)
    os.makedirs(folder, exist_ok=True)
    meta = read_meta(folder)
    meta.update({"id": sid, "remote": remote_capture, "serial": dev.serial, "package": dev.package,
                 "created": meta.get("created") or time.strftime("%Y-%m-%dT%H:%M:%S")})
    write_meta(folder, meta)
    return folder


class Recorder:
    """Pulls the phone's current capture as it grows and samples host telemetry once a second.
    Survives adb dropouts (keeps trying) and app restarts (a new capture name: a new session if
    follow is set, else it stops)."""

    def __init__(self, dev: adbio.Device, name: str | None = None, follow_new: bool = False,
                 telemetry: bool = True, interval: float = 1.0, on_update=None):
        self.dev = dev
        self.name = name
        self.follow_new = follow_new
        self.telemetry = telemetry
        self.interval = interval
        self.on_update = on_update
        self.folder: str | None = None
        self.remote: str | None = None
        self.stop_event = threading.Event()
        self.errors = 0
        self.bytes = 0
        self.last_error: str | None = None
        self.meta_line: dict | None = None

    def attach(self, timeout: float = 120) -> bool:
        """Waits for a capture on the phone (the game writes latest.txt when it starts)."""
        end = time.time() + timeout
        while time.time() < end and not self.stop_event.is_set():
            try:
                latest = self.dev.latest_capture()
                if latest and self.dev.size("%s/%s" % (self.dev.profiles, latest)):
                    self.remote = latest
                    self.folder = new_session(self.name or "", latest, self.dev)
                    return True
            except adbio.AdbError as e:
                self.last_error = str(e)
            time.sleep(1)
        return False

    def step(self) -> None:
        assert self.folder and self.remote
        try:
            latest = self.dev.latest_capture()
            if latest and latest != self.remote:
                if not self.follow_new:
                    self.pull_once()
                    self.stop_event.set()
                    return
                self.remote = latest
                self.folder = new_session("", latest, self.dev)
                self.meta_line = None
            self.pull_once()
            if self.telemetry:
                t = self.dev.telemetry()
                t["host_time"] = time.time()
                if self.meta_line is None:
                    self.meta_line = self._read_meta_line()
                if self.meta_line and t.get("device_realtime_ns"):
                    mono = adbio.device_to_mono(self.meta_line, t["device_realtime_ns"])
                    if mono is not None:
                        t["ns"] = mono
                with open(os.path.join(self.folder, "host.jsonl"), "a") as f:
                    f.write(json.dumps(t) + "\n")
        except adbio.AdbError as e:
            self.errors += 1
            self.last_error = str(e)

    def pull_once(self) -> int:
        n = self.dev.pull_incremental(self.remote, os.path.join(self.folder, "capture.jsonl"))
        self.bytes += n
        return n

    def _read_meta_line(self) -> dict | None:
        p = os.path.join(self.folder, "capture.jsonl")
        try:
            with open(p) as f:
                first = f.readline()
            m = json.loads(first)
            return m if m.get("type") == "meta" else None
        except (OSError, json.JSONDecodeError):
            return None

    def run(self, seconds: float | None = None) -> None:
        end = time.time() + seconds if seconds else None
        while not self.stop_event.is_set() and (end is None or time.time() < end):
            t = time.time()
            self.step()
            if self.on_update:
                self.on_update(self)
            self.stop_event.wait(max(0.0, self.interval - (time.time() - t)))
        if self.folder and self.remote:
            try:
                self.pull_once()
            except adbio.AdbError:
                pass

    def stop(self) -> None:
        self.stop_event.set()
