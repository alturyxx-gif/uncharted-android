"""Terminal summaries and exports: standalone HTML (the dashboard with the data inside, no network),
CSV (frames, samples) and JSON (summary, diagnoses)."""
from __future__ import annotations

import csv
import json
import os

from . import analyze as A
from . import capture as C

HERE = os.path.dirname(os.path.abspath(__file__))


def _f(v, d=1, unit=""):
    if v is None:
        return "n/a"
    if isinstance(v, (int, float)):
        return ("%." + str(d) + "f%s") % (v, unit)
    return str(v)


def text_summary(s: dict) -> str:
    f, g, t, c = s["frames"], s["gpu"], s["telemetry"], s["counters"]
    out = []
    out.append("%s  [%s mode]  %s  %s" % (s["name"], s["mode"], s.get("game") or "?", s.get("device") or ""))
    out.append("  build %s (+%s uncommitted)  %s  render %s  display %s  cap %s" % (
        s["build"].get("revision", "?"), s["build"].get("uncommitted_files", "?"), s.get("gpu_driver") or "driver ?",
        s.get("render_resolution") or "?", s.get("display") or "?", s.get("fps_cap") or "off"))
    w = s["window"]
    out.append("  window %s-%s s%s" % (_f(w["start_s"]), _f(w["end_s"]),
                                       ("  (%d loading ranges skipped)" % len(w["loading"])) if w["loading"] else ""))
    if not f.get("frames"):
        out.append("  no frames in the window")
        return "\n".join(out)
    out.append("")
    out.append("  FPS %s   1%% low %s   0.1%% low %s   frames %d over %s s" % (
        _f(f["fps"]), _f(f["low_1pct_fps"]), _f(f["low_01pct_fps"]), f["frames"], _f(f["duration_s"])))
    out.append("  frame time ms  p50 %s  p90 %s  p95 %s  p99 %s  p99.9 %s  max %s" % tuple(
        _f(f.get(k), 2) for k in ("p50_ms", "p90_ms", "p95_ms", "p99_ms", "p99_9_ms", "max_ms")))
    out.append("  stutters %s (%s ms)%s" % (f.get("stutters"), _f(f.get("stutter_ms_total"), 0),
                                           ("   missed frame budget %d" % f["missed_budget"]) if "missed_budget" in f else ""))
    if s.get("frames_shown"):
        fs = s["frames_shown"]
        out.append("  on the display: FPS %s  p99 %s ms" % (_f(fs.get("fps")), _f(fs.get("p99_ms"), 2)))
    if g.get("available"):
        out.append("  GPU busy %s ms/frame (p95 %s), idle %s ms/frame, %s of the frame time" % (
            _f(g["busy_ms_mean"], 2), _f(g["busy_ms_p95"], 2), _f(g["idle_ms_mean"], 2),
            _f(100 * g["busy_vs_frame"], 0, "%") if g.get("busy_vs_frame") else "n/a"))
    else:
        out.append("  GPU timing: %s" % g.get("why"))
    if s["cpu"].get("available"):
        out.append("  process CPU %s cores busy" % _f(s["cpu"]["process_cores_busy"], 2))
    if s["threads"]:
        out.append("  busiest threads: " + ", ".join("%s %s%%" % (r["name"], _f(r["cpu_pct"], 0)) for r in s["threads"][:6]))
    dev = []
    for k, label, d in (("battery_c", "battery C", 1), ("soc_temp_c", "SoC max C", 1), ("discharge_w", "drain W", 2),
                        ("cpu_big_mhz", "fast cores MHz", 0), ("gpu_mhz", "GPU MHz", 0)):
        v = t.get(k)
        if v:
            dev.append("%s %s->%s" % (label, _f(v["first"], d), _f(v["last"], d)))
    if dev:
        out.append("  device: " + ", ".join(dev))
    if t.get("energy_mj_per_frame") is not None:
        out.append("  energy %s mJ per frame (%s)" % (_f(t["energy_mj_per_frame"], 0), t["energy_note"]))
    else:
        out.append("  energy: n/a (%s)" % t.get("energy_note"))
    if c.get("available"):
        top = sorted(c["rates"].values(), key=lambda r: -(r["per_frame"] or 0))[:8]
        out.append("  per frame: " + ", ".join("%s %s" % (r["label"], _f(r["per_frame"], 0)) for r in top))
        wt = sorted(c["waits"].values(), key=lambda r: -(r["ms_per_frame"] or 0))[:5]
        out.append("  waits ms/frame: " + ", ".join("%s %s" % (r["label"], _f(r["ms_per_frame"], 2)) for r in wt))
        if c["derived"]:
            out.append("  derived: " + ", ".join("%s %s" % (k, _f(v, 2)) for k, v in c["derived"].items()))
    if s["gpu_labels"]:
        out.append("  GPU top: " + ", ".join("%s %s ms/s" % (l["name"][:40], _f(l["ms_per_s"], 1)) for l in s["gpu_labels"][:4]))
    if s["host_functions"]:
        out.append("  host top: " + ", ".join("%s %s us" % (h["name"], _f(h["mean_us"], 1)) for h in s["host_functions"][:5]))
    out.append("  compiles in window: %d (%s ms)" % (s["compiles"]["count"], _f(s["compiles"]["total_ms"], 0)))
    q = s["quality"]["issues"]
    if q:
        out.append("  quality: " + "; ".join(q))
    return "\n".join(out)


def text_bottlenecks(diags: list) -> str:
    out = []
    for d in diags:
        out.append("[%s] %s" % (d["confidence"], d["title"]))
        if d.get("time_range_s"):
            out.append("    range: %s-%s s" % (_f(d["time_range_s"][0]), _f(d["time_range_s"][1])))
        for e in d["evidence"]:
            out.append("    - " + e)
        if d["investigate"]:
            out.append("    look at: " + "; ".join(d["investigate"]))
        out.append("    confirm with: " + d["confirm_with"])
    return "\n".join(out)


def text_compare(c: dict) -> str:
    out = ["%s  ->  %s" % (c["a"], c["b"])]
    for w in c["warnings"]:
        out.append("  WARNING: " + w)
    for r in c["rows"]:
        if r["a"] is None and r["b"] is None:
            continue
        sign = ""
        if r["diff"] is not None:
            good = r["diff"] > 0 if r["better"] == "higher" else r["diff"] < 0
            sign = "better" if good and r["diff"] != 0 else ("worse" if r["diff"] != 0 else "same")
        out.append("  %-44s %12s %12s %10s %8s  %s" % (r["metric"][:44], _f(r["a"], 2), _f(r["b"], 2),
                   _f(r["diff"], 2), (_f(r["pct"], 1) + "%") if r["pct"] is not None else "", sign))
    return "\n".join(out)


def html(summary: dict, series: dict, diags: list, compare: dict | None = None) -> str:
    """The dashboard as one offline file: the data replaces the API."""
    with open(os.path.join(HERE, "dashboard.html"), encoding="utf-8") as f:
        page = f.read()
    data = json.dumps({"summary": summary, "series": series, "bottlenecks": diags, "compare": compare},
                      separators=(",", ":"), default=str).replace("</", "<\\/")
    return page.replace("<script>\n\"use strict\";", "<script>window.__EMBED__=%s;</script>\n<script>\n\"use strict\";" % data, 1)


def write_csv(cap: C.Capture, folder: str) -> list:
    os.makedirs(folder, exist_ok=True)
    t0 = cap.start_ns or 0
    p1 = os.path.join(folder, "frames.csv")
    with open(p1, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["t_s", "frame_ms", "fps"])
        for t, ms in C.frame_times(cap):
            w.writerow(["%.4f" % ((t - t0) / 1e9), "%.3f" % ms, "%.1f" % (1000 / ms)])
    ser = A.series(cap)
    p2 = os.path.join(folder, "samples.csv")
    keys = sorted({k for s in ser["samples"] for k in s if k != "cpu_mhz"})
    with open(p2, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(keys + ["cpu_mhz"])
        for s in ser["samples"]:
            w.writerow([s.get(k, "") for k in keys] + [" ".join(map(str, s.get("cpu_mhz", [])))])
    p3 = os.path.join(folder, "gpu.csv")
    with open(p3, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["t_s", "gpu_busy_ms", "gpu_idle_ms"])
        for row in ser["gpu"]:
            w.writerow(row)
    return [p1, p2, p3]
