"""Tests for tools/profiler (python3 -m unittest discover -s tools/profiler/tests)."""
import json
import os
import shutil
import sys
import tempfile
import threading
import unittest
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))

from profiler import adbio, analyze as A, bench as B, capture as C, report as R, server as SRV, session as SS, stats as S  # noqa: E402

MS = 1_000_000


def synth(frames=600, frame_ms=16.667, mode=2, gpu_busy=12.0, start=10_000 * MS, cap_fps=60, stutter_at=(),
          samples=True, device=True, compile_at=(), marks=()):
    """A capture as the game writes it."""
    lines = [{"type": "meta", "version": 2, "ns": start, "wall_ms": 1_700_000_000_000, "hz": 100, "mode": mode,
              "overlay": 0, "pid": 1, "config": {"capture": "synthetic.jsonl", "game": "u3",
                                                  "settings": {"fps_limit": str(cap_fps)}, "device_model": "Test"}}]
    lines.append({"type": "info", "ns": start, "id": 0, "key": "vk_driver", "value": "turnip test"})
    t = start + 100 * MS
    for i in range(frames):
        dt = frame_ms * (5 if i in stutter_at else 1)
        t += int(dt * MS)
        lines.append({"type": "frame", "ns": t, "id": i + 1, "present": i, "arg": 0, "width": 1280, "height": 720})
        if mode in (2, 3):
            lines.append({"type": "gpu", "ns": t, "id": i, "busy_ns": int(gpu_busy * MS),
                          "idle_ns": int(max(0.0, dt - gpu_busy) * MS), "segments": 10, "fragments": -1, "skipped": 0})
        if i in compile_at:
            lines.append({"type": "compile", "ns": t - 5 * MS, "id": i, "duration_ns": 40 * MS, "count": 1, "name": "graphics"})
    end = t
    if samples:
        n = int((end - start) / 1e9) + 1
        for k in range(n + 1):
            s = {"type": "sample", "ns": start + k * 1_000_000_000, "cpu_ns": k * 2_000_000_000, "drops": 0,
                 "image_bytes": 0, "arena_bytes": 0, "rss_kb": 1_500_000, "mem_avail_kb": 2_000_000,
                 "cpu_khz": [2000000] * 6 + [4000000, 4000000]}
            if mode in (2, 3):
                s.update({"barriers": k * 60_000, "submits": k * 600, "tick_wait_ns": k * 30 * MS,
                          "mutex_locks": k * 1000, "mutex_slow": k * 10, "mutex_wait_ns": k * MS})
            if device:
                s["device"] = {"src": "app", "battery_c": 30 + k * 0.05, "discharge_w": 9.0, "plugged": 0,
                               "thermal_status": 0}
            lines.append(s)
    for name, at in marks:
        lines.append({"type": "mark", "ns": start + int(at * 1e9), "id": 0, "duration_ns": 0, "count": 1, "name": name})
    lines.sort(key=lambda o: o["ns"] if o["type"] != "meta" else -1)
    return [json.dumps(o) for o in lines]


def write_session(home, sid, lines, host=None):
    d = os.path.join(home, sid)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "capture.jsonl"), "w") as f:
        f.write("\n".join(lines) + "\n")
    if host:
        with open(os.path.join(d, "host.jsonl"), "w") as f:
            f.write("\n".join(json.dumps(h) for h in host) + "\n")
    return d


class Stats(unittest.TestCase):
    def test_percentile_interpolates(self):
        self.assertEqual(S.percentile([1, 2, 3, 4], 50), 2.5)
        self.assertEqual(S.percentile([5], 99), 5)
        self.assertIsNone(S.percentile([], 50))
        self.assertAlmostEqual(S.percentile(list(range(101)), 99), 99.0)

    def test_fps_is_frames_over_time(self):
        # 2 frames of 10 ms and 1 of 40 ms: 3 frames in 60 ms = 50 FPS (not the mean of 100,100,25).
        self.assertAlmostEqual(S.fps_from_frame_times([10, 10, 40]), 50.0)

    def test_lows(self):
        ms = [10.0] * 99 + [100.0]
        self.assertAlmostEqual(S.low_fps(ms, 0.01), 10.0)
        self.assertAlmostEqual(S.low_fps(ms, 0.001), 10.0)  # fewer than 1000 frames: the worst one

    def test_stutters_follow_local_median(self):
        ms = [16.7] * 50 + [80.0] + [16.7] * 50
        self.assertEqual([i for i, _ in S.stutters(ms)], [50])
        self.assertEqual(S.stutters([33.0] * 100), [])  # slow but steady is not stutter

    def test_frame_stats_budget(self):
        st = S.frame_stats([16.7] * 10 + [40.0], budget_ms=16.67)
        self.assertEqual(st["missed_budget"], 1)
        self.assertEqual(st["frames"], 11)

    def test_ci(self):
        ci = S.mean_ci([60, 62, 61, 59])
        self.assertAlmostEqual(ci["mean"], 60.5)
        self.assertLess(ci["ci95"][0], 60.5)
        self.assertEqual(S.mean_ci([])["n"], 0)


class Parsing(unittest.TestCase):
    def test_incomplete_last_line_is_skipped(self):
        lines = synth(frames=10)
        lines[-1] = lines[-1][: len(lines[-1]) // 2]
        cap = C.parse_lines(lines)
        self.assertTrue(cap.truncated_tail)
        self.assertEqual(cap.bad_lines, 0)
        self.assertEqual(cap.meta["mode"], 2)

    def test_bad_middle_line_counted(self):
        lines = synth(frames=10)
        lines.insert(3, "{not json")
        cap = C.parse_lines(lines)
        self.assertEqual(cap.bad_lines, 1)
        self.assertFalse(cap.truncated_tail)

    def test_unknown_types_counted_not_fatal(self):
        cap = C.parse_lines(synth(frames=5) + ['{"type":"future","ns":1}'])
        self.assertEqual(cap.unknown_types, {"future": 1})

    def test_frame_times_skip_pauses(self):
        lines = synth(frames=200)
        cap = C.parse_lines(lines)
        t_mid = cap.frames[100]["ns"]
        cap.controls = [{"ns": t_mid - 1, "command": "pause"}, {"ns": t_mid + 40 * MS, "command": "resume"}]
        n_all = len(C.frame_times(C.parse_lines(lines)))
        self.assertLess(len(C.frame_times(cap)), n_all)


class Counters(unittest.TestCase):
    def test_rates_and_resets(self):
        s = [{"ns": 0, "x": 0}, {"ns": 1_000_000_000, "x": 100}, {"ns": 2_000_000_000, "x": 50},
             {"ns": 3_000_000_000, "x": 150}]
        r = C.counter_rates(s)
        self.assertEqual([v for _, v in r["x"]], [100, 50, 100])  # the drop is a reset: counted from 0
        self.assertEqual(r["_resets"], {"x": 1})

    def test_missing_counter_not_zero(self):
        s = [{"ns": 0, "x": 5}, {"ns": 1_000_000_000}, {"ns": 2_000_000_000, "x": 10}]
        self.assertNotIn("x", C.counter_rates(s) if C.counter_rates(s).get("x") else {})
        tot = C.counter_totals(s)
        self.assertNotIn("x", tot)  # never interpolated through a gap

    def test_flip_correlation_series(self):
        lines = synth(frames=30)
        lines.append(json.dumps({"type": "flip", "ns": 10_200 * MS, "id": 1, "draws": 100, "dispatches": 5, "submissions": 3,
                                 "read_faults": 0, "fault_ns": 0, "upload_bytes": 0, "wait_ns": 0, "queue_cpu_ns": 0}))
        lines.append(json.dumps({"type": "flip", "ns": 10_220 * MS, "id": 2, "draws": 1900, "dispatches": 25,
                                 "submissions": 13, "read_faults": 2, "fault_ns": 3 * MS, "upload_bytes": 4096,
                                 "wait_ns": 2 * MS, "queue_cpu_ns": 0}))
        ser = A.series(C.parse_lines(lines))
        self.assertEqual(ser["flips"][0][1:5], [1800, 20, 10, 2])
        self.assertEqual(ser["flips"][0][5], 3.0)


class Analysis(unittest.TestCase):
    def test_summary_gpu_bound(self):
        cap = C.parse_lines(synth(frames=1500, frame_ms=20.0, gpu_busy=19.5, cap_fps=60))
        s = A.summary(cap)
        self.assertAlmostEqual(s["frames"]["fps"], 50.0, places=1)
        kinds = [d["kind"] for d in A.bottlenecks(cap, s)]
        self.assertIn("gpu", kinds)
        self.assertNotIn("cap", kinds)

    def test_cap_detected(self):
        cap = C.parse_lines(synth(frames=1500, frame_ms=16.667, gpu_busy=8.0, cap_fps=60))
        kinds = [d["kind"] for d in A.bottlenecks(cap)]
        self.assertIn("cap", kinds)

    def test_light_mode_flags_missing_gpu(self):
        cap = C.parse_lines(synth(frames=1500, mode=1))
        s = A.summary(cap)
        self.assertFalse(s["gpu"]["available"])
        self.assertFalse(s["counters"]["available"])
        self.assertIn("data", [d["kind"] for d in A.bottlenecks(cap, s)])

    def test_missing_telemetry_is_none(self):
        cap = C.parse_lines(synth(frames=900, device=False))
        t = A.summary(cap)["telemetry"]
        self.assertIsNone(t["battery_c"])
        self.assertIsNone(t["discharge_w"])
        self.assertIsNone(t["energy_mj_per_frame"])
        self.assertIn("no battery current", t["energy_note"])

    def test_charging_has_no_energy(self):
        lines = [l.replace('"plugged": 0', '"plugged": 2') for l in synth(frames=900)]
        t = A.summary(C.parse_lines(lines))["telemetry"]
        self.assertTrue(t["charging"])
        self.assertIsNone(t["energy_mj_per_frame"])

    def test_compile_stutter_correlation(self):
        cap = C.parse_lines(synth(frames=1500, stutter_at=(800, 1000), compile_at=(800, 1000)))
        kinds = [d["kind"] for d in A.bottlenecks(cap)]
        self.assertIn("compile", kinds)

    def test_compare_and_warnings(self):
        a = A.summary(C.parse_lines(synth(frames=1500, frame_ms=20.0)))
        b = A.summary(C.parse_lines(synth(frames=1500, frame_ms=16.0, cap_fps=30)))
        c = A.compare(a, b)
        fps = next(r for r in c["rows"] if r["metric"] == "FPS")
        self.assertAlmostEqual(fps["pct"], 25.0, places=0)
        self.assertTrue(any("FPS cap" in w for w in c["warnings"]))

    def test_window_and_loading(self):
        lines = synth(frames=1500, stutter_at=tuple(range(700, 760)), frame_ms=16.667)
        cap = C.parse_lines(lines)
        cap2 = C.parse_lines([l.replace('"frame"', '"frame"') for l in lines])
        w = A.select_window(cap, warmup_s=5)
        self.assertGreater(w["start_ns"], cap.frames[0]["ns"])
        # 60 frames of 83 ms in a row: a loading range
        self.assertEqual(len(A.detect_loading(cap2, slow_ms=80, min_s=1.0)), 1)

    def test_benchmark_window_from_marks(self):
        cap = C.parse_lines(synth(frames=1800, marks=(("measure-start", 10.0), ("measure-end", 25.0))))
        w = B.marked_window(cap)
        self.assertEqual(w["start_ns"], 10_000 * MS + 10_000 * MS)
        self.assertEqual(w["end_ns"], 10_000 * MS + 25_000 * MS)
        s = A.summary(cap, w)
        self.assertAlmostEqual(s["frames"]["duration_s"], 15.0, delta=0.1)


class FakeDevice(adbio.Device):
    """adb replaced by a byte buffer that can fail (dropped connection) a set number of times."""

    def __init__(self, data: bytes, fail: int = 0):
        self.data = data
        self.fail = fail
        self.package = "test.pkg"
        self.serial = "fake"
        self.retries = 3
        self.adb = "false"

    def size(self, path):
        return len(self.data)

    def exec_out(self, cmd, timeout=120):
        if self.fail:
            self.fail -= 1
            raise adbio.AdbError("device offline")
        start = int(cmd.split("+")[1].split()[0]) - 1
        return self.data[start:]


class Adb(unittest.TestCase):
    def test_incremental_pull_resumes_after_drop(self):
        d = tempfile.mkdtemp()
        try:
            local = os.path.join(d, "c.jsonl")
            dev = FakeDevice(b'{"type":"meta","ns":1}\n{"type":"fra', fail=0)
            self.assertEqual(dev.pull_incremental("x", local), len(dev.data))
            dev.data += b'me","ns":2}\n'
            dev.fail = 1
            with self.assertRaises(adbio.AdbError):
                dev.pull_incremental("x", local)  # the connection drops: nothing appended
            self.assertEqual(os.path.getsize(local), 35)
            dev.pull_incremental("x", local)  # back: only the missing bytes come
            with open(local, "rb") as f:
                self.assertEqual(f.read(), dev.data)
            self.assertEqual(len(C.load(local).frames), 1)
            dev.data = b'{"type":"meta","ns":9}\n'  # a new, shorter capture: starts over
            dev.pull_incremental("x", local)
            with open(local, "rb") as f:
                self.assertEqual(f.read(), dev.data)
        finally:
            shutil.rmtree(d)

    def test_parse_telemetry_skips_unreadable(self):
        out = "1700000000000000000\n-\n97 %\ncpu-0-0-0 85100\ngpuss-0 70000\nbattery 30500\nbroken\nCPUFREQ\n1000\n2000\n"
        t = adbio.parse_telemetry(out)
        self.assertNotIn("gpu_hz", t)
        self.assertEqual(t["gpu_busy_pct"], 97)
        self.assertEqual(t["soc_max_c"], 85.1)
        self.assertEqual(t["cpu_khz"], [1000, 2000])

    def test_clock_mapping(self):
        meta = {"ns": 5_000_000_000, "wall_ms": 1000}
        self.assertEqual(adbio.device_to_mono(meta, 1000 * MS + 7_000_000_000), 12_000_000_000)
        self.assertIsNone(adbio.device_to_mono({}, 1))


class Server(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.home = tempfile.mkdtemp()
        os.environ["PROFILER_HOME"] = cls.home
        write_session(cls.home, "run-a", synth(frames=1200, frame_ms=20.0))
        write_session(cls.home, "run-b", synth(frames=1200, frame_ms=16.0))
        cls.httpd = SRV.serve("127.0.0.1", 0)
        cls.port = cls.httpd.server_address[1]
        threading.Thread(target=cls.httpd.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()
        shutil.rmtree(cls.home)

    def get(self, path):
        try:
            with urllib.request.urlopen("http://127.0.0.1:%d%s" % (self.port, path)) as r:
                return r.status, r.read()
        except urllib.error.HTTPError as e:
            return e.code, e.read()

    def test_binds_localhost_by_default(self):
        import inspect
        self.assertEqual(inspect.signature(SRV.serve).parameters["host"].default, "127.0.0.1")

    def test_endpoints(self):
        code, body = self.get("/api/captures")
        self.assertEqual(code, 200)
        self.assertEqual({c["id"] for c in json.loads(body)}, {"run-a", "run-b"})
        code, body = self.get("/api/capture/run-a/summary?warmup=2")
        self.assertEqual(code, 200)
        self.assertAlmostEqual(json.loads(body)["frames"]["fps"], 50.0, places=0)
        self.assertEqual(self.get("/api/capture/run-a/series")[0], 200)
        self.assertEqual(self.get("/api/capture/run-a/bottlenecks")[0], 200)
        code, body = self.get("/api/compare?a=run-a&b=run-b")
        self.assertEqual(code, 200)
        self.assertIn("rows", json.loads(body))
        code, body = self.get("/")
        self.assertIn(b"Uncharted profiler", body)
        code, body = self.get("/api/capture/run-a/report.html")
        self.assertIn(b"__EMBED__", body)

    def test_path_safety(self):
        for bad in ("/api/capture/..%2f..%2fetc/summary", "/api/capture/%2Fetc%2Fpasswd/summary",
                    "/api/capture/nope/summary", "/api/compare?a=../x&b=run-a"):
            code, _ = self.get(bad)
            self.assertEqual(code, 404, bad)

    def test_resolve_rejects_unknown(self):
        with self.assertRaises(SystemExit):
            SS.resolve("not-a-session")
        self.assertTrue(SS.resolve("latest").startswith(self.home))


class Reports(unittest.TestCase):
    def test_offline_html_has_no_external_urls(self):
        cap = C.parse_lines(synth(frames=900))
        s = A.summary(cap)
        page = R.html(s, A.series(cap), A.bottlenecks(cap, s))
        self.assertNotIn("http://", page.replace("http://localhost", ""))
        self.assertNotIn("https://", page)
        self.assertIn("__EMBED__", page)
        self.assertNotIn("</script><script>", page.split("__EMBED__")[1][:50])

    def test_text_outputs(self):
        cap = C.parse_lines(synth(frames=900))
        s = A.summary(cap)
        self.assertIn("FPS", R.text_summary(s))
        self.assertTrue(R.text_bottlenecks(A.bottlenecks(cap, s)))


if __name__ == "__main__":
    unittest.main()
