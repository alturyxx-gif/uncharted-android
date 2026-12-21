// SPDX-License-Identifier: GPL-2.0-or-later
// Microbenchmark of the stream dedupe's two checks (vk_stream_dedupe.h): Compare (byte compare
// against the ring's CPU mirror, metadata first) and Hash (XXH3 of every source). Synthetic data
// only. The ring here is ordinary memory; on the phone it is write-combined, but both modes write
// the same ring bytes for the same misses, so the ring write is common to both.
//
//   cmake --build <build> --target stream-dedupe-bench && <build>/stream-dedupe-bench [repeats]
//   [trace|case]
// or by hand against xxHash 0.8.4's xxhash.c (the version the Android build links):
//   cc -O3 -c xxHash/xxhash.c -o /tmp/xxhash.o
//   c++ -std=c++20 -O3 -I gpu/shadps4 -I xxHash tests/bench_stream_dedupe.cpp /tmp/xxhash.o
//       -o /tmp/bench-stream-dedupe
//
// Parts:
//   case    per lookup, one size, one situation (hot: the working set in L1/L2; cold: 96 MiB of
//           sources and a 32 MiB mirror, past the last-level cache), ns per lookup
//   trace   a synthetic stream of frames shaped by the U3 museum's BB_DEDUPE_STATS on the PC
//           (2026-12-15: ~2.6 KB average, mostly 1-16 KiB, 50-60% spared), ns per frame

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "video_core/renderer_vulkan/vk_stream_dedupe.h"

using Vulkan::StreamDedupe;
using Clock = std::chrono::steady_clock;

namespace {

constexpr u64 RingCapacity = 32ull << 20;
constexpr u64 EpochBytes = 8ull << 20;

volatile u64 g_sink;

// The allocation of vk_constant_ring.h without retirement (the GPU is always done).
struct Ring {
    std::vector<u8> data = std::vector<u8>(RingCapacity);
    u64 position = 0, last_at = 0, epoch_start = 0;
    u64 Allocate(u64 size) {
        u64 at = (position + 255) & ~u64{255};
        if (at % RingCapacity + size > RingCapacity) {
            at += RingCapacity - at % RingCapacity;
        }
        position = at + size;
        last_at = at;
        return at % RingCapacity;
    }
    void NextEpochIfFull() {
        if (position - epoch_start >= EpochBytes) {
            epoch_start = position;
        }
    }
};

struct Dedupe {
    explicit Dedupe(StreamDedupe::Mode mode) {
        table = std::make_unique<StreamDedupe>();
        table->Init(mode, 64ull << 20);
    }
    /// CollectRingBindings' copy; returns the bound offset.
    u64 Copy(Ring& ring, VAddr address, const u8* source, u64 size) {
        const auto lookup = table->Find(address, source, size, ring.epoch_start);
        ++lookups;
        if (lookup.reuse) {
            ++reuses;
            return lookup.entry->offset;
        }
        const u64 offset = ring.Allocate(size);
        table->Store(lookup, address, source, size, ring.data.data() + offset, ring.last_at,
                     offset);
        return offset;
    }
    std::unique_ptr<StreamDedupe> table;
    u64 lookups = 0, reuses = 0;
};

struct Stats {
    double median, min, max;
};
Stats Summarize(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return {v[v.size() / 2], v.front(), v.back()};
}

enum class Situation {
    Hit,      ///< same address, same bytes, current epoch: bound again
    NewSlot,  ///< the slot holds another address (or an older epoch): copied
    ChangedFirst, ChangedMiddle, ChangedLast, ///< same address, one byte changed: copied
};
const char* Name(Situation s) {
    switch (s) {
    case Situation::Hit: return "hit";
    case Situation::NewSlot: return "new-slot";
    case Situation::ChangedFirst: return "changed-first";
    case Situation::ChangedMiddle: return "changed-mid";
    case Situation::ChangedLast: return "changed-last";
    }
    return "";
}

// Evicts [p, p + n) from every cache level (cold runs).
void Evict(const u8* p, u64 n) {
#if defined(__x86_64__)
    for (u64 i = 0; i < n; i += 64) {
        __builtin_ia32_clflush(p + i);
    }
    __builtin_ia32_mfence();
#else
    static std::vector<u8> scratch(512ull << 20);
    for (u64 i = 0; i < scratch.size(); i += 64) {
        scratch[i] += u8(i);
    }
    (void)p;
    (void)n;
#endif
}

// One situation: `count` buffers of `size` bytes (misaligned by `skew` from 64 bytes) copied
// once, then looked up again (hot: many rounds over a set that fits in L1/L2; cold: one round
// after evicting the sources, the mirror and the ring from the caches); ns per lookup.
double RunCase(StreamDedupe::Mode mode, Situation situation, u64 size, u64 skew, bool cold,
               u64 seed) {
    const u64 stride = (size + 64 + 63) & ~u64{63};
    const u64 count = cold ? std::min<u64>(4096, (24ull << 20) / stride)
                           : std::max<u64>(1, (16ull << 10) / stride);
    std::vector<u8> guest(count * stride + 128);
    std::mt19937_64 rng{seed};
    for (auto& b : guest) {
        b = u8(rng());
    }
    Ring ring;
    Dedupe dedupe{mode};
    const auto address = [&](u64 i) { return VAddr(0x200000000ull + i * stride + skew); };
    const auto source = [&](u64 i) { return guest.data() + i * stride + skew; };
    for (u64 i = 0; i < count; ++i) {
        g_sink += dedupe.Copy(ring, address(i), source(i), size);
    }
    const u64 lookups =
        cold ? count : std::max<u64>(count * 8, (32ull << 20) / std::max<u64>(size, 64) / 8);
    // The situation's bytes are set up before the timing; a changed buffer alternates between
    // two contents, so each lookup sees bytes other than its slot's copy.
    u64 byte = 0;
    switch (situation) {
    case Situation::ChangedFirst: byte = 0; break;
    case Situation::ChangedMiddle: byte = size / 2; break;
    case Situation::ChangedLast: byte = size - 1; break;
    default: break;
    }
    const bool changes = situation != Situation::Hit && situation != Situation::NewSlot;
    if (cold) {
        if (changes) {
            for (u64 i = 0; i < count; ++i) {
                source(i)[byte] ^= 1;
            }
        }
        Evict(guest.data(), guest.size());
        Evict(ring.data.data(), RingCapacity);
        for (u64 i = 0; i < count; ++i) {
            if (const u8* kept = dedupe.table->KeptBytes(dedupe.table->Slot(address(i), size))) {
                Evict(kept, size);
            }
        }
    }
    const auto start = Clock::now();
    for (u64 n = 0; n < lookups; ++n) {
        const u64 i = n % count;
        VAddr at = address(i);
        u8* bytes = source(i);
        if (situation == Situation::NewSlot) {
            at += 0x100000000ull * (1 + n / count); // another address, the same bytes
        } else if (changes && !cold) {
            bytes[byte] ^= 1;
        }
        g_sink += dedupe.Copy(ring, at, bytes, size);
    }
    const double ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
    return ns / double(lookups);
}

void Cases(u32 repeats) {
    const u64 sizes[] = {64, 241, 256, 512, 1024, 2048, 4096, 4097, 8192, 16384};
    std::printf("case,temperature,size,skew,situation,compare_ns,compare_min,compare_max,hash_ns,"
                "hash_min,hash_max,hash_over_compare\n");
    for (const bool cold : {false, true}) {
        for (const u64 size : sizes) {
            for (const u64 skew : {u64{0}, u64{4}}) {
                if (cold && skew) {
                    continue;
                }
                for (const auto situation :
                     {Situation::Hit, Situation::NewSlot, Situation::ChangedFirst,
                      Situation::ChangedMiddle, Situation::ChangedLast}) {
                    std::vector<double> c, h;
                    for (u32 r = 0; r < repeats; ++r) {
                        // Interleaved: the two modes see the same machine state.
                        c.push_back(RunCase(StreamDedupe::Mode::Compare, situation, size, skew,
                                            cold, r + 1));
                        h.push_back(RunCase(StreamDedupe::Mode::Hash, situation, size, skew,
                                            cold, r + 1));
                    }
                    const Stats sc = Summarize(c), sh = Summarize(h);
                    std::printf("case,%s,%llu,%llu,%s,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.2f\n",
                                cold ? "cold" : "hot", static_cast<unsigned long long>(size),
                                static_cast<unsigned long long>(skew), Name(situation),
                                sc.median, sc.min, sc.max, sh.median, sh.min, sh.max,
                                sh.median / sc.median);
                    std::fflush(stdout);
                }
            }
        }
    }
}

// A frame: `buffers` constant buffers, sizes from the PC histogram, a share of them rewritten by
// the game each frame (`change`), each bound by `binds` draws on average; a share of the
// addresses (`fresh`) are new this frame (per-object constants placed anew).
struct TraceShape {
    const char* name;
    double change, fresh;
    u32 buffers, binds;
    u64 arena; ///< bytes the sources are spread over (64 MiB: past L2; 4 MiB: in L2)
};

double RunTrace(StreamDedupe::Mode mode, const TraceShape& shape, u64 seed, u64* checked,
                double* spared) {
    std::mt19937_64 rng{seed};
    // Size classes of the PC museum stats (mostly 1-16 KiB) with a tail of small ones.
    const u64 classes[] = {64, 192, 256, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192, 16384};
    const double weight[] = {6, 4, 6, 8, 6, 12, 8, 14, 8, 12, 6, 6, 4};
    std::discrete_distribution<u32> pick(std::begin(weight), std::end(weight));
    struct Buffer {
        u64 offset, size;
        VAddr address;
    };
    const u64 arena = shape.arena;
    std::vector<u8> guest(arena);
    for (auto& b : guest) {
        b = u8(rng());
    }
    std::vector<Buffer> buffers(shape.buffers);
    u64 next_address = 0x300000000ull;
    const auto place = [&](Buffer& b) {
        b.size = classes[pick(rng)];
        b.offset = (rng() % (arena - 16384)) & ~u64{15};
        b.address = next_address;
        next_address += 0x10000;
    };
    for (auto& b : buffers) {
        place(b);
    }
    Ring ring;
    Dedupe dedupe{mode};
    const u32 frames = 24, warm = 4;
    double ns = 0;
    std::vector<u32> order;
    for (u32 i = 0; i < shape.buffers; ++i) {
        for (u32 k = 0; k < shape.binds; ++k) {
            order.push_back(i);
        }
    }
    u64 bytes = 0;
    for (u32 frame = 0; frame < frames; ++frame) {
        for (auto& b : buffers) {
            const double r = std::uniform_real_distribution<double>(0, 1)(rng);
            if (r < shape.fresh) {
                place(b);
            } else if (r < shape.fresh + shape.change) {
                guest[b.offset + rng() % b.size] ^= 0xff; // the game rewrote its constants
            }
        }
        std::shuffle(order.begin(), order.end(), rng);
        if (frame == warm) {
            dedupe.lookups = dedupe.reuses = 0;
        }
        const auto start = Clock::now();
        for (const u32 i : order) {
            const Buffer& b = buffers[i];
            g_sink += dedupe.Copy(ring, b.address, guest.data() + b.offset, b.size);
            ring.NextEpochIfFull();
            bytes += b.size;
        }
        if (frame >= warm) {
            ns += std::chrono::duration<double, std::nano>(Clock::now() - start).count();
        }
    }
    *checked = bytes / frames;
    *spared = double(dedupe.reuses) / double(std::max<u64>(1, dedupe.lookups));
    return ns / double(frames - warm);
}

void Traces(u32 repeats) {
    // U3 museum on the PC: ~800k buffers/s at ~90 FPS -> ~9k a frame, 22 MB a frame, 50-60%
    // spared. U1/U2 spare more (97% / 80% same bytes as the address's last copy).
    const TraceShape shapes[] = {
        {"churn/64M", 0.60, 0.30, 1500, 2, 64ull << 20},
        {"u3-like/64M", 0.35, 0.10, 1500, 6, 64ull << 20},
        {"u2-like/64M", 0.15, 0.03, 1500, 6, 64ull << 20},
        {"u1-like/64M", 0.03, 0.01, 1500, 6, 64ull << 20},
        {"churn/4M", 0.60, 0.30, 1500, 2, 4ull << 20},
        {"u3-like/4M", 0.35, 0.10, 1500, 6, 4ull << 20},
        {"u2-like/4M", 0.15, 0.03, 1500, 6, 4ull << 20},
        {"u1-like/4M", 0.03, 0.01, 1500, 6, 4ull << 20},
    };
    std::printf("trace,shape,bytes_per_frame,spared,compare_us,compare_min,compare_max,hash_us,hash_min,"
                "hash_max,hash_over_compare\n");
    for (const auto& shape : shapes) {
        std::vector<double> c, h;
        u64 bytes = 0;
        double spared = 0, spared_hash = 0;
        for (u32 r = 0; r < repeats; ++r) {
            c.push_back(RunTrace(StreamDedupe::Mode::Compare, shape, r + 7, &bytes, &spared) /
                        1e3);
            h.push_back(RunTrace(StreamDedupe::Mode::Hash, shape, r + 7, &bytes, &spared_hash) /
                        1e3);
            if (spared != spared_hash) {
                std::printf("trace %s: the modes spared different copies (%f, %f)\n", shape.name,
                            spared, spared_hash);
                std::exit(1);
            }
        }
        const Stats sc = Summarize(c), sh = Summarize(h);
        std::printf("trace,%s,%llu,%.2f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.2f\n", shape.name,
                    static_cast<unsigned long long>(bytes), spared, sc.median, sc.min, sc.max, sh.median,
                    sh.min, sh.max, sh.median / sc.median);
        std::fflush(stdout);
    }
}

} // namespace

int main(int argc, char** argv) {
    const u32 repeats = argc > 1 ? u32(std::atoi(argv[1])) : 7;
    const std::string part = argc > 2 ? argv[2] : "all";
    if (part == "all" || part == "trace") {
        Traces(repeats);
    }
    if (part == "all" || part == "case") {
        Cases(repeats);
    }
    return 0;
}
