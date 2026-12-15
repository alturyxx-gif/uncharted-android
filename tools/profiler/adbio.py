"""The phone over adb: device choice, incremental capture download, host-side telemetry, the
profiler app's control file, its environment, game launch and scripted pad input.

Everything here runs on the computer; the game app needs no network permission. A dropped adb
connection (wireless adb sleeps, the phone reboots) is retried: downloads resume from the bytes
already saved.
"""
from __future__ import annotations

import json
import os
import shlex
import subprocess
import time

DEFAULT_PACKAGE = "dev.unchartedandroid.profiler"
ORIGINAL_PACKAGE = "dev.unchartedandroid"
ACTIVITY = "dev.unchartedg2.game.GameActivity"
LAUNCHER = "dev.unchartedg2.game.Launcher"
EXECUTABLES = {"u1": None, "u2": "/app0/big2-ps4_Shipping.elf", "u3": "/app0/big3-ps4_Shipping.elf"}
ENV_BEGIN = "# --- tools/profiler (cli.py config) ---"
ENV_END = "# --- end tools/profiler ---"


class AdbError(RuntimeError):
    pass


def devices(adb: str = "adb") -> list:
    try:
        out = subprocess.run([adb, "devices"], capture_output=True, text=True, timeout=15).stdout
    except (OSError, subprocess.TimeoutExpired) as e:
        raise AdbError("adb not available: %s" % e)
    rows = []
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2:
            rows.append((parts[0], parts[1]))
    return rows


class Device:
    def __init__(self, serial: str | None = None, package: str = DEFAULT_PACKAGE, adb: str = "adb",
                 retries: int = 3):
        self.adb = adb
        self.package = package
        self.retries = retries
        self.serial = serial or os.environ.get("ANDROID_SERIAL") or self._pick()

    def _pick(self) -> str:
        ready = [s for s, state in devices(self.adb) if state == "device"]
        if not ready:
            raise AdbError("no device: connect the phone (adb devices), or pass --serial")
        if len(ready) > 1:
            raise AdbError("several devices (%s): pass --serial" % ", ".join(ready))
        return ready[0]

    # -- plumbing ---------------------------------------------------------------
    def _run(self, args: list, timeout: float = 30, binary: bool = False, check: bool = True):
        last = None
        for attempt in range(self.retries):
            try:
                p = subprocess.run([self.adb, "-s", self.serial] + args, capture_output=True,
                                   timeout=timeout, text=not binary)
            except subprocess.TimeoutExpired as e:
                last = AdbError("adb timed out: %s" % " ".join(args[:3]))
                time.sleep(1 + attempt)
                continue
            err = p.stderr if not binary else p.stderr.decode("utf-8", "replace")
            if p.returncode != 0 and ("device offline" in err or "not found" in err or "no devices" in err
                                      or "closed" in err):
                last = AdbError("adb: %s" % err.strip())
                self._reconnect()
                continue
            if check and p.returncode != 0:
                raise AdbError("adb %s failed: %s" % (" ".join(args[:2]), err.strip()[:300]))
            return p.stdout
        raise last or AdbError("adb failed")

    def _reconnect(self):
        if ":" in self.serial or "._adb-tls-connect" in self.serial:
            subprocess.run([self.adb, "connect", self.serial], capture_output=True, timeout=15)
        time.sleep(2)

    def shell(self, cmd: str, timeout: float = 30, check: bool = True) -> str:
        return self._run(["shell", cmd], timeout=timeout, check=check)

    def exec_out(self, cmd: str, timeout: float = 120) -> bytes:
        return self._run(["exec-out", cmd], timeout=timeout, binary=True)

    @property
    def files(self) -> str:
        return "/sdcard/Android/data/%s/files" % self.package

    @property
    def profiles(self) -> str:
        return self.files + "/profiles"

    # -- state ------------------------------------------------------------------
    def locked(self) -> bool:
        out = self.shell("dumpsys window | grep -m1 isKeyguardShowing", check=False) or ""
        return "isKeyguardShowing=true" in out

    def screen_on(self) -> bool:
        out = self.shell("dumpsys power | grep -m1 mWakefulness=", check=False) or ""
        return "Awake" in out

    def running(self) -> bool:
        return bool((self.shell("pidof %s" % self.package, check=False) or "").strip())

    def installed(self, package: str | None = None) -> bool:
        out = self.shell("pm path %s" % (package or self.package), check=False) or ""
        return "package:" in out

    # -- captures ---------------------------------------------------------------
    def remote_captures(self) -> list:
        """[(name, size)] of the captures on the phone, oldest first."""
        out = self.shell("ls -l %s 2>/dev/null" % shlex.quote(self.profiles), check=False) or ""
        rows = []
        for line in out.splitlines():
            parts = line.split()
            if len(parts) >= 8 and parts[-1].endswith(".jsonl"):
                try:
                    rows.append((parts[-1], int(parts[4])))
                except ValueError:
                    pass
        return sorted(rows)

    def latest_capture(self) -> str | None:
        out = (self.shell("cat %s/latest.txt 2>/dev/null" % self.profiles, check=False) or "").strip()
        return out or None

    def size(self, path: str) -> int | None:
        out = (self.shell("stat -c %%s %s 2>/dev/null" % shlex.quote(path), check=False) or "").strip()
        return int(out) if out.isdigit() else None

    def pull_incremental(self, name: str, local: str) -> int:
        """Appends the capture's bytes the local copy lacks; returns how many came. A remote file
        smaller than the local one is a different capture: the local copy starts over."""
        remote = "%s/%s" % (self.profiles, name)
        have = os.path.getsize(local) if os.path.exists(local) else 0
        size = self.size(remote)
        if size is None:
            return 0
        if size < have:
            have = 0
            open(local, "wb").close()
        if size == have:
            return 0
        data = self.exec_out("tail -c +%d %s" % (have + 1, shlex.quote(remote)))
        data = data[: size - have] if len(data) > size - have else data
        with open(local, "ab") as f:
            f.write(data)
        return len(data)

    # -- control ----------------------------------------------------------------
    def control(self, command: str) -> None:
        """pause | resume | stop | mark <text> (the writer polls the file five times a second)."""
        safe = "".join(c for c in command if c.isalnum() or c in " -_.:") [:150]
        self.shell("mkdir -p %s && echo %s > %s/control" % (self.profiles, shlex.quote(safe), self.profiles))

    def write_env(self, values: dict) -> None:
        """Sets the profiler's lines in the app's env.txt (between markers; the rest is kept).
        The launcher rewrites env.txt when its Play is used: then its own profiler settings count."""
        path = self.files + "/env.txt"
        # Read it twice if needed: an empty read over a flaky (wireless) adb link once made this
        # write only its own lines over the launcher's whole environment.
        size = self.size(path)
        cur = ""
        for _ in range(3):
            cur = self.shell("cat %s" % path, check=False) or ""
            if size is None or len(cur.encode()) >= size * 0.9:
                break
            time.sleep(1)
        else:
            raise AdbError("could not read %s (%s bytes) reliably: not rewriting it" % (path, size))
        lines, skip = [], False
        for line in cur.splitlines():
            if line.strip() == ENV_BEGIN:
                skip = True
                continue
            if line.strip() == ENV_END:
                skip = False
                continue
            if not skip and not any(line.startswith(k + "=") for k in values):
                lines.append(line)
        lines.append(ENV_BEGIN)
        for k, v in values.items():
            if v is not None:
                lines.append("%s=%s" % (k, v))
        lines.append(ENV_END)
        text = "\n".join(lines) + "\n"
        self._push_text(text, path)

    def _push_text(self, text: str, path: str) -> None:
        import tempfile
        with tempfile.NamedTemporaryFile("w", delete=False, suffix=".txt") as f:
            f.write(text)
            tmp = f.name
        try:
            self._run(["push", tmp, path], timeout=30)
        finally:
            os.unlink(tmp)

    def launch(self, game: str = "u3") -> None:
        """Starts the profiler app's game directly (GameActivity; U2/U3 through loadexec.txt, as
        the collection's menu does). The phone must be unlocked: nothing here gets past a lock."""
        if self.locked():
            raise AdbError("the phone is locked: unlock it first")
        exe = EXECUTABLES.get(game)
        if exe:
            self._push_text(exe + "\n", self.files + "/loadexec.txt")
        else:
            self.shell("rm -f %s/loadexec.txt" % self.files, check=False)
        self.shell("am start -n %s/%s" % (self.package, ACTIVITY))

    def stop_app(self) -> None:
        self.shell("am force-stop %s" % self.package, check=False)

    def press(self, tokens: str, hold_s: float = 0.25) -> None:
        """Scripted pad input through BB_PAD_FILE (cli.py config sets it): e.g. "cross"."""
        pad = self.files + "/pad"
        self.shell("echo %s > %s; sleep %.2f; : > %s" % (shlex.quote(tokens), pad, hold_s, pad))

    def screenshot(self, local: str) -> None:
        """The phone's own panel (HWC display 0): with an external display attached, screencap
        without -d wrote its warning into the PNG."""
        ids = self.shell("dumpsys SurfaceFlinger --display-id", check=False) or ""
        disp = ""
        for line in ids.splitlines():
            if "HWC display 0" in line and line.startswith("Display "):
                disp = "-d %s " % line.split()[1]
        with open(local, "wb") as f:
            f.write(self.exec_out("screencap -p %s" % disp, timeout=30))

    # -- host-side telemetry ----------------------------------------------------
    TELEMETRY_CMD = (
        "date +%s%N; "
        "cat /sys/class/kgsl/kgsl-3d0/devfreq/cur_freq 2>/dev/null || echo -; "
        "cat /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage 2>/dev/null || echo -; "
        "for z in /sys/class/thermal/thermal_zone*; do "
        "echo \"$(cat $z/type 2>/dev/null) $(cat $z/temp 2>/dev/null)\"; done; "
        "echo CPUFREQ; cat /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_cur_freq 2>/dev/null; "
        "echo BRIGHTNESS; settings get system screen_brightness 2>/dev/null"
    )

    def telemetry(self) -> dict:
        """One reading of what adb's shell may read and the app may not (GPU clock and busy,
        thermal zones). Fields that fail stay out."""
        out = self.shell(self.TELEMETRY_CMD, timeout=15, check=False) or ""
        return parse_telemetry(out)


def parse_telemetry(out: str) -> dict:
    lines = out.splitlines()
    r: dict = {"type": "host", "src": "adb"}
    if not lines:
        return r
    try:
        r["device_realtime_ns"] = int(lines[0].strip())
    except ValueError:
        pass
    if len(lines) > 1 and lines[1].strip().isdigit():
        r["gpu_hz"] = int(lines[1].strip())
    if len(lines) > 2:
        b = lines[2].replace("%", "").strip()
        if b.isdigit():
            r["gpu_busy_pct"] = int(b)
    cpu, gpu, skin, batt = [], [], [], None
    i = 3
    while i < len(lines) and lines[i].strip() != "CPUFREQ":
        parts = lines[i].split()
        i += 1
        if len(parts) != 2 or not parts[1].lstrip("-").isdigit():
            continue
        name, milli = parts[0], int(parts[1])
        c = milli / 1000.0
        if c < -40 or c > 150:
            continue
        if name.startswith("cpu") or name.startswith("cpuss"):
            cpu.append(c)
        elif name.startswith("gpuss"):
            gpu.append(c)
        elif name.startswith("sys-therm") or "skin" in name:
            skin.append(c)
        elif name == "battery":
            batt = c
    if cpu:
        r["soc_max_c"] = max(cpu)
    if gpu:
        r["gpu_max_c"] = max(gpu)
    if skin:
        r["skin_max_c"] = max(skin)
    if batt is not None:
        r["battery_zone_c"] = batt
    tail = lines[i + 1:]
    if "BRIGHTNESS" in [x.strip() for x in tail]:
        b = [x.strip() for x in tail].index("BRIGHTNESS")
        if b + 1 < len(tail) and tail[b + 1].strip().isdigit():
            r["screen_brightness"] = int(tail[b + 1].strip())  # the screen is part of battery drain
        tail = tail[:b]
    freqs = [int(x) for x in tail if x.strip().isdigit()]
    if freqs:
        r["cpu_khz"] = freqs
    return r


def device_to_mono(meta: dict, realtime_ns: int) -> int | None:
    """A device CLOCK_REALTIME reading as the capture's CLOCK_MONOTONIC, through the meta line
    (both clocks read when the capture started)."""
    if not meta or "wall_ms" not in meta or "ns" not in meta:
        return None
    return int(meta["ns"] + (realtime_ns - meta["wall_ms"] * 1_000_000))
