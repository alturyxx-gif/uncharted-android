"""Frame-time statistics: percentiles, FPS, lows, stutters, histograms, confidence intervals."""
from __future__ import annotations

import math
from typing import Iterable, Sequence


def percentile(values: Sequence[float], p: float) -> float | None:
    """Linear interpolation between closest ranks (numpy's default). None for no data."""
    if not values:
        return None
    v = sorted(values)
    if len(v) == 1:
        return float(v[0])
    k = (len(v) - 1) * p / 100.0
    lo = math.floor(k)
    hi = math.ceil(k)
    if lo == hi:
        return float(v[int(k)])
    return float(v[lo] + (v[hi] - v[lo]) * (k - lo))


def fps_from_frame_times(ms: Sequence[float]) -> float | None:
    """Average FPS: frames divided by the time they took (not the mean of 1000/ms)."""
    total = sum(ms)
    return len(ms) * 1000.0 / total if total > 0 else None


def low_fps(ms: Sequence[float], fraction: float) -> float | None:
    """The "1% low" (fraction=0.01): the FPS over the slowest fraction of frames, as frames over
    their time. With fewer than 1/fraction frames it uses the single slowest frame."""
    if not ms:
        return None
    worst = sorted(ms, reverse=True)
    n = max(1, int(math.ceil(len(worst) * fraction)))
    total = sum(worst[:n])
    return n * 1000.0 / total if total > 0 else None


def frame_stats(ms: Sequence[float], budget_ms: float | None = None) -> dict:
    """Summary of frame times (ms). budget_ms: the frame cap's interval, for missed budgets."""
    ms = [float(x) for x in ms if x is not None and x > 0]
    out: dict = {"frames": len(ms)}
    if not ms:
        return out
    total = sum(ms)
    out.update({
        "duration_s": total / 1000.0,
        "fps": fps_from_frame_times(ms),
        "mean_ms": total / len(ms),
        "low_1pct_fps": low_fps(ms, 0.01),
        "low_01pct_fps": low_fps(ms, 0.001),
        "min_ms": min(ms),
        "max_ms": max(ms),
    })
    for p in (50, 90, 95, 99, 99.9):
        out["p%s_ms" % str(p).replace(".", "_")] = percentile(ms, p)
    mean = out["mean_ms"]
    out["stdev_ms"] = math.sqrt(sum((x - mean) ** 2 for x in ms) / len(ms))
    st = stutters(ms)
    out["stutters"] = len(st)
    out["stutter_ms_total"] = sum(x for _, x in st)
    if budget_ms:
        # Over 1.5x the cap's interval: at least one display refresh missed.
        out["budget_ms"] = budget_ms
        out["missed_budget"] = sum(1 for x in ms if x > budget_ms * 1.5)
    return out


def stutters(ms: Sequence[float], factor: float = 2.0, floor_ms: float = 8.0, window: int = 30) -> list:
    """Frames over `factor` times the median of the `window` frames before them (and over
    floor_ms): [(index, ms)]. A rolling median keeps a scene that is slow overall from counting
    every frame as a stutter."""
    out = []
    hist: list = []
    for i, x in enumerate(ms):
        if len(hist) >= 5:
            med = sorted(hist)[len(hist) // 2]
            if x > factor * med and x > floor_ms:
                out.append((i, x))
        hist.append(x)
        if len(hist) > window:
            hist.pop(0)
    return out


def histogram(ms: Sequence[float], edges: Sequence[float] | None = None) -> list:
    edges = list(edges or [0, 4, 8, 12, 16.7, 20, 25, 33.4, 40, 50, 67, 100, 200, 1e9])
    counts = [0] * (len(edges) - 1)
    for x in ms:
        for i in range(len(edges) - 1):
            if edges[i] <= x < edges[i + 1]:
                counts[i] += 1
                break
    return [{"from": edges[i], "to": edges[i + 1], "count": counts[i]} for i in range(len(counts))]


def mean_ci(values: Sequence[float], z: float | None = None) -> dict:
    """Mean with a 95% confidence interval (Student's t for small samples)."""
    v = [float(x) for x in values if x is not None]
    n = len(v)
    if n == 0:
        return {"n": 0}
    mean = sum(v) / n
    if n == 1:
        return {"n": 1, "mean": mean, "ci95": None, "stdev": None}
    sd = math.sqrt(sum((x - mean) ** 2 for x in v) / (n - 1))
    t = z or _t95(n - 1)
    half = t * sd / math.sqrt(n)
    return {"n": n, "mean": mean, "stdev": sd, "ci95": [mean - half, mean + half]}


def _t95(df: int) -> float:
    table = {1: 12.706, 2: 4.303, 3: 3.182, 4: 2.776, 5: 2.571, 6: 2.447, 7: 2.365, 8: 2.306,
             9: 2.262, 10: 2.228, 12: 2.179, 15: 2.131, 20: 2.086, 30: 2.042}
    if df in table:
        return table[df]
    for k in sorted(table):
        if df < k:
            return table[k]
    return 1.96


def windowed(times: Iterable[tuple], start_ns: int | None, end_ns: int | None) -> list:
    return [(t, x) for t, x in times if (start_ns is None or t >= start_ns) and (end_ns is None or t <= end_ns)]
