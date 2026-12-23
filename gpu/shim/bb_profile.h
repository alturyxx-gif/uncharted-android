// Shared by the loader and libbbgpu. Keep this ABI usable from C.
#pragma once
#include <stdint.h>
#include <time.h>
#define BBP_METRICS(X) \
    X(hle_calls) \
    X(mutex_fast) \
    X(hle_samples) \
    X(hle_sample_ns) \
    X(jit_blocks) \
    X(jit_ns) \
    X(fiber_switches) \
    X(fiber_cost_samples) \
    X(fiber_cost_ns) \
    X(mutex_locks) \
    X(mutex_wait_ns) \
    X(mutex_slow) \
    X(mutex_spun) \
    X(async_skips) \
    X(async_queued) \
    X(async_built) \
    X(cond_waits) \
    X(cond_wait_ns) \
    X(cond_wakeups) \
    X(sem_waits) \
    X(sem_wait_ns) \
    X(sem_signals) \
    X(sem_timeouts) \
    X(pm4_packets) \
    X(prep_hit) \
    X(prep_miss) \
    X(prep_rebase) \
    X(prep_late) \
    X(prep_checksum) \
    X(prep_userdata) \
    X(pipe_packets) \
    X(pipe_busy_ns) \
    X(pipe_drain_ns) \
    X(pipeline_compiles) \
    X(graphics_pipeline_binds) \
    X(graphics_pipeline_rebind_candidates) \
    X(graphics_pipeline_binds_skipped) \
    X(compute_pipeline_binds) \
    X(compute_pipeline_rebind_candidates) \
    X(compute_pipeline_binds_skipped) \
    X(pipeline_ns) \
    X(pipeline_save_ok) \
    X(pipeline_save_failed) \
    X(vertex_layout_hit) \
    X(vertex_layout_set) \
    X(viewport_hit) \
    X(viewport_set) \
    X(fetch_hit) \
    X(fetch_miss) \
    X(permutations) \
    X(wide_offsets) \
    X(image_lookup_saved) \
    X(sampler_hit) \
    X(sampler_miss) \
    X(push_layout) \
    X(heap_layout) \
    X(passes) \
    X(pass_switches) \
    X(pass_resumes) \
    X(pass_resume_loads) \
    X(rar_barriers_skipped) \
    X(attachment_store_none) \
    X(attachment_loads) \
    X(attachment_clears) \
    X(attachment_stores) \
    X(attachment_pixels) \
    X(barriers) \
    X(image_barriers) \
    X(buffer_breaks) \
    X(copy_only) \
    X(readback_batches) \
    X(readback_bytes) \
    X(cpu_tables) \
    X(attachment_load_none) \
    X(eager_samples) \
    X(submits) \
    X(submit_ns) \
    X(timeline_queries) \
    X(side_windows) \
    X(gpu_age_pages) \
    X(landing_conflict) \
    X(landing_forced) \
    X(landing_spill) \
    X(landing_ranges) \
    X(landing_bytes) \
    X(skin_vertices) \
    X(skin_tail_lanes) \
    X(prunes) \
    X(retired_ranges) \
    X(readback_ranges) \
    X(flip_events) \
    X(vblank_events) \
    X(edge_faults) \
    X(tex_invalidations) \
    X(buf_invalidations)
#define BBP_ENUM(x) BBP_##x,
enum BbMetric { BBP_METRICS(BBP_ENUM) BBP_count };
#undef BBP_ENUM

#ifdef __cplusplus
extern "C" {
#endif
#if defined(__ANDROID__) || defined(__linux__) || defined(BBP_TEST)
extern const int bbp_mode; // 0 off, 1 light, 2 detailed, 3 deep, 4 benchmark
extern const int bbp_detail; // detailed or deep: subsystem counters, GPU timestamps
extern const int bbp_deep;   // deep: per-function host call times, per-thread samples
extern int bbp_overlay;      // 0 off, 1 minimal, 2 standard, 3 full; the in-game menu changes it
/* A writer-thread callback, once a second while recording (detailed and deep): it may write whole
 * JSONL lines to the capture. The loader registers its per-function host call report this way. */
typedef void (*BbpReporter)(void *file, uint64_t now_ns);
void bbp_add_reporter(BbpReporter reporter);
uint64_t *bbp_register(void);
/* Device telemetry from the app (GameActivity, once a second): a JSON object, the battery's
 * temperature (C, below -100 unknown), the battery discharge power (W, negative unknown or
 * charging) and Android's thermal status (-1 unknown). */
void bbp_device(const char *json, float temp, float watts, int thermal);
void bbp_start(void);
/* Recording controls (the in-game menu; the control file does the same from adb). */
void bbp_pause(int paused);
void bbp_mark(const char *text);
void bbp_stop(void);
static inline uint64_t bbp_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static inline void bbp_add(enum BbMetric key, uint64_t value) {
    static __thread uint64_t *slot;
    if (!slot) slot = bbp_register();
    __atomic_fetch_add(slot + key, value, __ATOMIC_RELAXED);
}
#define BBP_ADD(key,n) do { if (bbp_detail) bbp_add(BBP_##key, (n)); } while (0)
/* One event in 64 per thread (and per source file), in detailed and deep modes: for timing hot
 * paths without a clock read on each. */
static inline int bbp_sample64(void) {
    static __thread unsigned n;
    return bbp_detail && ((++n & 63u) == 0);
}
#else
enum { bbp_mode = 0, bbp_detail = 0, bbp_deep = 0, bbp_overlay = 0 };
typedef void (*BbpReporter)(void *file, uint64_t now_ns);
static inline void bbp_add_reporter(BbpReporter r) { (void)r; }
static inline int bbp_sample64(void) { return 0; }
static inline uint64_t bbp_now(void) { return 0; }
static inline void bbp_start(void) {}
static inline void bbp_stop(void) {}
static inline void bbp_pause(int p) { (void)p; }
static inline void bbp_mark(const char *t) { (void)t; }
#define BBP_ADD(key,n) ((void)sizeof(n)) /* not evaluated: keeps timing variables used */
#endif
#ifdef __cplusplus
}
namespace BbProfile {
/// The overlay's view, updated by the writer thread about five times a second.
struct Display {
    float fps{}, avg_ms{}, p99{}, low{}, gpu{}, idle{}, temp{}, watts{}, cpu{};
    float rss_mb{}, avail_mb{}, gpu_mhz{}, big_mhz{}, little_mhz{};
    int thermal{-1}; // Android thermal status (PowerManager), -1 unknown
    uint64_t draws{}, barriers{}, faults{}, drops{}, bytes{};
    bool recording{}, paused{}, has_gpu{}, has_watts{}, has_temp{};
    float history[120]{}; // the last frame times (ms), oldest first
    int history_n{};
};
enum Type { Flip, Present, Shown, Gpu, Label, Compile, Mark, Host, Info };
struct Event {
    Type type;
    uint64_t ns, id;
    int64_t a[20];
    char label[160];
};
#if defined(__ANDROID__) || defined(__linux__) || defined(BBP_TEST)
void Push(const Event& event);
uint64_t FlipId(bool advance = false);
Display Latest();
void Frame(uint64_t id, uint32_t present, int64_t arg, const int64_t* trace,
           uint64_t start, uint64_t end, uint32_t width, uint32_t height);
void Named(Type type, uint64_t id, const char* label, uint64_t ns, uint64_t count,
           uint64_t draws = 0, uint64_t fragments = 0);
/// A fact for the capture's metadata ("vk_driver", "Turnip ..."): written once as an info line.
void Note(const char* key, const char* value);
#else
inline void Push(const Event&) {}
inline uint64_t FlipId(bool = false) { return 0; }
inline Display Latest() { return {}; }
inline void Frame(uint64_t, uint32_t, int64_t, const int64_t*, uint64_t, uint64_t, uint32_t, uint32_t) {}
inline void Named(Type, uint64_t, const char*, uint64_t, uint64_t, uint64_t = 0, uint64_t = 0) {}
inline void Note(const char*, const char*) {}
#endif
}
#endif
