package dev.unchartedg2.game;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.graphics.Rect;
import android.os.BatteryManager;
import android.os.Build;
import android.os.Bundle;
import android.os.PowerManager;
import android.os.Process;
import android.system.Os;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.FileWriter;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import org.json.JSONObject;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import org.libsdl.app.SDLActivity;

/** SDLActivity running uncharted_pc's loader (libmain.so). Arguments: files/args.txt, one per line
 *  (adb shell: /sdcard/Android/data/dev.unchartedg2.game/files/args.txt); without them the launcher.
 *  sceSystemServiceLoadExec (the collection menu starting U2 or U3, a game going back to the menu)
 *  restarts the app: the port writes files/loadexec.txt (the guest path, then its arguments) and the
 *  next start boots that executable with files/args-u1.txt, args-u2.txt or args-u3.txt (if absent:
 *  args.txt for U1; for U2/U3 args.txt with files/u2 or files/u3 and no patches) and the guest
 *  arguments (--guest-argv). Environment: files/env.txt, then env-u1.txt, env-u2.txt or env-u3.txt
 *  for the game started (KEY=VALUE per line; -KEY removes KEY). */
public class GameActivity extends SDLActivity {
    private final List<String> bootArgs = new ArrayList<>();

    private File dir() {
        File d = getExternalFilesDir(null);
        return d != null ? d : getFilesDir();
    }

    /** The trimmed non-empty lines of a file (# comments left out if asked); none if it is missing. */
    private static List<String> lines(File f, boolean comments) {
        List<String> out = new ArrayList<>();
        try (BufferedReader r = new BufferedReader(new FileReader(f))) {
            for (String line; (line = r.readLine()) != null;) {
                line = line.trim();
                if (!line.isEmpty() && !(comments && line.startsWith("#"))) out.add(line);
            }
        } catch (IOException e) {
            // missing
        }
        return out;
    }

    /** The game of a boot image: its folder (files/u2/boot-linked.bin) or U1 (the collection). */
    private static String gameOf(String bootImage) {
        File parent = new File(bootImage).getParentFile();
        String name = parent != null ? parent.getName() : "";
        return name.equals("u2") || name.equals("u3") ? name : "u1";
    }

    /** U2's or U3's arguments made from U1's: the boot image and content profile from files/u2 or
     *  files/u3, no patches (they are made for one executable). */
    private static List<String> derived(List<String> u1, String d, String game) {
        List<String> out = new ArrayList<>();
        for (int i = 0; i < u1.size(); i++) {
            String a = u1.get(i);
            if (i == 0) {
                out.add(d + "/" + game + "/boot-linked.bin");
            } else if (a.equals("--content-profile") && i + 1 < u1.size()) {
                out.add(a);
                out.add(d + "/" + game + "/content.bin");
                i++;
            } else if (a.equals("--patches") && i + 1 < u1.size()) {
                i++;
            } else {
                out.add(a);
            }
        }
        return out;
    }

    /** The last three logs are kept - bb-probe.log, bb-probe-1.log (the run before it) and
     *  bb-probe-2.log: every start of the game wrote bb-probe.log anew, and a start is also the
     *  collection's menu handing over to a game, the game started again after a crash, or the
     *  system bringing the activity back - the log of the run that crashed was the menu's of the
     *  next start by the time it was copied (issue #39). Once per process, before the native code
     *  opens its log. */
    private static boolean logsRotated;

    private static void rotateLogs(String d) {
        if (logsRotated) return;
        logsRotated = true;
        File log = new File(d, "bb-probe.log");
        if (!log.isFile() || log.length() == 0) return;
        File one = new File(d, "bb-probe-1.log"), two = new File(d, "bb-probe-2.log");
        two.delete();
        one.renameTo(two);
        log.renameTo(one);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        String d = dir().getAbsolutePath();
        new File(d, "user").mkdirs();
        new File(d, "home/.local/share").mkdirs();
        // A pending sceSystemServiceLoadExec: the executable to boot and its guest arguments.
        File loadexec = new File(d, "loadexec.txt");
        List<String> guest = lines(loadexec, false);
        String game = null;
        if (!guest.isEmpty()) {
            loadexec.renameTo(new File(d, "loadexec-last.txt"));
            String exe = new File(guest.get(0)).getName().toLowerCase(Locale.ROOT);
            game = exe.startsWith("big2") ? "u2" : exe.startsWith("big3") ? "u3" : "u1";
            // The menu starts U2 and U3 with "eboot.bin ispartofuccollection"; in that mode U2
            // stays on a gray loading screen (2026-10-21, not understood yet). They start as on
            // their own instead: the path only (loadexec-last.txt keeps the whole request).
            if (!game.equals("u1")) guest = guest.subList(0, 1);
            bootArgs.addAll(lines(new File(d, "args-" + game + ".txt"), true));
            if (bootArgs.isEmpty() && !game.equals("u1") && new File(d, game + "/boot-linked.bin").isFile())
                bootArgs.addAll(derived(lines(new File(d, "args.txt"), true), d, game));
            try (FileWriter w = new FileWriter(new File(d, "guest-argv.txt"))) {
                for (String a : guest) w.write(a + "\n");
            } catch (IOException e) {
                throw new RuntimeException(e);
            }
        }
        if (bootArgs.isEmpty()) bootArgs.addAll(lines(new File(d, "args.txt"), true));
        if (bootArgs.isEmpty()) {
            // Never configured: the launcher finds the game, prepares its files and writes the
            // arguments. SDL starts the game only once the activity resumes, which it will not.
            super.onCreate(savedInstanceState);
            startActivity(new Intent(this, Launcher.class));
            finish();
            return;
        }
        if (!guest.isEmpty()) {
            bootArgs.add("--guest-argv");
            bootArgs.add(d + "/guest-argv.txt");
        }
        if (game == null) game = gameOf(bootArgs.get(0));
        try {
            // The renderer keeps its pipeline cache and settings under $HOME (shadPS4 path_util).
            Os.setenv("HOME", d + "/home", true);
            Os.setenv("XDG_DATA_HOME", d + "/home/.local/share", true);
            Os.setenv("BB_CONFIG", d + "/bbport.ini", true);
            // The collection's shaders the upscaler hooks (docs/upscaler.md; run.py sets the same
            // on a PC): the camera velocity pass, the first compute after the lit scene, the
            // first draw into the display buffer. Without them the port never finds the scene and
            // FSR 3.1 / TAA stay off whatever the panel says. env.txt may override them.
            Os.setenv("BB_VELOCITY_PS", "f4b18264", false);
            Os.setenv("BB_UPSCALE_BEFORE_CS", "aec539f0", false);
            Os.setenv("BB_HUDLESS_PS", "484cdbf5", false);
            // The full-screen passes that rebuild positions from the jittered depth are jittered
            // with it, or they flicker under FSR 3.1 / TAA: the sun shadow pass (upstream 0.3.9's
            // run.py), U1's boat details and U3's London bar surfaces drawn against secondary
            // scene depth (0.3.12's). The renderer has no list of its own.
            Os.setenv("BB_JITTER_PS", "f614041e,b2a42acf,1a08df2d", false);
            // The games' own PlayStation buttons in their prompts: upstream's automatic choice
            // shows keyboard keys until a controller is used, and the touch gamepad is none.
            // BB_BUTTON_PROMPTS=xbox (or auto) in More environment picks another style.
            Os.setenv("BB_BUTTON_PROMPTS", "0", false);
            // Extracted native libraries: hook libraries and custom Vulkan drivers for
            // libadrenotools (BB_VK_DRIVER=libvulkan_freedreno.so selects Turnip).
            Os.setenv("BB_NATIVE_LIB_DIR", getApplicationInfo().nativeLibraryDir, true);
            // sceSystemServiceLoadExec writes its request here (runtime_services.c).
            Os.setenv("BB_LOADEXEC_FILE", d + "/loadexec.txt", true);
            // A memory peek for a hung game (src/probe.c: lines "<address> <length>" moved into
            // the file; the bytes come back in peek.txt.out). A thread polls for the file.
            Os.setenv("BB_PEEK_FILE", d + "/peek.txt", false);
            // files/env.txt: extra environment (KEY=VALUE per line), e.g. BB_DUMP_SHADERS=1; then
            // the started game's env-u1.txt, env-u2.txt or env-u3.txt (-KEY removes KEY).
            for (String name : new String[] {"env.txt", "env-" + game + ".txt"}) {
                for (String line : lines(new File(d, name), true)) {
                    int eq = line.indexOf('=');
                    if (line.startsWith("-")) Os.unsetenv(line.substring(1));
                    else if (eq > 0) Os.setenv(line.substring(0, eq), line.substring(eq + 1), true);
                }
            }
            // Resolve the game selected by the collection menu on every process restart.
            if ("aot".equals(getSharedPreferences("launcher", MODE_PRIVATE).getString("native_cpu", "fex"))) {
                File patch = null;
                for (int i = 1; i + 1 < bootArgs.size(); ++i)
                    if ("--patches".equals(bootArgs.get(i))) patch = new File(bootArgs.get(i + 1));
                AotLibrary.Resolved resolved;
                try {
                    resolved = AotLibrary.resolve(this, game,
                        getSharedPreferences("launcher", MODE_PRIVATE).getString("resolution", "1280x720"),
                        new File(bootArgs.get(0)), patch);
                } catch (Exception e) {
                    // SDL's native entry is started only when the activity resumes.
                    super.onCreate(savedInstanceState);
                    android.widget.Toast.makeText(this, "AOT startup: " + e.getMessage(), android.widget.Toast.LENGTH_LONG).show();
                    startActivity(new Intent(this, Launcher.class));
                    finish();
                    return;
                }
                Os.setenv("BB_CPU", "aot", true);
                Os.setenv("BB_AOT_LIB", resolved.library.getAbsolutePath(), true);
                Os.setenv("BB_AOT_DYNAMIC_RESOLUTION", resolved.dynamicResolution ? "1" : "0", true);
                Os.setenv("BB_AOT_MISS_LOG", d + "/aot-misses-" + game + ".log", true);
                Os.setenv("BB_AOT_EDGE_PROFILE", d + "/aot-edges-" + game + ".log", true);
            } else if (getSharedPreferences("launcher", MODE_PRIVATE).contains("native_cpu")) {
                Os.unsetenv("BB_CPU");
                Os.unsetenv("BB_AOT_LIB");
                Os.unsetenv("BB_AOT_DYNAMIC_RESOLUTION");
            }
            // An instrumented renderer writes cumulative LLVM counters every 30 seconds.
            // Give each game process its own writable file, independent of the telemetry mode.
            if (Os.getenv("LLVM_PROFILE_FILE") == null) {
                File pgo = new File(d, "profiles");
                pgo.mkdirs();
                File raw = new File(pgo, "renderer-" + game + "-" +
                    System.currentTimeMillis() + "-" + android.os.Process.myPid() + ".profraw");
                Os.setenv("LLVM_PROFILE_FILE", raw.getAbsolutePath(), true);
            }
            if (Os.getenv("BB_LSFG_DLL") == null)
                Os.setenv("BB_LSFG_DLL", new File(getFilesDir(), "Lossless.dll").getAbsolutePath(), true);
            setupProfiler(d, game);
        } catch (Exception e) {
            throw new RuntimeException(e);
        }
        rotateLogs(d);
        super.onCreate(savedInstanceState);
        startProfilerTelemetry();
        // The middle of the right edge, where the swipe that opens the panel starts, is kept from
        // the system's back gesture (Android allows at most 200 dp of an edge).
        getWindow().getDecorView().addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> {
            float dp = getResources().getDisplayMetrics().density;
            int width = r - l, height = b - t;
            int edge = Math.max(Math.round(width * 0.04f), Math.round(24 * dp));
            int half = Math.round(100 * dp);
            v.setSystemGestureExclusionRects(Collections.singletonList(
                    new Rect(width - edge, height / 2 - half, width, height / 2 + half)));
        });
    }

    /** Issues #24 and #11: SDL hides the system bars once, when the port creates its window; a game
     *  started again in a new process (U2 or U3 from the collection's menu: Restart below) kept the
     *  status bar on some devices (Retroid Pocket 6, AYN Thor Max), and with the bars shown the
     *  back gesture took the swipe in from the right edge that opens the panel. Hidden again here
     *  whenever the window gets the focus. */
    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (!hasFocus) return;
        WindowInsetsController bars = getWindow().getDecorView().getWindowInsetsController();
        if (bars != null) {
            bars.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            bars.hide(WindowInsets.Type.systemBars());
        }
    }

    /** SDL asks for SCREEN_ORIENTATION_FULL_USER for the port's resizable window (no orientation
     *  hint), which replaces the manifest's sensorLandscape: on a phone, whose natural orientation
     *  is portrait, the game stayed in portrait, stretched (Nothing Phone 3, 2026-11-06); the G2's
     *  natural orientation is landscape. The games are landscape only. */
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
    }

    // ---- The performance profiler (docs/profiling.md) ----

    static native int nativeProfileMode();
    static native void nativeProfileDevice(String json, float temp, float watts, int thermal);
    static native void nativeProfileOverlay(int level);

    /** Captures kept: the newest 40, at most 2 GiB together (the oldest go first). */
    private static final int PROFILE_KEEP = 40;
    private static final long PROFILE_KEEP_BYTES = 2L << 30;

    /** BB_PROFILE (from env.txt, written by the launcher) names this run's capture before the native
     *  libraries load: files/profiles/<time>-<game>-<mode>.jsonl, with the run's metadata in
     *  BB_PROFILE_META and the switches each mode needs. A process per game run (U2 and U3 restart
     *  it), so a capture per run. */
    private void setupProfiler(String d, String game) {
        int mode;
        try {
            String m = Os.getenv("BB_PROFILE");
            mode = m == null ? 0 : Integer.parseInt(m.trim());
        } catch (NumberFormatException e) {
            mode = 0;
        }
        if (mode <= 0 || mode > 4) return;
        File dir = new File(d, "profiles");
        dir.mkdirs();
        pruneProfiles(dir);
        String[] modes = {"off", "light", "detailed", "deep", "benchmark"};
        String g = game != null ? game : "u1";
        String stamp = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new java.util.Date());
        String name = stamp + "-" + g + "-" + modes[mode] + ".jsonl";
        for (int i = 2; new File(dir, name).exists(); i++)
            name = stamp + "-" + g + "-" + modes[mode] + "-" + i + ".jsonl";
        File capture = new File(dir, name);
        try {
            if (Os.getenv("BB_PROFILE_PATH") == null) Os.setenv("BB_PROFILE_PATH", capture.getAbsolutePath(), true);
            Os.setenv("BB_PROFILE_CONTROL", new File(dir, "control").getAbsolutePath(), true);
            // GPU timestamps: per pass (detailed) or per pixel shader run (deep); the user's own
            // BB_GPU_PROFILE stays. BB_FRAME_STATS is left alone: it resets some counters every 5 s
            // (the capture's meta says when it is on).
            if (mode == 2) Os.setenv("BB_GPU_PROFILE", "1", false);
            if (mode == 3) Os.setenv("BB_GPU_PROFILE", "2", false);
            Os.setenv("BB_PROFILE_META", profileMeta(d, g, mode, name).toString(), true);
            try (FileWriter w = new FileWriter(new File(dir, "latest.txt"))) {
                w.write(name + "\n");
            }
        } catch (Exception e) {
            android.util.Log.w("bbprofile", "profiler setup failed", e);
        }
    }

    private static void pruneProfiles(File dir) {
        File[] list = dir.listFiles((x, n) -> n.endsWith(".jsonl"));
        if (list == null) return;
        java.util.Arrays.sort(list, (a, b) -> b.getName().compareTo(a.getName())); // newest first
        long bytes = 0;
        for (int i = 0; i < list.length; i++) {
            bytes += list[i].length();
            if (i >= PROFILE_KEEP - 1 || bytes > PROFILE_KEEP_BYTES) list[i].delete();
        }
    }

    private JSONObject profileMeta(String d, String game, int mode, String name) throws Exception {
        JSONObject m = new JSONObject();
        m.put("capture", name);
        m.put("game", game);
        m.put("cpu_backend", "aot".equals(Os.getenv("BB_CPU")) ? "aot" : "fex");
        m.put("executable", bootArgs.isEmpty() ? "" : new File(bootArgs.get(0)).getName());
        m.put("guest_argv", String.join(" ", lines(new File(d, "guest-argv.txt"), false)));
        m.put("profile_mode", mode);
        m.put("app_id", getPackageName());
        try {
            android.content.pm.PackageInfo pi = getPackageManager().getPackageInfo(getPackageName(), 0);
            m.put("app_version", pi.versionName);
            m.put("app_version_code", pi.getLongVersionCode());
        } catch (Exception e) {
            m.put("app_version", "unknown");
        }
        // The build's source revision and compiler flags (build_all.sh writes assets/build.txt).
        try (java.io.InputStream in = getAssets().open("build.txt")) {
            byte[] b = in.readAllBytes();
            for (String line : new String(b, "UTF-8").split("\n")) {
                int eq = line.indexOf('=');
                if (eq > 0) m.put("build_" + line.substring(0, eq).trim(), line.substring(eq + 1).trim());
            }
        } catch (Exception e) {
            m.put("build_revision", "unknown");
        }
        m.put("device_manufacturer", Build.MANUFACTURER);
        m.put("device_model", Build.MODEL);
        m.put("device", Build.DEVICE);
        if (Build.VERSION.SDK_INT >= 31) m.put("soc", Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL);
        m.put("android_release", Build.VERSION.RELEASE);
        m.put("android_sdk", Build.VERSION.SDK_INT);
        m.put("page_size", Os.sysconf(android.system.OsConstants._SC_PAGESIZE));
        android.util.DisplayMetrics dm = new android.util.DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        m.put("display_pixels", Math.max(dm.widthPixels, dm.heightPixels) + "x" + Math.min(dm.widthPixels, dm.heightPixels));
        m.put("display_refresh_hz", getWindowManager().getDefaultDisplay().getRefreshRate());
        // Render resolution: the byte patches' size (args: --patches .../u3-1280x720.bin).
        for (int i = 0; i + 1 < bootArgs.size(); i++)
            if (bootArgs.get(i).equals("--patches")) {
                java.util.regex.Matcher r = java.util.regex.Pattern.compile("(\\d+x\\d+)").matcher(bootArgs.get(i + 1));
                if (r.find()) m.put("render_resolution", r.group(1));
            }
        // The game's settings (bbport.ini: FPS cap, upscaler, ...) and every BB_ switch of this run.
        JSONObject ini = new JSONObject();
        for (String line : lines(new File(d, "bbport.ini"), true)) {
            int eq = line.indexOf('=');
            if (eq > 0) ini.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
        }
        m.put("settings", ini);
        JSONObject env = new JSONObject();
        for (Map.Entry<String, String> e : System.getenv().entrySet()) {
            String k = e.getKey();
            if ((k.startsWith("BB_") || k.startsWith("TU_") || k.startsWith("MESA_") || k.startsWith("FEX_"))
                    && !k.equals("BB_PROFILE_META"))
                env.put(k, e.getValue());
        }
        // System.getenv() is the JVM's copy from process start: Os.getenv for the ones set here.
        for (String k : new String[] {"BB_PROFILE", "BB_PROFILE_OVERLAY", "BB_GPU_PROFILE", "BB_FRAME_STATS",
                                      "BB_VK_DRIVER", "BB_VBLANK_HZ", "BB_PROFILE_START_PAUSED"}) {
            String v = Os.getenv(k);
            if (v != null) env.put(k, v);
        }
        for (String line : lines(new File(d, "env.txt"), true)) {
            int eq = line.indexOf('=');
            if (eq > 0 && !env.has(line.substring(0, eq))) env.put(line.substring(0, eq), line.substring(eq + 1));
        }
        for (String line : lines(new File(d, "env-" + game + ".txt"), true)) {
            int eq = line.indexOf('=');
            if (eq > 0) env.put(line.substring(0, eq), line.substring(eq + 1));
        }
        m.put("env", env);
        m.put("frame_stats_resets_counters", "1".equals(Os.getenv("BB_FRAME_STATS")));
        m.put("start_wall_ms", System.currentTimeMillis());
        return m;
    }

    /** Device telemetry Android gives only through its APIs, once a second on a thread of its own
     *  (low priority, outside the game's threads): battery current, voltage, temperature, charge
     *  and charging state, the thermal status and headroom. The discharge power is the battery's
     *  (screen, radios, the whole phone), not the SoC's, and none while charging. */
    private void startProfilerTelemetry() {
        int mode;
        try {
            mode = nativeProfileMode();
        } catch (UnsatisfiedLinkError e) {
            return;
        }
        if (mode <= 0) return;
        Thread t = new Thread(() -> {
            Process.setThreadPriority(Process.THREAD_PRIORITY_BACKGROUND);
            BatteryManager bm = (BatteryManager) getSystemService(Context.BATTERY_SERVICE);
            PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
            IntentFilter filter = new IntentFilter(Intent.ACTION_BATTERY_CHANGED);
            int n = 0;
            while (!isFinishing() && !isDestroyed()) {
                try {
                    JSONObject j = new JSONObject();
                    j.put("src", "app");
                    float temp = -1000, watts = -1;
                    Intent b = registerReceiver(null, filter);
                    int plugged = 0;
                    if (b != null) {
                        int t10 = b.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, Integer.MIN_VALUE);
                        int mv = b.getIntExtra(BatteryManager.EXTRA_VOLTAGE, -1);
                        plugged = b.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0);
                        int level = b.getIntExtra(BatteryManager.EXTRA_LEVEL, -1);
                        int scale = b.getIntExtra(BatteryManager.EXTRA_SCALE, -1);
                        int status = b.getIntExtra(BatteryManager.EXTRA_STATUS, -1);
                        if (t10 != Integer.MIN_VALUE) {
                            temp = t10 / 10.0f;
                            j.put("battery_c", temp);
                        }
                        if (mv > 0) j.put("voltage_mv", mv);
                        j.put("plugged", plugged);
                        j.put("charging", status == BatteryManager.BATTERY_STATUS_CHARGING);
                        if (level >= 0 && scale > 0) j.put("level_pct", 100.0 * level / scale);
                        long raw = bm != null ? bm.getLongProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW) : Long.MIN_VALUE;
                        if (raw != Long.MIN_VALUE && raw != 0) {
                            // Microamperes by the API; some devices report milliamperes (a value
                            // under 10 mA while a game runs is not plausible in microamperes).
                            boolean ma = Math.abs(raw) < 10000;
                            double amps = ma ? raw / 1e3 : raw / 1e6;
                            j.put("current_raw", raw);
                            j.put("current_unit", ma ? "mA(assumed)" : "uA");
                            j.put("current_a", amps);
                            if (plugged == 0 && mv > 0) {
                                watts = (float) (Math.abs(amps) * mv / 1000.0);
                                j.put("discharge_w", watts);
                            }
                        }
                        long counter = bm != null ? bm.getLongProperty(BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER) : Long.MIN_VALUE;
                        if (counter != Long.MIN_VALUE && counter > 0) j.put("charge_counter_uah", counter);
                    }
                    int thermal = -1;
                    if (pm != null) {
                        thermal = pm.getCurrentThermalStatus();
                        j.put("thermal_status", thermal);
                        if (n % 2 == 0) { // Android limits how often the headroom may be asked
                            float headroom = pm.getThermalHeadroom(0);
                            if (!Float.isNaN(headroom)) j.put("thermal_headroom", headroom);
                        }
                    }
                    nativeProfileDevice(j.toString(), temp, watts, thermal);
                    n++;
                    Thread.sleep(1000);
                } catch (InterruptedException e) {
                    return;
                } catch (Exception e) {
                    android.util.Log.w("bbprofile", "telemetry", e);
                    try {
                        Thread.sleep(1000);
                    } catch (InterruptedException ie) {
                        return;
                    }
                }
            }
        }, "bb-telemetry");
        t.setDaemon(true);
        t.start();
    }

    @Override
    protected String[] getLibraries() {
        // libbbgpu.so is not loaded on its own: its runtime_* imports live in libmain.so, which
        // loads it as a dependency (the bionic linker looks them up in that load group's root).
        return new String[] {"c++_shared", "SDL3", "avutil", "swresample", "swscale", "avcodec", "avformat",
                             "main"};
    }

    @Override
    protected String[] getArguments() {
        return bootArgs.toArray(new String[0]);
    }

    /** Called by the port (runtime_restart, through JNI on one of its threads) just before it ends
     *  this process: the game starts again in a new one (Restart). */
    public void restartApp() {
        Intent i = new Intent(this, Restart.class);
        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        i.putExtra("pid", Process.myPid());
        startActivity(i);
    }

    /** Called by the port (its window thread, through JNI) when the game ends itself - Quit game
     *  in the in-game panel (issue #29) - just before the process exits: the game's task leaves
     *  Recents, as when it is swiped away there. Waits up to a second for the UI thread. */
    public void finishTask() {
        final CountDownLatch done = new CountDownLatch(1);
        runOnUiThread(() -> {
            finishAndRemoveTask();
            done.countDown();
        });
        try {
            done.await(1, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            // the process ends anyway
        }
    }

    /** Called by the port (its window thread, through JNI) for the in-game panel's Controller
     *  setup (issue #16): the launcher's controller setup window over the game. While it has the
     *  focus SDL is paused (the game's lifecycle path for the background); the port applies the
     *  setup when the focus comes back (gpu/shim/bbport_padmap.cpp). */
    public void openControllerSetup() {
        runOnUiThread(() -> ControllerSetup.show(this));
    }

    /** Starts GameActivity again once the old game process has ended (its GPU device and memory
     *  released); runs in a process of its own (android:process=":restart"). */
    public static class Restart extends Activity {
        @Override
        protected void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            int pid = getIntent().getIntExtra("pid", 0);
            if (pid > 0) {
                Process.killProcess(pid);
                for (int i = 0; i < 200 && new File("/proc/" + pid).exists(); i++) {
                    try {
                        Thread.sleep(25);
                    } catch (InterruptedException e) {
                        break;
                    }
                }
            }
            Intent i = new Intent(this, GameActivity.class);
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            startActivity(i);
            finish();
            Runtime.getRuntime().exit(0);
        }
    }
}
