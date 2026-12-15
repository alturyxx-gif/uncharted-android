#!/usr/bin/env python3
"""Uncharted profiler: the terminal side (docs/profiling.md).

  python3 tools/profiler/cli.py live [--serve]          follow the running game's capture
  python3 tools/profiler/cli.py record --seconds 60 --name u3-baseline
  python3 tools/profiler/cli.py pull | list | analyze latest | bottlenecks latest
  python3 tools/profiler/cli.py compare <a> <b> | report latest | serve --port 8765
  python3 tools/profiler/cli.py bench --preset quick --game u3 --variant A: --variant B:BB_X=0
Device: the only connected one, or --serial / ANDROID_SERIAL. App: dev.unchartedandroid.profiler.
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import threading
import time

if __package__ in (None, ""):
    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    __package__ = "profiler"  # noqa: A001

from profiler import adbio, analyze as A, bench as BENCH, capture as C, report as R, server as SRV, session as SS  # noqa: E402


def dev_from(args) -> adbio.Device:
    return adbio.Device(serial=args.serial, package=args.package)


def window_args(p):
    p.add_argument("--warmup", type=float, default=10.0, help="seconds after the first frame left out (default 10)")
    p.add_argument("--start", type=float, help="window start, seconds since the capture began")
    p.add_argument("--duration", type=float, help="window length in seconds")
    p.add_argument("--keep-loading", action="store_true", help="count loading screens in the statistics")


def window_for(cap, args):
    if getattr(args, "start", None) is None and any(m.get("name") == "measure-start" for m in cap.marks):
        return BENCH.marked_window(cap)
    return A.select_window(cap, warmup_s=args.warmup, duration_s=args.duration,
                           skip_loading=not args.keep_loading, start_s=args.start)


# ---------------------------------------------------------------- live and recording

class LiveView:
    """Parses only the new complete lines of a growing capture (long sessions stay cheap)."""

    def __init__(self):
        self.cap = C.Capture()
        self.offset = 0
        self.path = None
        self.partial = b""

    def update(self, folder: str):
        path = os.path.join(folder, "capture.jsonl")
        if path != self.path:
            self.__init__()
            self.path = path
        if not os.path.exists(path):
            return
        size = os.path.getsize(path)
        if size < self.offset:
            self.__init__()
            self.path = path
        with open(path, "rb") as f:
            f.seek(self.offset)
            data = self.partial + f.read()
            self.offset = f.tell()
        lines = data.split(b"\n")
        self.partial = lines.pop()
        for line in lines:
            try:
                obj = json.loads(line)
            except ValueError:
                self.cap.bad_lines += 1
                continue
            if isinstance(obj, dict):
                C.add_event(self.cap, obj)
        self.cap.path = path

    def line(self, rec) -> str:
        cap = self.cap
        ft = C.frame_times(cap)
        now = ft[-1][0] if ft else 0
        recent = [ms for t, ms in ft if t >= now - 5e9]
        s = __import__("profiler.stats", fromlist=["x"]).frame_stats(recent)
        gpu = [g for g in cap.gpu[-60:] if not g.get("skipped")]
        dev = next((x["device"] for x in reversed(cap.samples) if isinstance(x.get("device"), dict)), {})
        host = rec.dev and None
        parts = ["%5.1f FPS" % s["fps"] if s.get("fps") else "  --- FPS",
                 "p99 %5.1f ms" % s["p99_ms"] if s.get("p99_ms") else "",
                 "1%% low %4.0f" % s["low_1pct_fps"] if s.get("low_1pct_fps") else ""]
        if gpu:
            parts.append("GPU %.1f/%.1f ms" % (sum(g["busy_ns"] for g in gpu) / len(gpu) / 1e6,
                                               sum(g["idle_ns"] for g in gpu) / len(gpu) / 1e6))
        if dev.get("battery_c") is not None:
            parts.append("bat %.1fC" % dev["battery_c"])
        if dev.get("discharge_w") is not None:
            parts.append("%.1fW" % dev["discharge_w"])
        if dev.get("thermal_status") is not None:
            parts.append("thermal %d" % dev["thermal_status"])
        try:
            with open(os.path.join(rec.folder, "host.jsonl")) as f:
                last = f.readlines()[-1:]
            h = json.loads(last[0]) if last else {}
            if h.get("soc_max_c"):
                parts.append("SoC %.0fC" % h["soc_max_c"])
            if h.get("gpu_hz"):
                parts.append("GPU %dMHz %s%%" % (h["gpu_hz"] // 1000000, h.get("gpu_busy_pct", "?")))
        except (OSError, ValueError, IndexError):
            pass
        parts.append("%.1f MB" % (self.offset / 1048576))
        if rec.errors:
            parts.append("adb errors %d" % rec.errors)
        return "  ".join(p for p in parts if p)


def cmd_live(args, seconds=None, name=None):
    dev = dev_from(args)
    live_state = {"session": None, "running": True}
    view = LiveView()

    def on_update(rec):
        live_state["session"] = os.path.basename(rec.folder) if rec.folder else None
        view.update(rec.folder)
        sys.stdout.write("\r" + view.line(rec)[:160].ljust(160))
        sys.stdout.flush()

    if args.serve:
        httpd = SRV.serve(args.host, args.port, live_state)
        threading.Thread(target=httpd.serve_forever, daemon=True).start()
        print("dashboard: http://%s:%d/ (from another computer: ssh -L %d:127.0.0.1:%d <this host>)" % (
            args.host, args.port, args.port, args.port))
    rec = SS.Recorder(dev, name=name, follow_new=seconds is None, on_update=on_update)
    print("waiting for a capture on %s (%s)..." % (dev.serial, dev.package))
    if not rec.attach(timeout=args.wait):
        print("no capture: is the profiler app running with BB_PROFILE set? (cli.py config --mode 2; launch)")
        return 1
    print("session %s" % rec.folder)
    if seconds:
        dev.control("mark record-start")
    try:
        rec.run(seconds)
    except KeyboardInterrupt:
        rec.stop()
    if seconds:
        try:
            dev.control("mark record-end")
            time.sleep(0.6)
            rec.pull_once()
        except adbio.AdbError:
            pass
    print()
    cap = SS.load(rec.folder)
    if seconds:
        meta = SS.read_meta(rec.folder)
        meta["record_seconds"] = seconds
        SS.write_meta(rec.folder, meta)
    s = A.summary(cap, window_for(cap, args) if seconds is None else _record_window(cap))
    print(R.text_summary(s))
    return 0


def _record_window(cap):
    start = next((m["ns"] for m in cap.marks if m.get("name") == "record-start"), None)
    end = next((m["ns"] for m in reversed(cap.marks) if m.get("name") == "record-end"), None)
    w = A.select_window(cap, warmup_s=0)
    if start:
        w["start_ns"] = start
    if end:
        w["end_ns"] = end
    return w


def cmd_record(args):
    return cmd_live(args, seconds=args.seconds, name=args.name)


def cmd_pull(args):
    dev = dev_from(args)
    remote = dev.remote_captures()
    if not args.all:
        latest = dev.latest_capture()
        remote = [r for r in remote if r[0] == latest] or remote[-1:]
    known = {SS.read_meta(f).get("remote"): f for _, f, _ in SS.sessions()}
    for name, size in remote:
        folder = known.get(name) or SS.new_session("", name, dev)
        n = dev.pull_incremental(name, os.path.join(folder, "capture.jsonl"))
        print("%s: %d new bytes (%d on the phone) -> %s" % (name, n, size, folder))
    return 0


def cmd_list(args):
    if args.remote:
        dev = dev_from(args)
        for name, size in dev.remote_captures():
            print("%-60s %8.1f MB" % (name, size / 1048576))
        return 0
    for sid, folder, mtime in SS.sessions():
        meta = SS.read_meta(folder)
        size = os.path.getsize(os.path.join(folder, "capture.jsonl"))
        print("%-52s %s %7.1f MB  %s" % (sid, time.strftime("%m-%d %H:%M", time.localtime(mtime)), size / 1048576,
                                        meta.get("remote", "")))
    return 0


def cmd_analyze(args):
    cap = SS.load(SS.resolve(args.id))
    s = A.summary(cap, window_for(cap, args))
    if args.json:
        print(json.dumps(s, indent=1, default=str))
    else:
        print(R.text_summary(s))
    return 0


def cmd_bottlenecks(args):
    cap = SS.load(SS.resolve(args.id))
    s = A.summary(cap, window_for(cap, args))
    d = A.bottlenecks(cap, s)
    print(json.dumps(d, indent=1) if args.json else R.text_bottlenecks(d))
    return 0


def cmd_compare(args):
    ca, cb = SS.load(SS.resolve(args.a)), SS.load(SS.resolve(args.b))
    c = A.compare(A.summary(ca, window_for(ca, args)), A.summary(cb, window_for(cb, args)))
    print(json.dumps(c, indent=1, default=str) if args.json else R.text_compare(c))
    return 0


def cmd_report(args):
    folder = SS.resolve(args.id)
    cap = SS.load(folder)
    s = A.summary(cap, window_for(cap, args))
    d = A.bottlenecks(cap, s)
    cmp = None
    if args.against:
        cb = SS.load(SS.resolve(args.against))
        cmp = A.compare(A.summary(cb, window_for(cb, args)), s)
    out_dir = args.out or os.path.join(folder, "report")
    os.makedirs(out_dir, exist_ok=True)
    html = os.path.join(out_dir, "report.html")
    with open(html, "w", encoding="utf-8") as f:
        f.write(R.html(s, A.series(cap), d, cmp))
    with open(os.path.join(out_dir, "summary.json"), "w") as f:
        json.dump({"summary": s, "bottlenecks": d, "compare": cmp}, f, indent=1, default=str)
    csvs = R.write_csv(cap, out_dir)
    print(R.text_summary(s))
    print()
    print(R.text_bottlenecks(d))
    print()
    print("report: %s\njson: %s\ncsv: %s" % (html, os.path.join(out_dir, "summary.json"), ", ".join(csvs)))
    return 0


def cmd_serve(args):
    httpd = SRV.serve(args.host, args.port)
    print("dashboard: http://%s:%d/  (captures in %s)" % (args.host, args.port, SS.home()))
    if args.host == "127.0.0.1":
        print("from another computer: ssh -L %d:127.0.0.1:%d <user>@<this host>, then http://localhost:%d" % (
            args.port, args.port, args.port))
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


# ---------------------------------------------------------------- device setup and control

def cmd_devices(args):
    for serial, state in adbio.devices():
        print(serial, state)
    return 0


def cmd_setup(args):
    """Copies the original app's prepared files, caches and saves into the profiler app (reads only
    from the original; refuses to overwrite the profiler app's saves unless --force)."""
    dev = dev_from(args)
    src = "/sdcard/Android/data/%s/files" % args.source
    dst = dev.files
    if not dev.installed():
        print("%s is not installed" % dev.package)
        return 1
    has_saves = (dev.shell("ls %s/user/savedata 2>/dev/null | head -1" % dst, check=False) or "").strip()
    if has_saves and not args.force:
        print("the profiler app already has saves (%s/user): use --force to replace them" % dst)
        return 1
    script = ("S=%s; T=%s; mkdir -p $T; for f in boot-linked.bin content.bin prepared.txt bbport.ini env-u1.txt "
              "env-u2.txt env-u3.txt; do [ -f $S/$f ] && cp $S/$f $T/$f; done; cp -r $S/u2 $S/u3 $S/patches $S/user $S/home $T/ "
              "2>/dev/null; for f in args.txt args-u1.txt args-u2.txt args-u3.txt env.txt; do [ -f $S/$f ] && "
              "sed 's#/%s/#/%s/#g' $S/$f > $T/$f; done; echo done") % (src, dst, args.source, dev.package)
    print(dev.shell(script, timeout=600).strip())
    dev.shell("appops set %s MANAGE_EXTERNAL_STORAGE allow" % dev.package, check=False)
    print("saves copied: %s" % (dev.shell("ls %s/user/savedata/1 2>/dev/null | wc -l" % dst, check=False) or "").strip())
    return 0


def cmd_config(args):
    dev = dev_from(args)
    values = {"BB_PROFILE": str(args.mode), "BB_PROFILE_OVERLAY": str(args.overlay),
              "BB_PROFILE_START_PAUSED": "1" if args.paused else None,
              "BB_PAD_FILE": dev.files + "/pad", "BB_TOGGLE_FILE": dev.files + "/toggles.txt"}
    for kv in args.env or []:
        k, _, v = kv.partition("=")
        values[k] = v
    dev.write_env(values)
    print("set in %s/env.txt: %s" % (dev.files, ", ".join("%s=%s" % kv for kv in values.items() if kv[1] is not None)))
    return 0


def cmd_launch(args):
    dev = dev_from(args)
    dev.stop_app()
    time.sleep(1)
    # The previous run's name would make record/live attach to the old capture.
    dev.shell("rm -f %s/latest.txt" % dev.profiles, check=False)
    dev.launch(args.game)
    print("started %s (%s)" % (args.game, dev.package))
    if args.input:
        BENCH.play_input(dev, BENCH.INPUTS.get(args.input, args.input))
    return 0


def cmd_control(args):
    dev_from(args).control(" ".join(args.command))
    return 0


def cmd_toggle(args):
    """Switches optimizations off live (BbToggle bits, re-read every 250 ms; 0 = all on). Needs
    BB_TOGGLE_FILE, which config and bench set."""
    dev = dev_from(args)
    mask = int(args.mask, 0)
    dev._push_text("%d\n" % mask, dev.files + "/toggles.txt")
    dev.control("mark toggles-%#x" % mask)
    print("toggles %#x (marked in the capture)" % mask)
    return 0


def cmd_press(args):
    dev_from(args).press(" ".join(args.tokens), args.hold)
    return 0


def cmd_screenshot(args):
    dev_from(args).screenshot(args.out)
    print(args.out)
    return 0


def cmd_bench(args):
    dev = dev_from(args)
    variants = {}
    for v in args.variant or ["A:"]:
        name, _, rest = v.partition(":")
        env = {}
        for kv in filter(None, rest.split(",")):
            k, _, val = kv.partition("=")
            env[k] = val
        variants[name] = env
    script = BENCH.INPUTS.get(args.input, args.input)
    out = BENCH.run(dev, args.game, args.preset, variants, args.repeats, script, args.name, args.cooldown, cold=args.cold)
    print()
    for k, v in out["variants"].items():
        st = v["stats"]
        fps = st.get("fps", {})
        print("%s: %d runs, FPS %s (95%% CI %s), 1%% low %s" % (
            k, len(v["runs"]), _r(fps.get("mean")), fps.get("ci95") and "%.1f-%.1f" % tuple(fps["ci95"]),
            _r(st.get("low_1pct_fps", {}).get("mean"))))
    for c in out["comparisons"]:
        print(R.text_compare(c))
    print("results: %s" % out["file"])
    return 0


def _r(v):
    return "n/a" if v is None else "%.1f" % v


def main(argv=None):
    p = argparse.ArgumentParser(prog="cli.py", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--serial", help="adb device serial (default: the only one, or ANDROID_SERIAL)")
    p.add_argument("--package", default=adbio.DEFAULT_PACKAGE)
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("live", help="follow the running capture in the terminal")
    s.add_argument("--serve", action="store_true", help="also run the dashboard")
    s.add_argument("--host", default="127.0.0.1")
    s.add_argument("--port", type=int, default=8765)
    s.add_argument("--wait", type=float, default=300, help="seconds to wait for a capture")
    window_args(s)
    s.set_defaults(fn=cmd_live)
    s = sub.add_parser("record", help="record N seconds of the running game")
    s.add_argument("--seconds", type=float, default=60)
    s.add_argument("--name", default="")
    s.add_argument("--serve", action="store_true")
    s.add_argument("--host", default="127.0.0.1")
    s.add_argument("--port", type=int, default=8765)
    s.add_argument("--wait", type=float, default=300)
    window_args(s)
    s.set_defaults(fn=cmd_record)
    s = sub.add_parser("pull", help="download captures (only the new bytes)")
    s.add_argument("--all", action="store_true")
    s.set_defaults(fn=cmd_pull)
    s = sub.add_parser("list", help="local sessions (or --remote: on the phone)")
    s.add_argument("--remote", action="store_true")
    s.set_defaults(fn=cmd_list)
    for nm, fn, hlp in (("analyze", cmd_analyze, "summary"), ("bottlenecks", cmd_bottlenecks, "diagnoses")):
        s = sub.add_parser(nm, help=hlp)
        s.add_argument("id", nargs="?", default="latest")
        s.add_argument("--json", action="store_true")
        window_args(s)
        s.set_defaults(fn=fn)
    s = sub.add_parser("compare", help="b against a")
    s.add_argument("a")
    s.add_argument("b")
    s.add_argument("--json", action="store_true")
    window_args(s)
    s.set_defaults(fn=cmd_compare)
    s = sub.add_parser("report", help="HTML (offline), JSON and CSV")
    s.add_argument("id", nargs="?", default="latest")
    s.add_argument("--out")
    s.add_argument("--against", help="also compare with this session")
    window_args(s)
    s.set_defaults(fn=cmd_report)
    s = sub.add_parser("serve", help="the dashboard (127.0.0.1)")
    s.add_argument("--host", default="127.0.0.1")
    s.add_argument("--port", type=int, default=8765)
    s.set_defaults(fn=cmd_serve)
    s = sub.add_parser("devices")
    s.set_defaults(fn=cmd_devices)
    s = sub.add_parser("setup", help="copy game files, caches and saves from the original app")
    s.add_argument("--source", default=adbio.ORIGINAL_PACKAGE)
    s.add_argument("--force", action="store_true")
    s.set_defaults(fn=cmd_setup)
    s = sub.add_parser("config", help="profiling mode/overlay for runs started by launch/bench")
    s.add_argument("--mode", type=int, choices=range(0, 5), default=2)
    s.add_argument("--overlay", type=int, choices=range(0, 4), default=1)
    s.add_argument("--paused", action="store_true")
    s.add_argument("--env", action="append", help="KEY=VALUE (repeatable)")
    s.set_defaults(fn=cmd_config)
    s = sub.add_parser("launch", help="start a game in the profiler app (phone unlocked)")
    s.add_argument("--game", default="u3", choices=["u1", "u2", "u3"])
    s.add_argument("--input", help="an input script name (%s) or tokens" % ", ".join(BENCH.INPUTS))
    s.set_defaults(fn=cmd_launch)
    s = sub.add_parser("control", help="pause | resume | stop | mark <text>")
    s.add_argument("command", nargs="+")
    s.set_defaults(fn=cmd_control)
    s = sub.add_parser("toggle", help="switch optimizations off live: a BbToggle mask (0x4000000000000000 = F22/F27 skips)")
    s.add_argument("mask")
    s.set_defaults(fn=cmd_toggle)
    s = sub.add_parser("press", help="pad buttons (cross, circle, options, up, ...)")
    s.add_argument("tokens", nargs="+")
    s.add_argument("--hold", type=float, default=0.25)
    s.set_defaults(fn=cmd_press)
    s = sub.add_parser("screenshot")
    s.add_argument("out")
    s.set_defaults(fn=cmd_screenshot)
    s = sub.add_parser("bench", help="benchmark runs (A/B alternating)")
    s.add_argument("--preset", default="quick", choices=sorted(BENCH.PRESETS))
    s.add_argument("--game", default="u3", choices=["u1", "u2", "u3"])
    s.add_argument("--variant", action="append", help="NAME:KEY=VAL,KEY=VAL (repeat for A/B)")
    s.add_argument("--repeats", type=int, default=1)
    s.add_argument("--input", default="u3-continue")
    s.add_argument("--name", default="bench")
    s.add_argument("--cooldown", type=float, help="wait for the battery to cool to this C before each run")
    s.add_argument("--cold", action="store_true", help="delete the profiler app's shader and code caches first")
    s.set_defaults(fn=cmd_bench)
    args = p.parse_args(argv)
    try:
        return args.fn(args)
    except adbio.AdbError as e:
        print("adb: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
