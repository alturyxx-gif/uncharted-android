"""Summaries, bottleneck diagnoses and comparisons of captures (docs/profiling.md).

Rules kept throughout: a value that was not measured is None and reported as missing; a
diagnosis states its evidence, time range, confidence and what would confirm it; correlation is
never presented as cause.
"""
from __future__ import annotations

import math
from collections import defaultdict

from . import capture as C
from . import stats as S

# Counters worth a rate in summaries (name -> unit description).
KEY_COUNTERS = {
    "pm4_packets": "PM4 packets", "submits": "Vulkan submits", "barriers": "barriers",
    "image_barriers": "image barriers", "passes": "render passes", "pass_switches": "pass switches",
    "buffer_breaks": "pass breaks for buffers", "attachment_loads": "attachment loads",
    "pass_resumes": "passes resumed on the same attachments", "pass_resume_loads": "loads from resumed passes", "rar_barriers_skipped": "read-after-read barriers skipped",
    "attachment_store_none": "read-only depth stores skipped",
    "attachment_stores": "attachment stores", "attachment_clears": "attachment clears",
    "pipeline_compiles": "pipeline compiles", "readback_batches": "readback batches",
    "graphics_pipeline_binds": "guest graphics pipeline binds",
    "graphics_pipeline_rebind_candidates": "matching graphics pipeline handles",
    "graphics_pipeline_binds_skipped": "redundant graphics pipeline binds skipped",
    "compute_pipeline_binds": "guest compute pipeline binds",
    "compute_pipeline_rebind_candidates": "matching compute pipeline handles",
    "compute_pipeline_binds_skipped": "redundant compute pipeline binds skipped",
    "readback_bytes": "readback bytes", "buffer_upload_bytes": "buffer upload bytes",
    "cpu_tables": "tables made on the CPU (eb50d1c7)",
    "attachment_load_none": "attachment loads skipped (first draw overwrites)",
    "image_upload_bytes": "image upload bytes", "tracker_faults": "write faults (tracker)",
    "tex_invalidations": "texture invalidations", "buf_invalidations": "buffer invalidations",
    "hle_calls": "host calls", "jit_blocks": "JIT blocks", "fiber_switches": "fiber switches",
    "mutex_locks": "guest mutex locks", "mutex_slow": "contended mutex locks", "mutex_spun": "contended locks got by spinning",
    "cond_waits": "cond waits", "sem_waits": "blocking semaphore waits",
    "timeline_queries": "timeline queries", "skin_vertices": "skinned vertices",
    "prep_hit": "prepared draws used", "prep_miss": "prepared draws missed",
}
# Cumulative nanosecond counters: ms of waiting per second (sums over threads).
WAIT_COUNTERS = {
    "tick_wait_ns": "waiting for GPU ticks", "sync_recording_ns": "waiting for the recorder",
    "host_copies_wait_ns": "waiting for host copies", "pipe_drain_ns": "draw-pipe drains",
    "mutex_wait_ns": "guest mutex waits", "cond_wait_ns": "guest cond waits (incl. idle)",
    "sem_wait_ns": "guest semaphore waits (incl. idle)", "gpu_idle_ns": "GPU thread idle (no work)",
    "jit_ns": "JIT compiling", "pipeline_ns": "pipeline compiling", "submit_ns": "vkQueueSubmit",
    "t_host_wait": "host waits (stats)", "t_staging": "staging (stats)", "t_resident": "residency (stats)",
    "t_image_create": "image creation (stats)",
}
SOURCES = {
    "gpu": ["gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp (draw/pass setup)",
            "vk_scheduler.cpp (render pass load/store ops)", "texture_cache/image.cpp (image usage, compression)",
            "the GPU labels table: the most expensive passes and shaders"],
    "cp": ["gpu/shadps4/video_core/amdgpu/liverpool.cpp (PM4 processing)",
           "renderer_vulkan/vk_draw_prep.cpp, vk_draw_pipe.h (draw preparation, pipe)",
           "renderer_vulkan/vk_rasterizer.cpp (Draw, BindTextures)"],
    "guest": ["the game's own threads under FEX: src/guest_cpu_fex.cpp (host calls, JIT)",
              "src/runtime_thread.c, runtime_mutex.c, runtime_sema.c, runtime_fiber.c (sync)",
              "the deep mode's host function table"],
    "sync": ["renderer_vulkan/vk_scheduler.cpp (WaitHostCopies, WaitDeferredSignals, ticks)",
             "renderer_vulkan/vk_draw_pipe.h (Drain)", "src/runtime_mutex.c, runtime_sema.c"],
    "compile": ["renderer_vulkan/vk_pipeline_cache.cpp (compiles, async compilation)",
                "the driver pipeline cache (vk_pipeline_cache.cpp, warm cache runs)"],
    "memory": ["gpu/shadps4/video_core/page_manager.cpp (protection, faults)",
               "buffer_cache/buffer_cache.cpp (readbacks, landing)", "texture_cache/texture_cache.cpp (invalidation)"],
    "thermal": ["device: sustained clocks; reduce work per frame or cap the frame rate"],
    "present": ["renderer_vulkan/vk_swapchain.cpp, vk_presenter.cpp (pacing, present mode)",
                "the frame rate cap (bbport.ini fps_limit) and BB_VBLANK_HZ"],
}


# ---------------------------------------------------------------- windows

def detect_loading(cap: C.Capture, slow_ms: float = 150.0, min_s: float = 1.0) -> list:
    """Time ranges that look like loading: runs of frames slower than slow_ms lasting min_s, or
    gaps without frames over min_s. Heuristic: the analysis lists them, never hides them."""
    ft = C.frame_times(cap)
    out, start, last = [], None, None
    for t, ms in ft:
        if ms >= slow_ms:
            if start is None:
                start = t - int(ms * 1e6)
            last = t
        else:
            if start is not None and (last - start) / 1e9 >= min_s:
                out.append((start, last))
            start = None
    if start is not None and (last - start) / 1e9 >= min_s:
        out.append((start, last))
    return out


def select_window(cap: C.Capture, warmup_s: float = 10.0, duration_s: float | None = None,
                  skip_loading: bool = True, start_s: float | None = None) -> dict:
    """The measurement window: from warmup_s (or start_s) after the first frame, for duration_s,
    with loading ranges listed (and left out of frame statistics when skip_loading)."""
    frames = [int(f["ns"]) for f in cap.frames if f.get("ns")]
    if not frames:
        return {"start_ns": None, "end_ns": None, "loading": [], "note": "no frames"}
    first, last = frames[0], frames[-1]
    begin = first + int((start_s if start_s is not None else warmup_s) * 1e9)
    if begin >= last:
        begin = first  # too short for the warmup: everything, flagged
        note = "capture shorter than the warmup: no warmup skipped"
    else:
        note = None
    end = last if duration_s is None else min(last, begin + int(duration_s * 1e9))
    loading = [r for r in detect_loading(cap) if r[1] >= begin and r[0] <= end] if skip_loading else []
    return {"start_ns": begin, "end_ns": end, "loading": loading, "note": note}


def _in_window(t, w):
    if w["start_ns"] is None:
        return True
    if t < w["start_ns"] or t > w["end_ns"]:
        return False
    return not any(a <= t <= b for a, b in w.get("loading", []))


# ---------------------------------------------------------------- summary

def summary(cap: C.Capture, window: dict | None = None) -> dict:
    w = window or select_window(cap)
    cfg = cap.config
    ft_all = C.frame_times(cap)
    ft = [(t, ms) for t, ms in ft_all if _in_window(t, w)]
    ms = [x for _, x in ft]
    cap_fps = _fps_cap(cap)
    budget = 1000.0 / cap_fps if cap_fps else None
    fstats = S.frame_stats(ms, budget)
    shown_ft = [(t, x) for t, x in C.frame_times(cap, "shown") if _in_window(t, w)]
    out: dict = {
        "name": cap.name,
        "path": cap.path,
        "mode": cap.mode_name,
        "game": cfg.get("game"),
        "build": {k[6:]: v for k, v in cfg.items() if k.startswith("build_")},
        "app_version": cfg.get("app_version"),
        "device": " ".join(str(cfg.get(k, "")) for k in ("device_manufacturer", "device_model")).strip() or None,
        "android": cfg.get("android_release"),
        "gpu_driver": cap.info.get("vk_driver"),
        "gpu_driver_info": cap.info.get("vk_driver_info"),
        "render_resolution": cfg.get("render_resolution") or _frame_size(cap),
        "display": cap.info.get("display") or cfg.get("display_pixels"),
        "fps_cap": cap_fps,
        "settings": cfg.get("settings", {}),
        "window": {"start_s": _rel(cap, w["start_ns"]), "end_s": _rel(cap, w["end_ns"]),
                   "loading": [[_rel(cap, a), _rel(cap, b)] for a, b in w.get("loading", [])],
                   "note": w.get("note")},
        "frames": fstats,
        "frames_shown": S.frame_stats([x for _, x in shown_ft], budget) if shown_ft else None,
        "histogram": S.histogram(ms),
    }
    out["gpu"] = _gpu_summary(cap, w, fstats)
    out["cpu"] = _cpu_summary(cap, w)
    out["threads"] = _thread_summary(cap, w)
    out["counters"] = _counter_summary(cap, w, fstats)
    out["telemetry"] = _telemetry_summary(cap, w, fstats)
    out["gpu_labels"] = _labels(cap)
    out["host_functions"] = _hle(cap)
    out["compiles"] = _compiles(cap, w)
    out["quality"] = _quality(cap, w, fstats)
    return out


def _rel(cap, t):
    if t is None or cap.start_ns is None:
        return None
    return round((t - cap.start_ns) / 1e9, 3)


def _fps_cap(cap) -> float | None:
    s = cap.config.get("settings", {}) or {}
    try:
        v = int(str(s.get("fps_limit", "")).strip())
        return float(v) if v > 0 else None
    except ValueError:
        return None


def _frame_size(cap):
    for f in cap.frames[-50:]:
        if f.get("width"):
            return "%dx%d" % (f["width"], f["height"])
    return None


def _gpu_summary(cap, w, fstats) -> dict:
    ev = [g for g in cap.gpu if _in_window(g["ns"], w)]
    valid = [g for g in ev if not g.get("skipped")]
    if not valid:
        return {"available": False,
                "why": "no GPU timestamps (detailed or deep mode with BB_GPU_PROFILE)" if cap.mode in (1, 4)
                else "no GPU frame results in the window"}
    busy = [g["busy_ns"] / 1e6 for g in valid]
    idle = [g["idle_ns"] / 1e6 for g in valid]
    mean_busy = sum(busy) / len(busy)
    mean_idle = sum(idle) / len(idle)
    out = {"available": True, "frames": len(valid), "skipped": len(ev) - len(valid),
           "busy_ms_mean": mean_busy, "busy_ms_p95": S.percentile(busy, 95),
           "idle_ms_mean": mean_idle,
           "busy_share": mean_busy / (mean_busy + mean_idle) if mean_busy + mean_idle > 0 else None}
    if fstats.get("mean_ms"):
        out["busy_vs_frame"] = mean_busy / fstats["mean_ms"]
    # Per profiler frame: the GPU busy for >= 90% of its frame (busy + idle) is GPU-bound there.
    shares = [g["busy_ns"] / (g["busy_ns"] + g["idle_ns"]) for g in valid if g["busy_ns"] + g["idle_ns"] > 0]
    if shares:
        out["gpu_bound_frames_pct"] = 100.0 * sum(1 for x in shares if x >= 0.9) / len(shares)
        out["gpu_starved_frames_pct"] = 100.0 * sum(1 for x in shares if x < 0.7) / len(shares)
    return out


def _cpu_summary(cap, w) -> dict:
    sm = [s for s in cap.samples if _in_window(s["ns"], w) or w["start_ns"] is None]
    if len(sm) < 2:
        return {"available": False}
    dt = (sm[-1]["ns"] - sm[0]["ns"]) / 1e9
    cpu = (sm[-1].get("cpu_ns", 0) - sm[0].get("cpu_ns", 0)) / 1e9
    cores = 8
    return {"available": True, "process_cores_busy": cpu / dt if dt > 0 else None,
            "process_pct_of_device": 100 * cpu / dt / cores if dt > 0 else None, "seconds": dt}


def _thread_summary(cap, w) -> list:
    if not cap.threads:
        return []
    hz = cap.meta.get("hz", 100) or 100
    by_tid = defaultdict(list)
    for t in cap.threads:
        if _in_window(t["ns"], w) or w["start_ns"] is None:
            by_tid[t["tid"]].append(t)
    rows = []
    for tid, seq in by_tid.items():
        if len(seq) < 2:
            continue
        dt = (seq[-1]["ns"] - seq[0]["ns"]) / 1e9
        if dt <= 0:
            continue
        cpu = (seq[-1]["cpu_ticks"] - seq[0]["cpu_ticks"]) / hz
        cores = defaultdict(int)
        for t in seq:
            cores[t.get("core", -1)] += 1
        row = {"tid": tid, "name": seq[-1].get("name"), "cpu_pct": 100 * cpu / dt,
               "cores": dict(sorted(cores.items())), "samples": len(seq)}
        if "runq_wait_ns" in seq[-1] and "runq_wait_ns" in seq[0]:
            row["runq_wait_pct"] = 100 * (seq[-1]["runq_wait_ns"] - seq[0]["runq_wait_ns"]) / 1e9 / dt
        rows.append(row)
    rows.sort(key=lambda r: -r["cpu_pct"])
    return rows[:40]


def _counter_summary(cap, w, fstats) -> dict:
    sm = [s for s in cap.samples if (w["start_ns"] is None or w["start_ns"] <= s["ns"] <= w["end_ns"])]
    if len(sm) < 2 or cap.mode not in (2, 3):
        return {"available": False, "why": "subsystem counters are recorded in detailed and deep modes"}
    dt = (sm[-1]["ns"] - sm[0]["ns"]) / 1e9
    tot = C.counter_totals(sm)
    fps = fstats.get("fps") or 0
    rates = {}
    for k, label in KEY_COUNTERS.items():
        if k in tot:
            rates[k] = {"label": label, "per_s": tot[k] / dt, "per_frame": tot[k] / dt / fps if fps else None}
    waits = {}
    for k, label in WAIT_COUNTERS.items():
        if k in tot:
            waits[k] = {"label": label, "ms_per_s": tot[k] / 1e6 / dt,
                        "ms_per_frame": tot[k] / 1e6 / dt / fps if fps else None}
    derived = {}
    if tot.get("hle_samples"):
        # The mean includes host calls that block (waits, sleeps): not a CPU cost per call. The deep
        # mode's per-function table separates them.
        derived["host_call_mean_us_incl_blocking"] = tot["hle_sample_ns"] / tot["hle_samples"] / 1e3
    if tot.get("fiber_cost_samples"):
        derived["fiber_switch_mean_us"] = tot["fiber_cost_ns"] / tot["fiber_cost_samples"] / 1e3
    if tot.get("mutex_locks"):
        derived["mutex_contended_pct"] = 100 * tot.get("mutex_slow", 0) / tot["mutex_locks"]
    if tot.get("prep_hit", 0) + tot.get("prep_miss", 0):
        derived["prep_hit_pct"] = 100 * tot.get("prep_hit", 0) / (tot.get("prep_hit", 0) + tot.get("prep_miss", 0))
    if tot.get("fetch_hit", 0) + tot.get("fetch_miss", 0):
        derived["fetch_cache_hit_pct"] = 100 * tot["fetch_hit"] / (tot["fetch_hit"] + tot.get("fetch_miss", 0))
    if tot.get("sampler_hit", 0) + tot.get("sampler_miss", 0):
        derived["sampler_cache_hit_pct"] = 100 * tot["sampler_hit"] / (tot["sampler_hit"] + tot.get("sampler_miss", 0))
    if tot.get("viewport_hit", 0) + tot.get("viewport_set", 0):
        derived["viewport_skip_pct"] = 100 * tot["viewport_hit"] / (tot["viewport_hit"] + tot["viewport_set"])
    if tot.get("vertex_layout_hit", 0) + tot.get("vertex_layout_set", 0):
        derived["vertex_layout_skip_pct"] = 100 * tot["vertex_layout_hit"] / (tot["vertex_layout_hit"] + tot["vertex_layout_set"])
    resets = C.counter_rates(sm).get("_resets", {})
    zero = sorted(k for k, v in tot.items() if v == 0 and k in KEY_COUNTERS)
    return {"available": True, "seconds": dt, "rates": rates, "waits": waits, "derived": derived,
            "resets": resets, "zero_in_window": zero}


def _telemetry_summary(cap, w, fstats) -> dict:
    sm = [s for s in cap.samples if w["start_ns"] is None or w["start_ns"] <= s["ns"] <= w["end_ns"]]
    dev = [s["device"] for s in sm if isinstance(s.get("device"), dict)]
    host = [h for h in cap.host if w["start_ns"] is None or "ns" not in h or w["start_ns"] <= h["ns"] <= w["end_ns"]]
    out: dict = {}

    def series(vals):
        vals = [v for v in vals if v is not None]
        if not vals:
            return None
        return {"mean": sum(vals) / len(vals), "min": min(vals), "max": max(vals),
                "first": vals[0], "last": vals[-1]}

    out["battery_c"] = series([d.get("battery_c") for d in dev])
    out["discharge_w"] = series([d.get("discharge_w") for d in dev])
    out["charging"] = any(d.get("plugged") for d in dev) if dev else None
    out["thermal_status"] = series([d.get("thermal_status") for d in dev])
    out["thermal_headroom"] = series([d.get("thermal_headroom") for d in dev])
    out["rss_mb"] = series([s["rss_kb"] / 1024 for s in sm if "rss_kb" in s])
    out["mem_avail_mb"] = series([s["mem_avail_kb"] / 1024 for s in sm if "mem_avail_kb" in s])
    big = [max(s["cpu_khz"][-2:]) / 1000 for s in sm if s.get("cpu_khz")]
    little = [max(s["cpu_khz"][:-2]) / 1000 for s in sm if s.get("cpu_khz") and len(s["cpu_khz"]) > 2]
    out["cpu_big_mhz"] = series(big)
    out["cpu_little_mhz"] = series(little)
    gpu_app = [s["gpu_hz"] / 1e6 for s in sm if "gpu_hz" in s]
    gpu_host = [h["gpu_hz"] / 1e6 for h in host if h.get("gpu_hz")]
    out["gpu_mhz"] = series(gpu_app or gpu_host)
    out["gpu_mhz_source"] = "app" if gpu_app else ("adb" if gpu_host else None)
    busy_app = [s["gpu_busy_pct"] for s in sm if "gpu_busy_pct" in s]
    busy_host = [h["gpu_busy_pct"] for h in host if h.get("gpu_busy_pct") is not None]
    out["gpu_busy_pct"] = series(busy_app or busy_host)
    out["gpu_busy_source"] = "app" if busy_app else ("adb" if busy_host else None)
    out["soc_temp_c"] = series([h.get("soc_max_c") for h in host])
    out["gpu_temp_c"] = series([h.get("gpu_max_c") for h in host])
    unavailable = set()
    for s in sm:
        unavailable.update(s.get("unavailable", []))
    out["unavailable_in_app"] = sorted(unavailable)
    fps = fstats.get("fps")
    if out["discharge_w"] and fps and not out["charging"]:
        out["energy_mj_per_frame"] = out["discharge_w"]["mean"] / fps * 1000
        out["energy_note"] = "battery discharge (whole phone incl. screen), not SoC power"
    else:
        out["energy_mj_per_frame"] = None
        out["energy_note"] = ("charging: battery power is not the device's draw" if out["charging"]
                              else "no battery current reading")
    return out


def _labels(cap) -> list:
    """The most expensive GPU labels from the last 5 s window of each label (deep: per shader)."""
    if not cap.labels:
        return []
    last = {}
    for l in cap.labels:
        last[(l.get("id"), l.get("name"))] = l
    # Windows are 5 s: ms per second = duration / 5 s.
    total = sum(l["duration_ns"] for l in last.values() if "GPU idle" not in str(l.get("name"))) or 1
    rows = [{"name": n, "ms_per_s": l["duration_ns"] / 1e6 / 5.0, "share": l["duration_ns"] / total,
             "segments": l.get("count"), "draws": l.get("draws"), "fragments": l.get("fragments")}
            for (i, n), l in last.items() if "GPU idle" not in str(n)]
    rows.sort(key=lambda r: -r["ms_per_s"])
    return rows[:30]


def _hle(cap) -> list:
    if not cap.hle:
        return []
    top = cap.hle[-1].get("top", [])
    every = cap.hle[-1].get("sample_every", 64)
    return [{"name": t["name"], "sampled_calls": t["samples"], "est_calls": t["samples"] * every,
             "mean_us": t["ns"] / t["samples"] / 1e3 if t["samples"] else None,
             "max_us": t["max_ns"] / 1e3, "est_total_ms": t["ns"] * every / 1e6} for t in top]


def _compiles(cap, w) -> dict:
    ev = [c for c in cap.compiles if _in_window(c["ns"], w) or w["start_ns"] is None]
    return {"count": len(ev), "total_ms": sum(c["duration_ns"] for c in ev) / 1e6,
            "over_16ms": sum(1 for c in ev if c["duration_ns"] > 16.7e6),
            "note": "detailed mode lists compiles of 1 ms or more; deep lists all"}


def _quality(cap, w, fstats) -> dict:
    issues = []
    if cap.truncated_tail:
        issues.append("the last line is cut (still recording, or the app was killed)")
    if cap.bad_lines:
        issues.append("%d unreadable lines" % cap.bad_lines)
    drops = max((s.get("drops", 0) for s in cap.samples), default=0)
    if drops:
        issues.append("%d events dropped (queue full or contended)" % drops)
    if cap.end and cap.end.get("reason") not in ("exit", "control stop"):
        issues.append("recording ended: %s" % cap.end.get("reason"))
    if cap.config.get("frame_stats_resets_counters"):
        issues.append("BB_FRAME_STATS was on: some counters reset every 5 s (handled as resets)")
    if fstats.get("frames", 0) < 300:
        issues.append("few frames in the window (%d): percentiles are rough" % fstats.get("frames", 0))
    if w.get("note"):
        issues.append(w["note"])
    if not cap.shown:
        issues.append("no display timing (VK_GOOGLE_display_timing): frame times are present calls, "
                      "not when the display showed them")
    return {"truncated_tail": cap.truncated_tail, "bad_lines": cap.bad_lines, "dropped_events": drops,
            "unknown_types": cap.unknown_types, "issues": issues, "mode": cap.mode_name,
            "samples": len(cap.samples), "frames_total": len(cap.frames)}


# ---------------------------------------------------------------- bottlenecks

def _diag(kind, title, confidence, evidence, rng, sources, confirm):
    return {"kind": kind, "title": title, "confidence": confidence, "evidence": evidence,
            "time_range_s": rng, "investigate": SOURCES.get(sources, []) if isinstance(sources, str) else sources,
            "confirm_with": confirm}


def bottlenecks(cap: C.Capture, summ: dict | None = None) -> list:
    s = summ or summary(cap)
    out = []
    f = s["frames"]
    rng = [s["window"]["start_s"], s["window"]["end_s"]]
    if not f.get("frames"):
        return [_diag("data", "No frames in the window", "high", ["0 frames"], rng, [],
                      "record during gameplay, longer than the warmup (10 s)")]
    mean = f["mean_ms"]
    gpu = s["gpu"]
    threads = s["threads"]
    counters = s["counters"]
    tel = s["telemetry"]
    cap_fps = s.get("fps_cap")

    # FPS cap / presentation
    if cap_fps and f.get("fps") and f["fps"] >= cap_fps * 0.97:
        ev = ["%.1f FPS against a %d FPS cap" % (f["fps"], cap_fps),
              "p99 %.1f ms against a %.1f ms interval" % (f["p99_ms"], 1000 / cap_fps)]
        if gpu.get("available"):
            ev.append("GPU busy %.1f ms of %.1f ms per frame" % (gpu["busy_ms_mean"], mean))
        out.append(_diag("cap", "Frame rate cap reached: the limit, not the hardware, sets the FPS", "high", ev,
                         rng, "present", "a run with the cap off to see the headroom"))

    # GPU-bound vs CPU-bound (needs GPU timestamps)
    if gpu.get("available"):
        ratio = gpu.get("busy_vs_frame") or 0
        bound = gpu.get("gpu_bound_frames_pct", 0)
        if ratio < 0.85 and bound >= 50 and not (cap_fps and f["fps"] >= cap_fps * 0.97):
            out.append(_diag("gpu", "GPU-bound in %.0f%% of the frames" % bound, "medium",
                             ["GPU busy >= 90%% of its frame in %.0f%% of GPU frames, under 70%% in %.0f%%"
                              % (bound, gpu.get("gpu_starved_frames_pct", 0)),
                              "mean GPU busy %.2f ms against a %.2f ms present interval" % (gpu["busy_ms_mean"], mean)]
                             + ["top GPU label: %s %.1f ms/s" % (l["name"], l["ms_per_s"]) for l in s["gpu_labels"][:3]],
                             rng, "gpu", "a run at a lower render resolution or without the upscaler at the same place"))
        if ratio >= 0.85:
            out.append(_diag("gpu", "GPU-bound: the GPU is busy for most of each frame",
                             "high" if ratio >= 0.93 else "medium",
                             ["GPU busy %.2f ms of a %.2f ms frame (%.0f%%)" % (gpu["busy_ms_mean"], mean, 100 * ratio),
                              "GPU idle %.2f ms per frame" % gpu["idle_ms_mean"]]
                             + ["top GPU label: %s %.2f ms/s" % (l["name"], l["ms_per_s"]) for l in s["gpu_labels"][:3]],
                             rng, "gpu",
                             "deep mode (per-shader GPU time) at the same place; a run at a lower render resolution "
                             "(GPU time should scale with pixels)"))
        elif ratio <= 0.7 and (not cap_fps or f["fps"] < cap_fps * 0.95):
            busiest = threads[0] if threads else None
            ev = ["GPU busy %.2f ms of a %.2f ms frame (%.0f%%): the GPU waits for work" % (gpu["busy_ms_mean"], mean, 100 * ratio)]
            title = "CPU-bound or synchronization-bound: the GPU is starved"
            src = "cp"
            if busiest:
                ev.append("busiest thread: %s at %.0f%% of a core" % (busiest["name"], busiest["cpu_pct"]))
                if busiest["cpu_pct"] >= 85:
                    nm = str(busiest["name"]).lower()
                    if "gpucomm" in nm or "gpu" in nm:
                        title = "Command processing bottleneck: the GPU command thread is saturated"
                        src = "cp"
                    elif "dra" in nm or "prep" in nm or "vkr" in nm or "record" in nm:
                        title = "Draw preparation/recording bottleneck"
                        src = "cp"
                    else:
                        title = "A game thread is saturated (guest code under FEX)"
                        src = "guest"
            out.append(_diag("cpu", title, "medium", ev, rng, src,
                             "deep mode: host function times and scheduler waits for that thread; simpleperf on it"))
    else:
        out.append(_diag("data", "CPU vs GPU cannot be told apart in this capture", "high",
                         ["no GPU timestamps (%s mode)" % s["mode"]], rng, [],
                         "record in detailed mode (GPU time per pass) at the same place"))

    # Thread saturation even without GPU data
    for t in threads[:5]:
        if t["cpu_pct"] >= 90:
            out.append(_diag("thread", "Thread %s runs %.0f%% of a core" % (t["name"], t["cpu_pct"]), "medium",
                             ["cores it ran on (samples): %s" % t["cores"]]
                             + (["run-queue wait %.1f%%" % t["runq_wait_pct"]] if "runq_wait_pct" in t else []),
                             rng, "cp" if "gpu" in str(t["name"]).lower() else "guest",
                             "whether FPS follows this thread: simpleperf, or the deep mode's host functions"))

    # Guest worker contention (deep: run-queue waits)
    contended = [t for t in threads if t.get("runq_wait_pct", 0) >= 10]
    if contended:
        out.append(_diag("contention", "Threads wait for a CPU core (run queue)", "medium",
                         ["%s waited %.0f%% of the time runnable" % (t["name"], t["runq_wait_pct"]) for t in contended[:6]],
                         rng, "guest", "thread placement (BB_AFFINITY_MAP) or fewer busy threads; cpu_place.sh"))

    # Synchronization
    if counters.get("available"):
        waits = counters["waits"]
        heavy = []
        for k in ("tick_wait_ns", "sync_recording_ns", "host_copies_wait_ns", "pipe_drain_ns", "mutex_wait_ns"):
            v = waits.get(k, {}).get("ms_per_frame")
            if v is not None and v >= 0.15 * mean:
                heavy.append("%s: %.2f ms per frame" % (waits[k]["label"], v))
        if heavy:
            out.append(_diag("sync", "Excessive synchronization: threads wait on each other each frame", "medium",
                             heavy + ["(sums over threads; overlapping waits can exceed the frame)"], rng, "sync",
                             "deep mode for which threads wait; a capture with BB_DRAIN_SPIN_US / pipelining toggles"))
        mtx = counters["derived"].get("mutex_contended_pct")
        if mtx is not None and mtx >= 5:
            out.append(_diag("contention", "Guest mutexes are often contended (%.1f%% of locks)" % mtx, "low",
                             ["mutex wait %.2f ms per frame" % waits.get("mutex_wait_ns", {}).get("ms_per_frame", 0)],
                             rng, "guest", "deep mode's host functions (scePthreadMutexLock time)"))
        # Tiler bandwidth: attachments loaded/stored per render pass (each a full-size load or store
        # between tile memory and RAM on Adreno).
        rates = counters["rates"]
        passes = rates.get("passes", {}).get("per_frame")
        loads = rates.get("attachment_loads", {}).get("per_frame")
        stores = rates.get("attachment_stores", {}).get("per_frame")
        if passes and loads is not None and stores is not None and (loads + stores) / passes >= 2.0:
            out.append(_diag("gpu", "Render passes load and store most attachments (tiler bandwidth)", "medium",
                             ["%.0f passes per frame with %.0f attachment loads and %.0f stores (%.1f per pass)"
                              % (passes, loads, stores, (loads + stores) / passes),
                              "%.0f clears per frame: few passes start from a clear" % rates.get("attachment_clears", {}).get("per_frame", 0)],
                             rng, ["gpu/shadps4/video_core/renderer_vulkan/vk_scheduler.cpp (load/store ops of each "
                                   "render pass: load unless clearing, always store)",
                                   "vk_rasterizer.cpp (which targets are read later; depth not needed after the pass)"],
                             "an A/B with DONT_CARE loads for attachments fully overwritten and DONT_CARE stores for "
                             "depth not read later; GPU ms per frame and the labels table before and after"))
        # memory tracking / readbacks
        rf = counters["rates"].get("tracker_faults", {}).get("per_frame")
        rb = counters["rates"].get("readback_bytes", {}).get("per_frame")
        if (rf and rf >= 20) or (rb and rb >= 256 * 1024):
            ev = []
            if rf:
                ev.append("%.0f write faults per frame" % rf)
            if rb:
                ev.append("%.0f KiB read back per frame" % (rb / 1024))
            out.append(_diag("memory", "Memory tracking or readbacks are frequent", "low", ev, rng, "memory",
                             "correlate with stutter frames in the dashboard (fault_ns per flip)"))

    # Compile stutter
    if s["frames"].get("stutters"):
        comp = [c for c in cap.compiles]
        st_times = _stutter_times(cap, s)
        near = 0
        for t in st_times:
            if any(abs(c["ns"] - t) < 150e6 for c in comp):
                near += 1
        if st_times:
            if near:
                out.append(_diag("compile", "Shader/pipeline compiles coincide with %d of %d stutters" % (near, len(st_times)),
                                 "medium" if near >= len(st_times) / 2 else "low",
                                 ["%d compiles in the window, %.0f ms" % (s["compiles"]["count"], s["compiles"]["total_ms"]),
                                  "coincidence within 150 ms, not proof of cause"], rng, "compile",
                                 "a warm-cache run at the same place: stutters that vanish were compiles"))
            else:
                # Episodes: stutters within 1 s of each other. A burst right after a level
                # loads (U3: its loading screen runs at full speed, so it is not detected as
                # loading) reads as one hitch, not as a steady problem.
                episodes = []
                for t in sorted(st_times):
                    if episodes and t - episodes[-1][1] <= 1e9:
                        episodes[-1][1] = t
                        episodes[-1][2] += 1
                    else:
                        episodes.append([t, t, 1])
                evidence = ["worst frame %.1f ms" % f["max_ms"],
                            "%d episode%s: %s" % (len(episodes), "" if len(episodes) == 1 else "s",
                                                  ", ".join("%d at %.1f-%.1f s" % (n, _rel(cap, a), _rel(cap, b))
                                                            for a, b, n in episodes[:8]))]
                if len(episodes) <= 3:
                    evidence.append("all within a few short bursts (loading transitions?): not a steady "
                                    "stutter; check where the capture's level loads happened")
                out.append(_diag("stutter", "%d stutters without compiles nearby (outside loading and "
                                 "the %.0f s after it)" % (len(st_times), LOADING_SETTLE_S), "low",
                                 evidence, rng, "memory",
                                 "detailed mode: fault_ns and wait_ns per flip around those frames"))

    # Thermal
    big = tel.get("cpu_big_mhz")
    gclk = tel.get("gpu_mhz")
    ts = tel.get("thermal_status")
    dropped = lambda x: x and x["max"] and x["last"] < x["max"] * 0.8
    if (ts and ts["max"] >= 2) or dropped(gclk):
        ev = []
        if ts:
            ev.append("Android thermal status up to %d (2 = moderate)" % ts["max"])
        if gclk:
            ev.append("GPU clock peak %.0f MHz, %.0f MHz at the end (%s)" % (gclk["max"], gclk["last"], tel.get("gpu_mhz_source")))
        if big:
            ev.append("fast cores peak %.0f MHz, %.0f MHz at the end (also falls when idle)" % (big["max"], big["last"]))
        fps_trend = _fps_trend(cap, s)
        if fps_trend:
            ev.append("FPS in the first vs last fifth of the window: %.1f -> %.1f" % fps_trend)
        if tel.get("battery_c"):
            ev.append("battery %.1f -> %.1f C" % (tel["battery_c"]["first"], tel["battery_c"]["last"]))
        out.append(_diag("thermal", "Thermal throttling likely", "medium", ev, rng, "thermal",
                         "a sustained run (15 min) with FPS against clocks over time"))
    if not out:
        out.append(_diag("none", "No clear bottleneck found", "low", ["see the summary"], rng, [],
                         "a detailed or deep capture of a heavier scene"))
    return out


def _fps_trend(cap, s):
    if s["window"]["start_s"] is None or cap.start_ns is None:
        return None
    a = cap.start_ns + int(s["window"]["start_s"] * 1e9)
    b = cap.start_ns + int(s["window"]["end_s"] * 1e9)
    ft = [(t, m) for t, m in C.frame_times(cap) if a <= t <= b]
    if len(ft) < 100:
        return None
    n = len(ft) // 5
    f1 = S.fps_from_frame_times([m for _, m in ft[:n]])
    f2 = S.fps_from_frame_times([m for _, m in ft[-n:]])
    return (f1, f2) if f1 and f2 else None


# After a loading screen the level streams in for a moment: its first frames are uneven
# without anything being wrong (U3's museum on the PC: 10 spikes within 0.3 s after the load,
# none in the next minute). Stutters are counted outside loading and this settle time.
LOADING_SETTLE_S = 2.0


def _stutter_times(cap, s):
    w = {"start_ns": None, "end_ns": None, "loading": []}
    if s["window"]["start_s"] is not None and cap.start_ns is not None:
        settle = int(LOADING_SETTLE_S * 1e9)
        w = {"start_ns": cap.start_ns + int(s["window"]["start_s"] * 1e9),
             "end_ns": cap.start_ns + int(s["window"]["end_s"] * 1e9),
             "loading": [(a, b + settle) for a, b in detect_loading(cap)]}
    ft = [(t, m) for t, m in C.frame_times(cap) if _in_window(t, w)]
    return [ft[i][0] for i, _ in S.stutters([m for _, m in ft])]


# ---------------------------------------------------------------- comparison

def compare(a: dict, b: dict) -> dict:
    """Two summaries: b against a (positive = b higher)."""
    warn = []
    for k, label in (("game", "game"), ("render_resolution", "render resolution"), ("fps_cap", "FPS cap"),
                     ("device", "device"), ("mode", "profiling mode")):
        if a.get(k) != b.get(k):
            warn.append("different %s: %s vs %s" % (label, a.get(k), b.get(k)))
    for k in ("upscaler", "fps_limit"):
        if (a.get("settings") or {}).get(k) != (b.get("settings") or {}).get(k):
            warn.append("different setting %s" % k)
    if (a["telemetry"].get("charging")) != (b["telemetry"].get("charging")):
        warn.append("one run was charging: power and heat differ")
    ta, tb = a["telemetry"].get("battery_c"), b["telemetry"].get("battery_c")
    if ta and tb and abs(ta["first"] - tb["first"]) >= 3:
        warn.append("started at different temperatures (%.1f vs %.1f C)" % (ta["first"], tb["first"]))
    ga, gb = a["telemetry"].get("gpu_mhz"), b["telemetry"].get("gpu_mhz")
    if ga and gb and ga["mean"] and abs(gb["mean"] - ga["mean"]) / ga["mean"] > 0.08:
        warn.append("GPU clock differs (%.0f vs %.0f MHz mean): a different thermal state; on a GPU-bound "
                    "scene FPS follows the clock" % (ga["mean"], gb["mean"]))
    rows = []

    def row(label, va, vb, better="higher"):
        if va is None or vb is None:
            rows.append({"metric": label, "a": va, "b": vb, "diff": None, "pct": None, "better": better})
            return
        d = vb - va
        rows.append({"metric": label, "a": va, "b": vb, "diff": d, "pct": 100 * d / va if va else None,
                     "better": better})

    fa, fb = a["frames"], b["frames"]
    row("FPS", fa.get("fps"), fb.get("fps"))
    row("1% low FPS", fa.get("low_1pct_fps"), fb.get("low_1pct_fps"))
    row("0.1% low FPS", fa.get("low_01pct_fps"), fb.get("low_01pct_fps"))
    for p in ("p50_ms", "p90_ms", "p95_ms", "p99_ms", "p99_9_ms"):
        row(p.replace("_ms", "").replace("_", ".") + " frame time (ms)", fa.get(p), fb.get(p), "lower")
    row("stutters", fa.get("stutters"), fb.get("stutters"), "lower")
    if a["gpu"].get("available") and b["gpu"].get("available"):
        row("GPU busy (ms/frame)", a["gpu"]["busy_ms_mean"], b["gpu"]["busy_ms_mean"], "lower")
    row("energy (mJ/frame, battery)", a["telemetry"].get("energy_mj_per_frame"),
        b["telemetry"].get("energy_mj_per_frame"), "lower")
    for key in ("discharge_w", "battery_c", "cpu_big_mhz", "gpu_mhz"):
        sa, sb = a["telemetry"].get(key), b["telemetry"].get(key)
        row(key, sa and sa["mean"], sb and sb["mean"], "lower" if key in ("discharge_w", "battery_c") else "higher")
    ca, cb = a["counters"], b["counters"]
    if ca.get("available") and cb.get("available"):
        for k in sorted(set(ca["rates"]) & set(cb["rates"])):
            row(ca["rates"][k]["label"] + " per frame", ca["rates"][k]["per_frame"], cb["rates"][k]["per_frame"], "lower")
        for k in sorted(set(ca["waits"]) & set(cb["waits"])):
            row(ca["waits"][k]["label"] + " (ms/frame)", ca["waits"][k]["ms_per_frame"], cb["waits"][k]["ms_per_frame"], "lower")
    return {"a": a["name"], "b": b["name"], "warnings": warn, "rows": rows}


def repeated(summaries: list) -> dict:
    """FPS and lows over repeated runs of one configuration: mean and 95% CI."""
    return {k: S.mean_ci([s["frames"].get(k) for s in summaries if s["frames"].get(k) is not None])
            for k in ("fps", "low_1pct_fps", "p99_ms")}


# ---------------------------------------------------------------- series for charts

def series(cap: C.Capture, max_points: int = 4000) -> dict:
    """Time series for the dashboard (seconds since the capture start)."""
    t0 = cap.start_ns or (cap.frames[0]["ns"] if cap.frames else 0)
    ft = C.frame_times(cap)
    frames = [[round((t - t0) / 1e9, 4), round(ms, 3)] for t, ms in ft]
    gpu = [[round((g["ns"] - t0) / 1e9, 3), round(g["busy_ns"] / 1e6, 3), round(g["idle_ns"] / 1e6, 3)]
           for g in cap.gpu if not g.get("skipped")]
    samples = []
    prev = None
    for s in cap.samples:
        row = {"t": round((s["ns"] - t0) / 1e9, 2)}
        d = s.get("device") if isinstance(s.get("device"), dict) else {}
        for k in ("battery_c", "discharge_w", "thermal_status", "thermal_headroom"):
            if d.get(k) is not None:
                row[k] = d[k]
        if s.get("cpu_khz"):
            row["cpu_mhz"] = [round(x / 1000) for x in s["cpu_khz"]]
        for k in ("gpu_hz", "gpu_busy_pct", "rss_kb", "mem_avail_kb"):
            if k in s:
                row[k] = s[k]
        if prev is not None:
            dt = (s["ns"] - prev["ns"]) / 1e9
            if dt > 0:
                row["cpu_cores"] = round((s.get("cpu_ns", 0) - prev.get("cpu_ns", 0)) / 1e9 / dt, 3)
                for k in ("barriers", "passes", "submits", "pipeline_compiles", "tracker_faults", "readback_bytes",
                          "buffer_upload_bytes", "image_upload_bytes", "hle_calls", "jit_blocks", "minflt",
                          "majflt", "vol_ctx", "invol_ctx", "tex_invalidations", "buf_invalidations"):
                    if k in s and k in prev:
                        dv = s[k] - prev[k]
                        row[k] = round((dv if dv >= 0 else s[k]) / dt, 2)
                for k in ("tick_wait_ns", "sync_recording_ns", "host_copies_wait_ns", "pipe_drain_ns", "mutex_wait_ns"):
                    if k in s and k in prev:
                        dv = s[k] - prev[k]
                        row[k.replace("_ns", "_ms")] = round((dv if dv >= 0 else s[k]) / 1e6 / dt, 3)
        prev = s
        samples.append(row)
    host = []
    for h in cap.host:
        if "ns" in h:
            r = {"t": round((h["ns"] - t0) / 1e9, 2)}
            for k in ("gpu_hz", "gpu_busy_pct", "soc_max_c", "gpu_max_c", "battery_c", "discharge_w"):
                if h.get(k) is not None:
                    r[k] = h[k]
            host.append(r)
    flips = []
    pf = None
    for fl in cap.flips:
        if pf is not None:
            flips.append([round((fl["ns"] - t0) / 1e9, 4), fl["draws"] - pf["draws"], fl["dispatches"] - pf["dispatches"],
                          fl["submissions"] - pf["submissions"], fl["read_faults"] - pf["read_faults"],
                          round((fl["fault_ns"] - pf["fault_ns"]) / 1e6, 3), fl["upload_bytes"] - pf["upload_bytes"],
                          round((fl["wait_ns"] - pf["wait_ns"]) / 1e6, 3)])
        pf = fl
    comp = [[round((c["ns"] - t0) / 1e9, 4), round(c["duration_ns"] / 1e6, 2), c.get("name", "")] for c in cap.compiles]
    marks = [[round((m["ns"] - t0) / 1e9, 3), m.get("name", "")] for m in cap.marks]
    loading = [[round((a - t0) / 1e9, 2), round((b - t0) / 1e9, 2)] for a, b in detect_loading(cap)]
    thr = defaultdict(list)
    hz = cap.meta.get("hz", 100) or 100
    lastthr = {}
    for t in cap.threads:
        p = lastthr.get(t["tid"])
        if p:
            dt = (t["ns"] - p["ns"]) / 1e9
            if dt > 0:
                thr[t["tid"]].append([round((t["ns"] - t0) / 1e9, 2), round(100 * (t["cpu_ticks"] - p["cpu_ticks"]) / hz / dt, 1),
                                      t.get("core", -1)])
        lastthr[t["tid"]] = t
    names = {t["tid"]: t.get("name") for t in cap.threads}
    busiest = sorted(thr, key=lambda k: -sum(x[1] for x in thr[k]))[:12]
    return {"t0_ns": t0, "frames": frames, "gpu": gpu, "samples": samples, "host": host, "flips": flips,
            "compiles": comp, "marks": marks, "loading": loading,
            "threads": [{"tid": k, "name": names.get(k), "points": thr[k]} for k in busiest]}
