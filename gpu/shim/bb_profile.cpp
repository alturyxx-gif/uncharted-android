// Android captures (docs/profiling.md). Only the writer thread formats events or touches the
// filesystem; producers add to per-thread counters (bbp_add) or push fixed-size events (Push).
//
// Modes (BB_PROFILE, with BB_PROFILE_PATH set; GameActivity sets both from the launcher):
//   1 light      frames, presentation, memory and device telemetry once a second
//   2 detailed   + subsystem counters, GPU timestamps per pass, per-thread CPU and core
//   3 deep       + per-function host call times, per-thread scheduler waits, shader-level GPU
//   4 benchmark  frames and telemetry only, no overlay: the least overhead, for comparing builds
// BB_PROFILE_CONTROL: a file the writer polls (pause, resume, stop, mark <text>).
// BB_PROFILE_MAX_MB: the capture's size limit (default 256).
#include "bb_profile.h"
#if defined(__ANDROID__) || defined(__linux__) || defined(BBP_TEST)
#include "bbport_toggles.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
const char* Env(const char* key) {
    const char* value = std::getenv(key);
    return value ? value : "";
}
}
const int bbp_mode = *Env("BB_PROFILE_PATH") ? std::clamp(std::atoi(Env("BB_PROFILE")), 0, 4) : 0;
const int bbp_detail = bbp_mode == 2 || bbp_mode == 3;
const int bbp_deep = bbp_mode == 3;
int bbp_overlay = bbp_mode && bbp_mode != 4 ? std::clamp(std::atoi(Env("BB_PROFILE_OVERLAY")), 0, 3) : 0;

namespace BbProfile {
namespace {
#define BBP_NAME(key) #key,
constexpr const char* names[] = {BBP_METRICS(BBP_NAME)};
#undef BBP_NAME
constexpr unsigned kShards = 128, kReporters = 8, kQueue = 8192;
struct alignas(64) Shard { uint64_t values[BBP_count]{}; };
struct State {
    Shard shards[kShards];
    std::atomic<unsigned> next{};
    std::atomic<uint64_t> dropped{}, flip{};
    std::atomic<bool> running{}, paused{};
    std::mutex queue_mutex, display_mutex, device_mutex;
    std::vector<Event> queue;
    std::thread writer;
    Display display{};
    std::string device;
    float temp{-1000}, watts{-1};
    int thermal{-1};
    std::atomic<BbpReporter> reporters[kReporters]{};
    State() { queue.reserve(kQueue); }
};
// The renderer may still be active during _exit. Never destroy producer storage.
State& Data() {
    static auto* state = new State;
    return *state;
}
using U = unsigned long long;
void String(FILE* f, const char* text) {
    std::fputc('"', f);
    for (const unsigned char* p = (const unsigned char*)text; *p; ++p) {
        if (*p == '"' || *p == '\\') std::fputc('\\', f);
        std::fputc(*p < 32 || *p > 126 ? '?' : *p, f);
    }
    std::fputc('"', f);
}
/// The first line of a small file, or false (unreadable: SELinux, missing node).
bool ReadLine(const char* path, char* out, size_t size) {
    FILE* file = fopen(path, "r");
    if (!file) return false;
    const bool ok = fgets(out, int(size), file) != nullptr;
    fclose(file);
    return ok;
}
bool ReadU64(const char* path, U& value) {
    char line[64];
    if (!ReadLine(path, line, sizeof(line))) return false;
    char* end = nullptr;
    value = strtoull(line, &end, 10);
    return end != line;
}
/// Per-thread CPU time and core (detailed, deep); deep adds the scheduler's run and wait time
/// (schedstat: time runnable but not running is CPU contention).
void Threads(FILE* f, U now) {
    DIR* dir = opendir("/proc/self/task");
    if (!dir) return;
    while (auto* ent = readdir(dir)) {
        const int tid = std::atoi(ent->d_name);
        if (!tid) continue;
        char path[96], line[2048];
        snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
        if (!ReadLine(path, line, sizeof(line))) continue;
        auto* start = strchr(line, '(');
        auto* end = strrchr(line, ')');
        if (!start || !end || start >= end) continue;
        *end = 0;
        char* save = nullptr;
        char* part = strtok_r(end + 2, " ", &save);
        U utime = 0, stime = 0, born = 0, minflt = 0;
        int core = -1, nice = 0;
        for (int n = 3; part && n <= 39; ++n, part = strtok_r(nullptr, " ", &save)) {
            if (n == 10) minflt = strtoull(part, nullptr, 10);
            if (n == 14) utime = strtoull(part, nullptr, 10);
            if (n == 15) stime = strtoull(part, nullptr, 10);
            if (n == 19) nice = atoi(part);
            if (n == 22) born = strtoull(part, nullptr, 10);
            if (n == 39) core = atoi(part);
        }
        fprintf(f, "{\"type\":\"thread\",\"ns\":%llu,\"tid\":%d,\"born\":%llu,\"cpu_ticks\":%llu,"
                   "\"utime\":%llu,\"stime\":%llu,\"minflt\":%llu,\"nice\":%d,\"core\":%d",
                now, tid, born, utime + stime, utime, stime, minflt, nice, core);
        if (bbp_deep) {
            snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
            char sched[128];
            U run = 0, wait = 0, slices = 0;
            if (ReadLine(path, sched, sizeof(sched)) &&
                sscanf(sched, "%llu %llu %llu", &run, &wait, &slices) == 3)
                fprintf(f, ",\"run_ns\":%llu,\"runq_wait_ns\":%llu,\"slices\":%llu", run, wait, slices);
        }
        fputs(",\"name\":", f);
        String(f, start + 1);
        fputs("}\n", f);
    }
    closedir(dir);
}
/// Process and device telemetry the app may read itself. Every reading that fails is listed
/// under "unavailable" (once a minute) and left out: never written as a zero.
struct Telemetry {
    int cores = 0;
    std::vector<std::string> missing;
    U last_missing_ns = 0;
};
void ProcessAndDevice(FILE* f, Telemetry& t, Display& display, U now) {
    t.missing.clear();
    char line[256];
    // /proc/self/status: resident memory, context switches.
    if (FILE* file = fopen("/proc/self/status", "r")) {
        U rss = 0, hwm = 0, vcs = 0, ics = 0;
        int found = 0;
        while (fgets(line, sizeof(line), file)) {
            found += sscanf(line, "VmRSS: %llu", &rss) + sscanf(line, "VmHWM: %llu", &hwm) +
                     sscanf(line, "voluntary_ctxt_switches: %llu", &vcs) +
                     sscanf(line, "nonvoluntary_ctxt_switches: %llu", &ics);
        }
        fclose(file);
        if (found >= 4) {
            fprintf(f, ",\"rss_kb\":%llu,\"rss_peak_kb\":%llu,\"vol_ctx\":%llu,\"invol_ctx\":%llu",
                    rss, hwm, vcs, ics);
            display.rss_mb = rss / 1024.0f;
        } else {
            t.missing.push_back("proc_status");
        }
    } else {
        t.missing.push_back("proc_status");
    }
    // /proc/self/stat: page faults of the whole process.
    {
        char stat[1024];
        U minflt = 0, majflt = 0;
        const char* close = nullptr;
        if (ReadLine("/proc/self/stat", stat, sizeof(stat)) && (close = strrchr(stat, ')')) &&
            sscanf(close + 2, "%*c %*d %*d %*d %*d %*d %*u %llu %*u %llu", &minflt, &majflt) == 2)
            fprintf(f, ",\"minflt\":%llu,\"majflt\":%llu", minflt, majflt);
        else
            t.missing.push_back("proc_stat");
    }
    // System memory.
    if (FILE* file = fopen("/proc/meminfo", "r")) {
        U avail = 0;
        bool ok = false;
        while (fgets(line, sizeof(line), file))
            if (sscanf(line, "MemAvailable: %llu", &avail) == 1) ok = true;
        fclose(file);
        if (ok) {
            fprintf(f, ",\"mem_avail_kb\":%llu", avail);
            display.avail_mb = avail / 1024.0f;
        } else {
            t.missing.push_back("meminfo");
        }
    } else {
        t.missing.push_back("meminfo");
    }
    // CPU clocks per core (kHz). On the S25 Ultra cpu0-5 are the 3.53 GHz cluster, cpu6-7 4.47.
    if (!t.cores) t.cores = std::clamp(int(sysconf(_SC_NPROCESSORS_CONF)), 1, 16);
    {
        bool any = false;
        U big = 0, little = 0;
        for (int c = 0; c < t.cores; ++c) {
            char path[96];
            snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", c);
            U khz = 0;
            if (!ReadU64(path, khz)) continue;
            fprintf(f, "%s%llu", any ? "," : ",\"cpu_khz\":[", khz);
            any = true;
            if (c >= t.cores - 2) big = std::max(big, khz);
            else little = std::max(little, khz);
        }
        if (any) {
            fputc(']', f);
            display.big_mhz = big / 1000.0f;
            display.little_mhz = little / 1000.0f;
        } else {
            t.missing.push_back("cpufreq");
        }
    }
    // GPU (KGSL): clock and the driver's busy percentage. Often denied to apps by SELinux; the
    // host tool then reads them over adb (tools/profiler) and marks their source.
    {
        U hz = 0;
        if (ReadU64("/sys/class/kgsl/kgsl-3d0/gpuclk", hz) ||
            ReadU64("/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq", hz)) {
            fprintf(f, ",\"gpu_hz\":%llu", hz);
            display.gpu_mhz = hz / 1e6f;
        } else {
            t.missing.push_back("gpu_clock");
            display.gpu_mhz = 0;
        }
        U busy = 0;
        if (ReadU64("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage", busy))
            fprintf(f, ",\"gpu_busy_pct\":%llu", busy);
        else
            t.missing.push_back("gpu_busy");
    }
    if (!t.missing.empty() && (!t.last_missing_ns || now - t.last_missing_ns >= 60000000000ull)) {
        fputs(",\"unavailable\":[", f);
        for (size_t i = 0; i < t.missing.size(); ++i) {
            if (i) fputc(',', f);
            String(f, t.missing[i].c_str());
        }
        fputc(']', f);
        t.last_missing_ns = now;
    }
}
void Sample(FILE* f, U now, Display& display, Telemetry& telemetry) {
    auto& d = Data();
    timespec cpu{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu);
    fprintf(f, "{\"type\":\"sample\",\"ns\":%llu,\"cpu_ns\":%llu,\"drops\":%llu,"
               "\"image_bytes\":%lld,\"arena_bytes\":%llu", now,
            U(cpu.tv_sec)*1000000000 + cpu.tv_nsec, U(d.dropped.load()),
            (long long)BbStats::image_bytes.load(), U(BbStats::arena_bytes.load()));
    ProcessAndDevice(f, telemetry, display, now);
    if (bbp_detail) {
        const auto n = std::min(d.next.load(), kShards);
        for (unsigned i = 0; i < BBP_count; ++i) {
            U value = 0;
            for (unsigned j = 0; j < n; ++j)
                value += __atomic_load_n(&d.shards[j].values[i], __ATOMIC_RELAXED);
            fprintf(f, ",\"%s\":%llu", names[i], value);
            if (i == BBP_barriers) display.barriers = value;
        }
#define STAT(x) fprintf(f, ",\"" #x "\":%llu", U(BbStats::x.load(std::memory_order_relaxed)))
        STAT(gpu_idle_ns); STAT(gpu_sys_us); STAT(gpu_user_us); STAT(gpu_invol_switches);
        STAT(gpu_vol_switches); STAT(gpu_minor_faults); STAT(protect_calls); STAT(protect_pages);
        STAT(sync_recording_ns); STAT(tick_wait_ns); STAT(host_copies_wait_ns); STAT(t_host_wait);
        STAT(t_resident); STAT(t_refresh); STAT(t_staging); STAT(t_image_create); STAT(t_copy_cpu);
        STAT(buffer_upload_bytes); STAT(image_upload_bytes); STAT(copy_bytes); STAT(tracker_faults);
        STAT(gpu_read_backs); STAT(gpu_merges); STAT(gpu_side_downloads); STAT(gpu_late_deliveries);
#undef STAT
    }
    {
        std::lock_guard lock{d.device_mutex};
        if (!d.device.empty()) {
            fprintf(f, ",\"device\":%s", d.device.c_str());
            d.device.clear();
        }
        display.has_temp = d.temp > -100;
        display.temp = d.temp;
        display.has_watts = d.watts >= 0;
        display.watts = d.watts;
        display.thermal = d.thermal;
    }
    fputs("}\n", f);
    if (bbp_detail) Threads(f, now);
    if (bbp_detail) {
        for (auto& slot : d.reporters)
            if (auto reporter = slot.load(std::memory_order_acquire)) reporter(f, now);
    }
}
void Write(FILE* f, const Event& e) {
    static constexpr const char* types[] = {"flip","frame","shown","gpu","label","compile","mark","host","info"};
    static constexpr const char* keys[][21] = {
        {"draws","dispatches","submissions","read_faults","fault_ns","upload_bytes","wait_ns","queue_cpu_ns"},
        {"present","arg","guest","guest_wait","queued","taken","due","present_start","width","height"},
        {"desired","actual","margin"},
        {"busy_ns","idle_ns","segments","fragments","skipped"},
        {"duration_ns","count","draws","fragments"},
        {"duration_ns","count"}, {"duration_ns","count"}, {"duration_ns","count"}, {}};
    fprintf(f,"{\"type\":\"%s\",\"ns\":%llu,\"id\":%llu", types[e.type], U(e.ns), U(e.id));
    for (int i = 0; keys[e.type][i]; ++i)
        fprintf(f,",\"%s\":%lld", keys[e.type][i], (long long)e.a[i]);
    if (e.type == Info) {
        // label = "key=value"
        const char* eq = strchr(e.label, '=');
        std::string key(e.label, eq ? size_t(eq - e.label) : strlen(e.label));
        fputs(",\"key\":", f);
        String(f, key.c_str());
        fputs(",\"value\":", f);
        String(f, eq ? eq + 1 : "");
    } else if (*e.label) {
        fputs(",\"name\":", f);
        String(f, e.label);
    }
    fputs("}\n", f);
}
/// The control file: one command per write (pause, resume, stop, mark <text>).
bool Control(FILE* f, timespec& seen) {
    static const char* path = Env("BB_PROFILE_CONTROL");
    if (!*path) return true;
    struct stat st{};
    if (stat(path, &st) != 0) return true;
    if (st.st_mtim.tv_sec == seen.tv_sec && st.st_mtim.tv_nsec == seen.tv_nsec) return true;
    seen = st.st_mtim;
    char line[192] = "";
    if (!ReadLine(path, line, sizeof(line))) return true;
    line[strcspn(line, "\r\n")] = 0;
    auto& d = Data();
    fprintf(f, "{\"type\":\"control\",\"ns\":%llu,\"command\":", U(bbp_now()));
    String(f, line);
    fputs("}\n", f);
    if (!strcmp(line, "pause")) d.paused = true;
    else if (!strcmp(line, "resume")) d.paused = false;
    else if (!strcmp(line, "stop")) return false;
    else if (!strncmp(line, "mark", 4)) {
        Event e{Mark, bbp_now(), d.flip.load(), {0, 1}, {}};
        snprintf(e.label, sizeof(e.label), "%s", line[4] == ' ' ? line + 5 : "mark");
        Write(f, e);
    }
    return true;
}
void Run() {
    auto& d = Data();
    setpriority(PRIO_PROCESS, 0, 8);
    FILE* f = fopen(Env("BB_PROFILE_PATH"), "w");
    if (!f) {
        perror("Profile capture");
        d.running = false;
        return;
    }
    const long max_bytes = std::clamp(std::atol(*Env("BB_PROFILE_MAX_MB") ? Env("BB_PROFILE_MAX_MB") : "256"),
                                      8L, 2048L) * 1048576L;
    timespec wall{};
    clock_gettime(CLOCK_REALTIME, &wall);
    fprintf(f, "{\"type\":\"meta\",\"version\":2,\"ns\":%llu,\"wall_ms\":%llu,\"hz\":%ld,\"mode\":%d,"
               "\"overlay\":%d,\"pid\":%d,\"config\":%s}\n", U(bbp_now()),
            U(wall.tv_sec) * 1000 + wall.tv_nsec / 1000000, sysconf(_SC_CLK_TCK), bbp_mode, bbp_overlay,
            int(getpid()), *Env("BB_PROFILE_META") ? Env("BB_PROFILE_META") : "{}");
    fflush(f);
    std::vector<Event> work;
    work.reserve(kQueue);
    U last = 0, last_sample = 0, last_display = 0, prev_draws = 0, prev_faults = 0, prev_barriers = 0;
    std::vector<double> times; // frame times since the last display update
    std::vector<float> history;
    Display display{};
    Telemetry telemetry;
    timespec control{};
    {
        // A control file left from an earlier run is not a command: only its later changes are.
        struct stat st{};
        if (*Env("BB_PROFILE_CONTROL") && stat(Env("BB_PROFILE_CONTROL"), &st) == 0) control = st.st_mtim;
    }
    bool stop_requested = false;
    uint64_t frames_since_sample = 0;
    float barriers_per_frame = 0;
    for (;;) {
        const bool stop = !d.running.load() || stop_requested;
        {
            std::lock_guard lock{d.queue_mutex};
            d.queue.swap(work);
        }
        const bool paused = d.paused.load();
        for (const Event& e : work) {
            if (!paused || e.type == Info) Write(f, e);
            if (e.type == Present) {
                ++frames_since_sample;
                if (last && e.ns > last) {
                    const double ms = (e.ns - last) / 1e6;
                    if (ms < 2000) {
                        times.push_back(ms);
                        history.push_back(float(ms));
                    }
                }
                last = e.ns;
            } else if (e.type == Gpu && !e.a[4]) {
                display.has_gpu = true;
                display.gpu = e.a[0]/1e6;
                display.idle = e.a[1]/1e6;
            } else if (e.type == Flip) {
                display.draws = e.a[0] - prev_draws;
                display.faults = e.a[3] - prev_faults;
                prev_draws = e.a[0];
                prev_faults = e.a[3];
            }
        }
        work.clear();
        stop_requested = !Control(f, control) || stop_requested;
        const auto now = bbp_now();
        if (stop || now - last_sample >= 1000000000) {
            if (!paused) Sample(f, now, display, telemetry);
            last_sample = now;
            if (bbp_detail && frames_since_sample) {
                barriers_per_frame = float(display.barriers - prev_barriers) / frames_since_sample;
                prev_barriers = display.barriers;
            }
            frames_since_sample = 0;
        }
        if (stop || now - last_display >= 200000000) {
            if (!times.empty()) {
                double sum = 0;
                for (double t : times) sum += t;
                display.avg_ms = float(sum / times.size());
                display.fps = display.avg_ms > 0 ? 1000.0f / display.avg_ms : 0;
            }
            if (history.size() > 120) history.erase(history.begin(), history.end() - 120);
            // p99 and the 1% low over the history (the last ~2 s at 60 FPS).
            if (!history.empty()) {
                std::vector<float> sorted(history);
                std::sort(sorted.begin(), sorted.end());
                display.p99 = sorted[std::min(sorted.size() - 1, (sorted.size() * 99) / 100)];
                const size_t n = std::max<size_t>(1, (sorted.size() + 99) / 100);
                double worst = 0;
                for (size_t i = 0; i < n; ++i) worst += sorted[sorted.size() - 1 - i];
                display.low = float(1000.0 * n / worst);
            }
            {
                std::lock_guard lock{d.display_mutex};
                d.display = display;
                d.display.drops = d.dropped.load();
                d.display.barriers = uint64_t(barriers_per_frame + 0.5f);
                d.display.recording = true;
                d.display.paused = paused;
                d.display.bytes = U(std::max(0L, ftell(f)));
                d.display.history_n = int(history.size());
                std::copy(history.begin(), history.end(), d.display.history);
            }
            times.clear();
            last_display = now;
        }
        if (fflush(f) || ferror(f) || ftell(f) > max_bytes) {
            fprintf(f, "{\"type\":\"end\",\"ns\":%llu,\"reason\":\"%s\"}\n", U(bbp_now()),
                    ferror(f) ? "write error" : "size limit");
            fprintf(stderr, "Profile: recording stopped (write error or the %ld MiB limit)\n",
                    max_bytes / 1048576L);
            d.running = false;
            break;
        }
        if (stop) {
            fprintf(f, "{\"type\":\"end\",\"ns\":%llu,\"reason\":\"%s\"}\n", U(bbp_now()),
                    stop_requested ? "control stop" : "exit");
            d.running = false;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    fclose(f);
    std::lock_guard lock{d.display_mutex};
    d.display.recording = false;
}
} // namespace

void Push(const Event& e) {
    auto& d = Data();
    if (!d.running.load(std::memory_order_relaxed)) return;
    std::unique_lock lock{d.queue_mutex,std::try_to_lock};
    if (lock && d.queue.size() < kQueue) d.queue.push_back(e);
    else d.dropped.fetch_add(1,std::memory_order_relaxed);
}
uint64_t FlipId(bool advance) {
    auto& d = Data();
    if (!advance) return d.flip.load();
    const auto id = ++d.flip;
    const auto clock = BbStats::gpu_thread_clock.load();
    timespec ts{};
    if (bbp_detail && clock != -1) clock_gettime(clock, &ts);
    Push({Flip,bbp_now(),id,{int64_t(BbStats::draws.load()),int64_t(BbStats::dispatches.load()),
         int64_t(BbStats::submissions.load()),int64_t(BbStats::read_faults.load()),
         int64_t(BbStats::t_read_faults.load()+BbStats::t_write_faults.load()),
         int64_t(BbStats::buffer_upload_bytes.load()+BbStats::image_upload_bytes.load()),
         int64_t(BbStats::tick_wait_ns.load()+BbStats::sync_recording_ns.load()),
         int64_t(ts.tv_sec)*1000000000+ts.tv_nsec},{}});
    return id;
}
void Frame(uint64_t id, uint32_t present, int64_t arg, const int64_t* trace,
           uint64_t start, uint64_t end, uint32_t width, uint32_t height) {
    Event e{Present,end,id,{present,arg},{}};
    if (trace) std::copy_n(trace,5,e.a+2);
    e.a[7]=start; e.a[8]=width; e.a[9]=height;
    Push(e);
}
void Named(Type type, uint64_t id, const char* label, uint64_t ns, uint64_t count,
           uint64_t draws, uint64_t fragments) {
    Event e{type,bbp_now(),id,{int64_t(ns),int64_t(count),int64_t(draws),int64_t(fragments)},{}};
    snprintf(e.label,sizeof(e.label),"%s",label ? label : "?");
    Push(e);
}
void Note(const char* key, const char* value) {
    if (!bbp_mode) return;
    Event e{Info,bbp_now(),0,{},{}};
    snprintf(e.label,sizeof(e.label),"%s=%s",key ? key : "?",value ? value : "");
    // Before the writer starts (the renderer's setup): kept in the queue for its first pass.
    auto& d = Data();
    std::lock_guard lock{d.queue_mutex};
    if (d.queue.size() < kQueue) d.queue.push_back(e);
}
Display Latest() {
    auto& d=Data();
    std::lock_guard lock{d.display_mutex};
    return d.display;
}
} // namespace BbProfile

uint64_t* bbp_register() {
    auto& d=BbProfile::Data();
    return d.shards[d.next.fetch_add(1)%BbProfile::kShards].values;
}
void bbp_device(const char* json, float temp, float watts, int thermal) {
    if (!bbp_mode) return;
    auto& d=BbProfile::Data();
    std::lock_guard lock{d.device_mutex};
    d.device=json ? json : ""; d.temp=temp; d.watts=watts; d.thermal=thermal;
}
void bbp_add_reporter(BbpReporter reporter) {
    if (!bbp_mode || !reporter) return;
    for (auto& slot : BbProfile::Data().reporters) {
        BbpReporter empty = nullptr;
        if (slot.compare_exchange_strong(empty, reporter) || empty == reporter) return;
    }
}
void bbp_pause(int paused) {
    if (bbp_mode) BbProfile::Data().paused = paused != 0;
}
void bbp_mark(const char* text) {
    if (bbp_mode) BbProfile::Named(BbProfile::Mark, BbProfile::FlipId(), text, 0, 1);
}
void bbp_start() {
    if (!bbp_mode) return;
    auto& d=BbProfile::Data();
    if (!d.running.exchange(true)) {
        d.paused = Env("BB_PROFILE_START_PAUSED")[0] == '1';
        d.writer=std::thread(BbProfile::Run);
    }
}
void bbp_stop() {
    if (!bbp_mode) return;
    auto& d=BbProfile::Data();
    static std::mutex stop;
    std::lock_guard lock{stop};
    d.running=false;
    if (d.writer.joinable()) d.writer.join();
}
#endif
