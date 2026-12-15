"""Reproducible benchmark runs on the phone (docs/profiling.md, "Benchmarks").

A run: cool down, set the profiler's environment (mode, variant switches), start the game, play
the input script (e.g. Continue from the menu, then stand still), skip the warmup, mark the
measurement window, record it, stop the app. A/B runs alternate ABBA so heat and drift fall on
both sides alike. Results: per run summaries, per variant mean and 95% interval.
"""
from __future__ import annotations

import json
import os
import time

from . import adbio
from . import analyze as A
from . import session as SS

PRESETS = {
    "quick": {"warmup_s": 20, "measure_s": 60, "mode": 4},
    "standard": {"warmup_s": 30, "measure_s": 180, "mode": 4},
    "sustained": {"warmup_s": 30, "measure_s": 900, "mode": 4, "cooldown_c": 33},
    "efficiency": {"warmup_s": 30, "measure_s": 600, "mode": 4, "fps_limit": 30},
    "detailed": {"warmup_s": 20, "measure_s": 60, "mode": 2},
}
# Input scripts: tokens for the pad file, "wait:<s>" pauses. U3 from boot: the title screen and
# Continue (checked on the S25 Ultra with the copied save; adjust with --input for other saves).
INPUTS = {
    "none": "",
    "u3-continue": "wait:35 cross wait:4 cross wait:3 cross",
    "u2-continue": "wait:35 cross wait:4 cross wait:3 cross",
    "u1-continue": "wait:35 cross wait:4 cross wait:3 cross",
}


def play_input(dev: adbio.Device, script: str, log=print) -> None:
    for tok in script.split():
        if tok.startswith("wait:"):
            time.sleep(float(tok[5:]))
        else:
            log("  press %s" % tok)
            dev.press(tok.replace("+", " "))
            time.sleep(0.4)


def battery_c(dev: adbio.Device) -> float | None:
    """The battery temperature through dumpsys (readable by adb's shell)."""
    out = dev.shell("dumpsys battery | grep -m1 temperature", check=False) or ""
    try:
        return int(out.split(":")[1]) / 10.0
    except (IndexError, ValueError):
        return None


def cooldown(dev: adbio.Device, target_c: float, timeout_s: float = 900, log=print) -> float | None:
    t = battery_c(dev)
    if t is None or t <= target_c:
        return t
    log("  cooling down: battery %.1f C, waiting for %.1f C (at most %d s)" % (t, target_c, timeout_s))
    end = time.time() + timeout_s
    while time.time() < end:
        time.sleep(15)
        t = battery_c(dev)
        if t is not None and t <= target_c:
            break
    return t


def run_once(dev: adbio.Device, name: str, game: str, preset: dict, env: dict, script: str,
             cold: bool = False, log=print) -> str | None:
    if dev.locked():
        raise adbio.AdbError("the phone is locked: unlock it (and keep the screen on) before benchmarking")
    dev.stop_app()
    time.sleep(2)
    if cold:
        # The profiler app's own caches only (shader/pipeline caches and FEX's code cache): a cold start.
        dev.shell("rm -rf %s/home/.local/share/shadPS4/cache %s/home/.cache/fex" % (dev.files, dev.files), check=False)
    if preset.get("fps_limit"):
        set_ini(dev, "fps_limit", str(preset["fps_limit"]))
    values = {"BB_PROFILE": str(preset.get("mode", 4)), "BB_PROFILE_OVERLAY": "0",
              "BB_PAD_FILE": dev.files + "/pad", "BB_TOGGLE_FILE": dev.files + "/toggles.txt"}
    env = dict(env)
    # TOGGLES=<mask>: optimizations switched off (bbport_toggles.h BbToggle bits), read live.
    dev._push_text(str(int(env.pop("TOGGLES", "0"), 0)) + "\n", dev.files + "/toggles.txt")
    values.update(env)
    dev.write_env(values)
    dev.shell("rm -f %s/latest.txt" % dev.profiles, check=False)
    dev.launch(game)
    rec = SS.Recorder(dev, name=name)
    if not rec.attach(timeout=90):
        log("  no capture appeared (is the game running?)")
        return None
    log("  recording into %s" % rec.folder)
    import threading
    th = threading.Thread(target=rec.run, daemon=True)
    th.start()
    play_input(dev, script, log)
    time.sleep(preset["warmup_s"])
    dev.control("mark measure-start")
    t_start = time.time()
    time.sleep(preset["measure_s"])
    dev.control("mark measure-end")
    time.sleep(2)
    rec.stop()
    th.join(timeout=30)
    dev.stop_app()
    meta = SS.read_meta(rec.folder)
    meta.update({"bench": {"game": game, "preset": preset, "env": env, "input": script, "cold": cold,
                           "measure_wall_start": t_start}})
    SS.write_meta(rec.folder, meta)
    return rec.folder


def set_ini(dev: adbio.Device, key: str, value: str) -> None:
    path = dev.files + "/bbport.ini"
    cur = dev.shell("cat %s 2>/dev/null" % path, check=False) or ""
    lines = [l for l in cur.splitlines() if not l.startswith(key + "=")] + ["%s=%s" % (key, value)]
    dev._push_text("\n".join(lines) + "\n", path)


def marked_window(cap) -> dict:
    """The measurement window from the marks a benchmark run wrote (else the default window)."""
    start = next((m["ns"] for m in cap.marks if m.get("name") == "measure-start"), None)
    end = next((m["ns"] for m in cap.marks if m.get("name") == "measure-end"), None)
    if start is None:
        return A.select_window(cap)
    w = A.select_window(cap, warmup_s=0)
    w["start_ns"] = start
    if end is not None:
        w["end_ns"] = end
    w["loading"] = [r for r in w["loading"] if r[1] >= start and (end is None or r[0] <= end)]
    return w


def run(dev, game, preset_name, variants: dict, repeats: int, script: str, name: str,
        cooldown_c: float | None, cold: bool = False, log=print) -> dict:
    preset = dict(PRESETS[preset_name])
    order = []
    keys = list(variants)
    for r in range(repeats):
        seq = keys if (r % 2 == 0 or len(keys) == 1) else list(reversed(keys))  # ABBA
        order.extend((k, r) for k in seq)
    results: dict = {k: [] for k in keys}
    for k, r in order:
        target = cooldown_c if cooldown_c is not None else preset.get("cooldown_c")
        if target is not None:
            cooldown(dev, target, log=log)
        log("run %s #%d (%s, %s)" % (k, r + 1, preset_name, game))
        folder = run_once(dev, "%s-%s-%s-%d" % (name, preset_name, k, r + 1), game, preset, variants[k], script,
                          cold=cold, log=log)
        if folder:
            cap = SS.load(folder)
            s = A.summary(cap, marked_window(cap))
            results[k].append({"folder": folder, "summary": s})
            f = s["frames"]
            log("  %s FPS, 1%% low %s, p99 %s ms" % (_r(f.get("fps")), _r(f.get("low_1pct_fps")), _r(f.get("p99_ms"), 2)))
    out = {"preset": preset_name, "game": game, "variants": {}, "comparisons": []}
    for k, runs in results.items():
        out["variants"][k] = {"runs": [os.path.basename(x["folder"]) for x in runs],
                              "stats": A.repeated([x["summary"] for x in runs])}
    if len(keys) == 2 and results[keys[0]] and results[keys[1]]:
        out["comparisons"].append(A.compare(results[keys[0]][-1]["summary"], results[keys[1]][-1]["summary"]))
    path = os.path.join(SS.home(), "bench-%s-%s.json" % (SS.safe_name(name), time.strftime("%Y%m%d-%H%M%S")))
    with open(path, "w") as f:
        json.dump(out, f, indent=1, default=str)
    out["file"] = path
    return out


def _r(v, d=1):
    return "n/a" if v is None else ("%." + str(d) + "f") % v
