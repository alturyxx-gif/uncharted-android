"""Reading a profiler capture (JSONL, docs/profiling.md) into plain Python data.

A capture is written by the game's writer thread (gpu/shim/bb_profile.cpp) as one JSON object per
line. The last line of a capture that is still being written, or of a run that was killed, may be
cut: it is skipped and counted, never an error. Host-side telemetry read over adb by this tool
(adbio.py) goes into a separate host.jsonl next to the capture and is merged here by time.

Everything that was not measured stays None or absent: nothing is filled in with zeros.
"""
from __future__ import annotations

import json
import os
from dataclasses import dataclass, field
from typing import Any, Iterable

# Cumulative counters in "sample" lines (bb_profile.h's metrics and BbStats): rates come from
# differences between samples. A counter that goes down was reset (BB_FRAME_STATS does that for
# some): the difference is then taken from zero and the reset counted.
NOT_COUNTERS = {"type", "ns", "device", "unavailable", "cpu_khz", "rss_kb", "rss_peak_kb",
                "mem_avail_kb", "gpu_hz", "gpu_busy_pct", "image_bytes", "arena_bytes"}


@dataclass
class Capture:
    path: str = ""
    meta: dict = field(default_factory=dict)          # the "meta" line (config = the app's metadata)
    info: dict = field(default_factory=dict)          # "info" lines: key -> value
    frames: list = field(default_factory=list)        # "frame" events (one per present)
    shown: list = field(default_factory=list)         # actual display times (if the driver gives them)
    gpu: list = field(default_factory=list)           # GPU busy/idle per profiler frame
    flips: list = field(default_factory=list)         # guest flips with cumulative renderer counters
    labels: list = field(default_factory=list)        # GPU time per pass/shader over 5 s windows
    compiles: list = field(default_factory=list)      # pipeline/shader compiles (>= 1 ms, all in deep)
    marks: list = field(default_factory=list)         # marks (menu, control file)
    controls: list = field(default_factory=list)      # control commands (pause, resume, ...)
    samples: list = field(default_factory=list)       # once a second: telemetry and counters
    threads: list = field(default_factory=list)       # per-thread CPU/core, once a second (detailed+)
    hle: list = field(default_factory=list)           # top host functions (deep)
    fex: list = field(default_factory=list)           # FEX code cache faults (detailed+)
    pass_resumes: list = field(default_factory=list)  # code that ended passes resumed right after (detailed+)
    pass_break_barriers: list = field(default_factory=list)  # barriers flushed inside a pass, by kind
    host: list = field(default_factory=list)          # host.jsonl: telemetry read over adb
    end: dict | None = None                           # "end" line: why the recording stopped
    bad_lines: int = 0
    truncated_tail: bool = False
    unknown_types: dict = field(default_factory=dict)

    @property
    def mode(self) -> int:
        return int(self.meta.get("mode", 0) or 0)

    @property
    def mode_name(self) -> str:
        return ["off", "light", "detailed", "deep", "benchmark"][self.mode] if 0 <= self.mode <= 4 else "?"

    @property
    def config(self) -> dict:
        c = self.meta.get("config")
        return c if isinstance(c, dict) else {}

    @property
    def start_ns(self) -> int | None:
        return self.meta.get("ns")

    @property
    def name(self) -> str:
        return self.config.get("capture") or os.path.basename(self.path)


def parse_lines(lines: Iterable[str], cap: Capture | None = None) -> Capture:
    cap = cap or Capture()
    lines = list(lines)
    for i, line in enumerate(lines):
        line = line.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
        except json.JSONDecodeError:
            if i == len(lines) - 1:
                cap.truncated_tail = True  # still being written, or the run was killed
            else:
                cap.bad_lines += 1
            continue
        if not isinstance(obj, dict):
            cap.bad_lines += 1
            continue
        add_event(cap, obj)
    return cap


def add_event(cap: Capture, obj: dict) -> None:
    t = obj.get("type")
    if t == "meta":
        cap.meta = obj
    elif t == "info":
        cap.info[str(obj.get("key"))] = obj.get("value")
    elif t == "frame":
        cap.frames.append(obj)
    elif t == "shown":
        cap.shown.append(obj)
    elif t == "gpu":
        cap.gpu.append(obj)
    elif t == "flip":
        cap.flips.append(obj)
    elif t == "label":
        cap.labels.append(obj)
    elif t == "compile":
        cap.compiles.append(obj)
    elif t == "mark":
        cap.marks.append(obj)
    elif t == "control":
        cap.controls.append(obj)
    elif t == "sample":
        cap.samples.append(obj)
    elif t == "thread":
        cap.threads.append(obj)
    elif t == "hle":
        cap.hle.append(obj)
    elif t == "fex":
        cap.fex.append(obj)
    elif t == "pass_resumes":
        cap.pass_resumes.append(obj)
    elif t == "pass_break_barriers":
        cap.pass_break_barriers.append(obj)
    elif t == "host":
        cap.host.append(obj)
    elif t == "end":
        cap.end = obj
    else:
        cap.unknown_types[str(t)] = cap.unknown_types.get(str(t), 0) + 1


def load(path: str) -> Capture:
    """A capture file, or a session folder holding capture.jsonl (and host.jsonl)."""
    if os.path.isdir(path):
        folder = path
        path = os.path.join(folder, "capture.jsonl")
    else:
        folder = os.path.dirname(path)
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        cap = parse_lines(f.read().split("\n"))
    cap.path = path
    host = os.path.join(folder, "host.jsonl")
    if os.path.isfile(host):
        with open(host, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                try:
                    obj = json.loads(line)
                except json.JSONDecodeError:
                    continue
                if isinstance(obj, dict):
                    obj.setdefault("type", "host")
                    cap.host.append(obj)
    return cap


def counter_rates(samples: list, keys: Iterable[str] | None = None) -> dict:
    """Per-second rates of the cumulative counters between consecutive samples.

    Returns {key: [(t_ns, rate_per_s), ...]} and, under "_resets", how often each counter went
    down (a reset). Counters absent from a sample are skipped there, not read as zero."""
    out: dict[str, list] = {}
    resets: dict[str, int] = {}
    prev = None
    for s in samples:
        if prev is not None:
            dt = (s["ns"] - prev["ns"]) / 1e9
            if dt > 0:
                names = keys if keys is not None else s.keys()
                for k in names:
                    if k in NOT_COUNTERS:
                        continue
                    a, b = prev.get(k), s.get(k)
                    if not isinstance(a, (int, float)) or not isinstance(b, (int, float)):
                        continue
                    if isinstance(a, bool) or isinstance(b, bool):
                        continue
                    d = b - a
                    if d < 0:
                        resets[k] = resets.get(k, 0) + 1
                        d = b
                    out.setdefault(k, []).append((s["ns"], d / dt))
        prev = s
    out["_resets"] = resets  # type: ignore[assignment]
    return out


def counter_totals(samples: list, t0: int | None = None, t1: int | None = None) -> dict:
    """The increase of each cumulative counter over [t0, t1] (whole capture by default)."""
    sel = [s for s in samples if (t0 is None or s["ns"] >= t0) and (t1 is None or s["ns"] <= t1)]
    totals: dict[str, float] = {}
    prev = None
    for s in sel:
        if prev is not None:
            for k, b in s.items():
                if k in NOT_COUNTERS or isinstance(b, bool) or not isinstance(b, (int, float)):
                    continue
                a = prev.get(k)
                if not isinstance(a, (int, float)) or isinstance(a, bool):
                    continue
                d = b - a
                totals[k] = totals.get(k, 0) + (d if d >= 0 else b)
        prev = s
    return totals


def frame_times(cap: Capture, use: str = "present") -> list:
    """[(t_ns, ms)] between consecutive frames.

    use="present": the time vkQueuePresentKHR returned (what the app hands to the compositor).
    use="shown": the display's actual present time (VK_GOOGLE_display_timing), when available.
    The first frame and any gap across a pause are left out."""
    if use == "shown":
        times = sorted({int(s["actual"]) for s in cap.shown if s.get("actual")})
    else:
        times = [int(f["ns"]) for f in cap.frames if f.get("ns")]
    pauses = pause_ranges(cap)
    out = []
    for a, b in zip(times, times[1:]):
        if b <= a:
            continue
        if any(p0 <= b and a <= p1 for p0, p1 in pauses):
            continue
        out.append((b, (b - a) / 1e6))
    return out


def pause_ranges(cap: Capture) -> list:
    out, start = [], None
    for c in cap.controls:
        cmd = str(c.get("command", ""))
        if cmd == "pause" and start is None:
            start = c["ns"]
        elif cmd == "resume" and start is not None:
            out.append((start, c["ns"]))
            start = None
    if start is not None:
        out.append((start, 1 << 62))
    return out
