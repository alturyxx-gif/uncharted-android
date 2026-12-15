// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "bb_profile.h"
#include <map>
#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <boost/container/small_vector.hpp>
#include "bbport_toggles.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan {

static vk::ImageType ConvertImageType(AmdGpu::ImageType type) noexcept {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
        return vk::ImageType::e1D;
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DArray:
        return vk::ImageType::e2D;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE_MSG("Unexpected image type {}", u32(type));
    }
}

static std::pair<u32, u32> SanitizeCopyLayers(const VideoCore::ImageInfo& src_info,
                                              const VideoCore::ImageInfo& dst_info,
                                              const u32 depth) {
    const auto vk_src_type = ConvertImageType(src_info.type);
    const auto vk_dst_type = ConvertImageType(dst_info.type);

    u32 src_layers = src_info.resources.layers;
    u32 dst_layers = dst_info.resources.layers;

    // 3D images can only use 1 layer.
    if (vk_src_type == vk::ImageType::e3D && src_layers != 1) {
        LOG_WARNING(Render_Vulkan, "Coercing copy 3D source layers {} to 1.", src_layers);
        src_layers = 1;
    }
    if (vk_dst_type == vk::ImageType::e3D && dst_layers != 1) {
        LOG_WARNING(Render_Vulkan, "Coercing copy 3D destination layers {} to 1.", dst_layers);
        dst_layers = 1;
    }

    // If the image type is equal, layer count must match. Take the minimum of both.
    if (vk_src_type == vk_dst_type) {
        if (src_layers != dst_layers) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy source layers {} and destination layers {} to minimum.",
                        src_layers, dst_layers);
            src_layers = dst_layers = std::min(src_layers, dst_layers);
        }
    } else {
        // For 2D <-> 3D copies, 2D layer count must equal 3D depth.
        if (vk_src_type == vk::ImageType::e2D && vk_dst_type == vk::ImageType::e3D &&
            src_layers != depth) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy 2D source layers {} to 3D destination depth {}", src_layers,
                        depth);
            src_layers = depth;
        }
        if (vk_src_type == vk::ImageType::e3D && vk_dst_type == vk::ImageType::e2D &&
            dst_layers != depth) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy 2D destination layers {} to 3D source depth {}", dst_layers,
                        depth);
            dst_layers = depth;
        }
    }

    return std::make_pair(src_layers, dst_layers);
}

static u32 BufferImageCopySize(const vk::BufferImageCopy& copy, const vk::Format pixel_format) {
    const u32 row_length = copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width;
    const u32 height = copy.bufferImageHeight ? copy.bufferImageHeight : copy.imageExtent.height;

    const auto block = vk::blockExtent(pixel_format);
    const u32 block_size = vk::blockSize(pixel_format);
    const u32 row_pitch = (row_length / block[0]) * block_size;
    const u32 slice_pitch = (height / block[1]) * row_pitch;

    const u32 width_in_blocks = (copy.imageExtent.width + block[0] - 1) / block[0];
    const u32 height_in_blocks = (copy.imageExtent.height + block[1] - 1) / block[1];
    const u32 num_slices = copy.imageExtent.depth * copy.imageSubresource.layerCount;

    return (num_slices - 1) * slice_pitch + (height_in_blocks - 1) * row_pitch +
           width_in_blocks * block_size;
}

Runtime::Runtime(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_}, staging_pool{instance_, scheduler_} {
    blit_helper = std::make_unique<VideoCore::BlitHelper>(instance, scheduler);

    memory_barrier.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands;
    memory_barrier.dstAccessMask =
        vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
}

void Runtime::TickFrame() {
    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (stats) {
        static thread_local unsigned frames = 0;
        if (++frames % 300 == 0) {
            std::printf("Buffer barriers (300 frames): %llu pass breaks, %llu copy-only waits\n",
                        static_cast<unsigned long long>(buffer_pass_breaks),
                        static_cast<unsigned long long>(narrow_readbacks));
            buffer_pass_breaks = narrow_readbacks = 0;
        }
    }
    staging_pool.TickFrame();
}

// g2-arm64 diagnosis (BB_MEM_CHECK=1): the GPU does not bound a copy, a fill or an inline write,
// so one past its buffer's end lands in whatever memory follows the buffer; a buffer descriptor
// whose range runs past the buffer lets shaders do the same. The page fault storms read
// descriptors or pointers made of data (findings 2026-11-19 12:15): these are ways to get one.
// The first 20 are printed with the caller.
#ifndef _WIN32
void PrintHostBacktrace(const char* prefix);
#endif

bool MemCheckEnabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_MEM_CHECK");
        const bool enabled = env && env[0] == '1';
        if (enabled) {
            std::printf("Memory check: on - the runtime's copies, fills and inline writes and the "
                        "buffer descriptors checked against their buffers\n");
        }
        return enabled;
    }();
    return on;
}

bool MemCheckRange(const char* what, const VideoCore::Buffer* buffer, u64 offset, u64 size) {
    if (!buffer || (offset <= buffer->SizeBytes() && size <= buffer->SizeBytes() - offset)) {
        return true;
    }
    static std::atomic<u32> count{0};
    const u32 n = count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20) {
        std::printf("Memory check: %s past its buffer's end: +0x%llx size 0x%llx in a buffer of "
                    "0x%llx (guest 0x%llx, device 0x%llx)\n",
                    what, static_cast<unsigned long long>(offset),
                    static_cast<unsigned long long>(size),
                    static_cast<unsigned long long>(buffer->SizeBytes()),
                    static_cast<unsigned long long>(buffer->CpuAddr()),
                    static_cast<unsigned long long>(buffer->BufferDeviceAddress()));
#ifndef _WIN32
        PrintHostBacktrace("Memory check:   at");
#endif
        std::fflush(stdout);
    } else if (n == 21) {
        std::printf("Memory check: more than 20 - the rest not printed\n");
    }
    return false;
}

// A depth or stencil aspect copies as its own component: D16 depth 2 bytes a texel, D24 and D32
// depth 4, stencil 1 (the format's block size would count both aspects: 5 for D32S8).
u64 MemCheckCopyExtent(const vk::BufferImageCopy& copy, vk::Format format) {
    const auto aspect = copy.imageSubresource.aspectMask;
    const auto extent = vk::blockExtent(format);
    u64 block_w = extent[0], block_h = extent[1], texel = vk::blockSize(format);
    if (aspect == vk::ImageAspectFlagBits::eStencil) {
        block_w = block_h = 1;
        texel = 1;
    } else if (aspect == vk::ImageAspectFlagBits::eDepth) {
        block_w = block_h = 1;
        texel = (format == vk::Format::eD16Unorm || format == vk::Format::eD16UnormS8Uint) ? 2 : 4;
    }
    const u64 row_length = copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width;
    const u64 height = copy.bufferImageHeight ? copy.bufferImageHeight : copy.imageExtent.height;
    const u64 row_pitch = (row_length + block_w - 1) / block_w * texel;
    const u64 slice_pitch = (height + block_h - 1) / block_h * row_pitch;
    const u64 width_blocks = (copy.imageExtent.width + block_w - 1) / block_w;
    const u64 height_blocks = (copy.imageExtent.height + block_h - 1) / block_h;
    const u64 slices = u64(copy.imageExtent.depth) * copy.imageSubresource.layerCount;
    if (slices == 0 || height_blocks == 0 || width_blocks == 0) {
        return 0;
    }
    return (slices - 1) * slice_pitch + (height_blocks - 1) * row_pitch + width_blocks * texel;
}

void MemCheckImageRegion(const char* what, const VideoCore::Buffer* buffer, u64 region_offset,
                         u64 region_size, std::span<const vk::BufferImageCopy> copies,
                         vk::Format format, u32 width, u32 height, u32 layers) {
    u64 end = region_offset;
    for (const auto& copy : copies) {
        end = std::max<u64>(end, copy.bufferOffset + MemCheckCopyExtent(copy, format));
    }
    if (end <= region_offset + region_size) {
        return;
    }
    static std::atomic<u32> count{0};
    const u32 n = count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20) {
        std::printf("Memory check: %s writes 0x%llx bytes into a region of 0x%llx at +0x%llx of a "
                    "buffer of 0x%llx (device 0x%llx): %s %ux%u, %u layers, %zu copies, aspect %s\n",
                    what, static_cast<unsigned long long>(end - region_offset),
                    static_cast<unsigned long long>(region_size),
                    static_cast<unsigned long long>(region_offset),
                    static_cast<unsigned long long>(buffer ? buffer->SizeBytes() : 0),
                    static_cast<unsigned long long>(buffer ? buffer->BufferDeviceAddress() : 0),
                    vk::to_string(format).c_str(), width, height, layers, copies.size(),
                    copies.empty() ? "-"
                                   : vk::to_string(copies[0].imageSubresource.aspectMask).c_str());
#ifndef _WIN32
        if (n <= 3) {
            PrintHostBacktrace("Memory check:   at");
        }
#endif
        std::fflush(stdout);
    } else if (n == 21) {
        std::printf("Memory check: more than 20 region overruns - the rest not printed\n");
    }
}

void NoteHeapPipeline(const std::string& name, u32 bindings) {
    static std::atomic<u32> count{0};
    const u32 n = count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20) {
        std::printf("Memory check: pipeline %s has %u bindings: its descriptors are sets from the "
                    "descriptor heap (%u so far)\n", name.c_str(), bindings, n);
    }
}

void Runtime::CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                         std::span<const vk::BufferCopy> copies, bool host_readback) {
    scheduler.EndRendering();
    if (MemCheckEnabled()) { // g2-arm64 diagnosis
        for (const auto& copy : copies) {
            MemCheckRange("a copy reads", src, copy.srcOffset, copy.size);
            MemCheckRange("a copy writes", dst, copy.dstOffset, copy.size);
        }
    }

    // bbport: many regions (HLE copy shaders) are tracked as one bounding range per buffer:
    // conservative for barriers, and two tree lookups instead of two per region.
    const bool bounded = copies.size() > 4;
    u64 src_min = ~0ULL, src_max = 0, dst_min = ~0ULL, dst_max = 0;
    if (bounded) {
        for (const auto& copy : copies) {
            src_min = std::min<u64>(src_min, copy.srcOffset);
            src_max = std::max<u64>(src_max, copy.srcOffset + copy.size);
            dst_min = std::min<u64>(dst_min, copy.dstOffset);
            dst_max = std::max<u64>(dst_max, copy.dstOffset + copy.size);
        }
    }

    bool src_written = false, dst_used = false;
    if (bounded) {
        src_written = IsBufferAccessed(src, src_min, src_max - src_min);
        dst_used = IsBufferAccessed(dst, dst_min, dst_max - dst_min, true);
    } else {
        for (const auto& copy : copies) {
            src_written |= IsBufferAccessed(src, copy.srcOffset, copy.size);
            dst_used |= IsBufferAccessed(dst, copy.dstOffset, copy.size, true);
        }
    }
    const bool copy_only = host_readback && src_written && !dst_used && src != dst && writer_stages;
    if (copy_only) BeforeImageAccess();
    if (copy_only && writer_stages && image_barriers.empty()) {
        // Dedicated staging destination. Leave the tracker intact: this dependency
        // only covers the copy, later shader accesses must still see the hazard.
        const vk::MemoryBarrier2 barrier{
            .srcStageMask = writer_stages,
            .srcAccessMask = memory_barrier.srcAccessMask,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        scheduler.Record([barrier](vk::CommandBuffer cmd) {
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
        });
        ++narrow_readbacks;
        BBP_ADD(copy_only, 1);
    } else if (src_written || dst_used) {
        FlushBarriers();
    }

    if (host_readback) scheduler.NoteHostReadback();
    scheduler.Record([src_handle = src->Handle(), dst_handle = dst->Handle(),
                      regions = scheduler.RecordData(copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBuffer(src_handle, dst_handle, regions.size(), regions.data());
    });

    if (bounded) {
        AccessBuffer(src, src_min, src_max - src_min, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
        AccessBuffer(dst, dst_min, dst_max - dst_min, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
        return;
    }
    for (const auto& copy : copies) {
        AccessBuffer(src, copy.srcOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
        AccessBuffer(dst, copy.dstOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value) {
    scheduler.EndRendering();
    if (MemCheckEnabled()) { // g2-arm64 diagnosis
        MemCheckRange("a fill writes", dst, offset, size == VK_WHOLE_SIZE ? 0 : size);
    }

    if (IsBufferAccessed(dst, offset, size, true)) {
        FlushBarriers();
    }

    scheduler.Record([handle = dst->Handle(), offset, size, value](vk::CommandBuffer cmdbuf) {
        cmdbuf.fillBuffer(handle, offset, size, value);
    });

    AccessBuffer(dst, offset, size, vk::PipelineStageFlagBits2::eClear,
                 vk::AccessFlagBits2::eTransferWrite);
}

void Runtime::InlineData(VideoCore::Buffer* dst, u64 offset, u32 value) {
    scheduler.EndRendering();
    if (MemCheckEnabled()) { // g2-arm64 diagnosis
        MemCheckRange("an inline write", dst, offset, sizeof(value));
    }

    if (IsBufferAccessed(dst, offset, sizeof(value), true)) {
        FlushBarriers();
    }

    scheduler.Record([handle = dst->Handle(), offset, value](vk::CommandBuffer cmdbuf) {
        cmdbuf.updateBuffer(handle, offset, sizeof(value), &value);
    });

    AccessBuffer(dst, offset, sizeof(value), vk::PipelineStageFlagBits2::eCopy,
                 vk::AccessFlagBits2::eTransferWrite);
}

// bbport diagnosis: BB_STORE_REPORT=1: render pass stores that nothing reads. A pass storing an
// attachment leaves it pending; a read of the image (a transition for sampling, copying, any
// shader read, or a later pass loading it) settles it; a later pass clearing it or overwriting
// it unread (BB_OVERWRITE_LOADS) counts the store as wasted. Every 10 s: stores/s, wasted/s and
// the passes (first draw's pixel shader, size, color/depth) with the most wasted.
namespace {
std::mutex g_store_mutex;
// Pending stores as guest memory ranges: a render target, the texture reading the same memory
// (another image object, an alias, a whole mip chain) and a mip level all overlap or not.
struct PendingStore {
    u64 begin, end, key;
};
std::vector<PendingStore> g_store_pending;
std::unordered_map<u64, std::array<u64, 2>> g_store_counts; // key -> stores, wasted
u64 g_store_reads = 0, g_store_read_hits = 0;

// Removes the pending stores overlapping [begin, end); counts them as wasted when `wasted`.
u64 SettlePending(u64 begin, u64 end, bool wasted) {
    u64 n = 0;
    for (size_t i = 0; i < g_store_pending.size();) {
        const auto& p = g_store_pending[i];
        if (p.begin < end && begin < p.end) {
            if (wasted) {
                ++g_store_counts[p.key][1];
            }
            g_store_pending[i] = g_store_pending.back();
            g_store_pending.pop_back();
            ++n;
        } else {
            ++i;
        }
    }
    return n;
}
} // namespace

bool StoreTrackEnabled() {
    static const bool on = std::getenv("BB_STORE_REPORT") != nullptr;
    return on;
}

// A read of guest memory [begin, end) (sampling, copying, any shader read).
void StoreTrackRead(u64 begin, u64 end) {
    std::scoped_lock lk{g_store_mutex};
    ++g_store_reads;
    g_store_read_hits += SettlePending(begin, end, false);
}

// A pass's attachment covering [begin, end): overwritten (cleared or not loaded) or loaded, and
// whether the pass stores it.
void StoreTrackPass(u64 begin, u64 end, bool overwrite, bool stores, u64 key) {
    std::scoped_lock lk{g_store_mutex};
    SettlePending(begin, end, overwrite);
    if (stores) {
        ++g_store_counts[key][0];
        if (g_store_pending.size() < 4096) {
            g_store_pending.push_back({begin, end, key});
        }
    }
    static auto window = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(10)) {
        return;
    }
    const double secs = std::chrono::duration<double>(now - window).count();
    window = now;
    u64 total = 0, wasted = 0;
    std::vector<std::pair<u64, u64>> order;
    for (const auto& [k, c] : g_store_counts) {
        total += c[0];
        wasted += c[1];
        if (c[1]) {
            order.push_back({c[1], k});
        }
    }
    std::sort(order.rbegin(), order.rend());
    std::printf("Store report: %.0f stores/s, %.0f wasted/s (stored, then cleared or overwritten "
                "unread); reads %.0f/s settling %.0f/s; top (ps, size, kind: stores/s, wasted/s):\n",
                total / secs, wasted / secs, g_store_reads / secs, g_store_read_hits / secs);
    g_store_reads = g_store_read_hits = 0;
    for (size_t i = 0; i < order.size() && i < 25; ++i) {
        const u64 k = order[i].second;
        const auto& c = g_store_counts[k];
        std::printf("  ps %08x %ux%u %s: %.1f, %.1f\n", u32(k >> 32), u32(k >> 15) & 0x7fff,
                    u32(k) & 0x7fff, (k >> 30) & 1 ? "depth" : "color", c[0] / secs, c[1] / secs);
    }
    g_store_counts.clear();
}

bool Runtime::Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                      vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                      std::optional<VideoCore::SubresourceRange> subres_range) {
    if (StoreTrackEnabled() &&
        (dst_access & (vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderSampledRead |
                       vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eTransferRead |
                       vk::AccessFlagBits2::eInputAttachmentRead | vk::AccessFlagBits2::eMemoryRead))) {
        StoreTrackRead(image->info.guest_address, image->info.guest_address + image->info.guest_size);
    }
    BeforeImageAccess();
    if (scene_targets) scene_targets->NativeAccess(*image, dst_access);
    const size_t prev_num_barriers = static_cast<size_t>(image_barriers.size());
    image->GetBarriers(image_barriers, dst_layout, dst_access, dst_stage, subres_range);
    return image_barriers.size() != prev_num_barriers;
}

Runtime::TransferMark::TransferMark(Runtime& runtime, const char* what,
                                    const VideoCore::Image& image) {
    profiler = GpuProfiler::Get();
    if (!profiler || !profiler->Records(&runtime.scheduler)) {
        profiler = nullptr;
        return;
    }
    resume = profiler->Current();
    const auto& info = image.info;
    const u64 key = (u64(reinterpret_cast<uintptr_t>(what)) << 20) ^
                    (u64(info.pixel_format) << 40) ^ (u64(info.size.width) << 16) ^
                    info.size.height ^ 0x7A5Full;
    profiler->Mark(key, [&] {
        return fmt::format("{} {} {}x{}", what, vk::to_string(info.pixel_format),
                           info.size.width, info.size.height);
    });
}

Runtime::TransferMark::~TransferMark() {
    if (profiler && resume) {
        profiler->Resume(resume);
    }
}

void Runtime::UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                          std::span<const vk::BufferImageCopy> upload_copies) {
    SetBackingSamples(dst, dst->info.num_samples, false);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image upload", *dst};

    bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferWrite);
    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        needs_flush |= IsBufferAccessed(src, copy.bufferOffset, copy_size);
        if (MemCheckEnabled()) { // g2-arm64 diagnosis
            MemCheckRange("an image upload reads", src, copy.bufferOffset,
                          MemCheckCopyExtent(copy, dst->info.pixel_format));
        }
    }
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_handle = src->Handle(), image = dst->GetImage(),
                      regions = scheduler.RecordData(upload_copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBufferToImage(src_handle, image, vk::ImageLayout::eTransferDstOptimal,
                                 regions.size(), regions.data());
    });

    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        AccessBuffer(src, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
    }

    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                            std::span<const vk::BufferImageCopy> download_copies) {
    SetBackingSamples(src, src->info.num_samples);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image download", *src};

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        needs_flush |= IsBufferAccessed(dst, copy.bufferOffset, copy_size, true);
        if (MemCheckEnabled()) { // g2-arm64 diagnosis
            MemCheckRange("an image download writes", dst, copy.bufferOffset,
                          MemCheckCopyExtent(copy, src->info.pixel_format));
        }
    }
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([image = src->GetImage(), buffer = dst->Handle(),
                      regions = scheduler.RecordData(download_copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, buffer,
                                 regions.size(), regions.data());
    });

    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        AccessBuffer(dst, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::CopyImage(VideoCore::Image* src, VideoCore::Image* dst) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);

    // Format mismatch warning (safe but useful)
    if (src->info.pixel_format != dst->info.pixel_format) {
        LOG_DEBUG(Render_Vulkan,
                  "Copy between different formats: src={}, dst={}. "
                  "Result may be undefined.",
                  vk::to_string(src->info.pixel_format), vk::to_string(dst->info.pixel_format));
    }

    const u32 base_width = src->info.size.width;
    const u32 base_height = src->info.size.height;
    const u32 base_depth =
        dst->info.type == AmdGpu::ImageType::Color3D ? dst->info.size.depth : src->info.size.depth;

    // Match sample count before copying
    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    boost::container::small_vector<vk::ImageCopy, 8> regions;

    const vk::ImageAspectFlags src_aspect = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
    const vk::ImageAspectFlags dst_aspect = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;

    const bool src_is_2d = ConvertImageType(src->info.type) == vk::ImageType::e2D;
    const bool src_is_3d = ConvertImageType(src->info.type) == vk::ImageType::e3D;

    const bool dst_is_2d = ConvertImageType(dst->info.type) == vk::ImageType::e2D;
    const bool dst_is_3d = ConvertImageType(dst->info.type) == vk::ImageType::e3D;

    const bool is_2d_to_3d = src_is_2d && dst_is_3d;
    const bool is_3d_to_2d = src_is_3d && dst_is_2d;
    const bool is_same_type = !is_2d_to_3d && !is_3d_to_2d;

    for (u32 mip = 0; mip < num_mips; ++mip) {
        const u32 mip_w = std::max(base_width >> mip, 1u);
        const u32 mip_h = std::max(base_height >> mip, 1u);
        const u32 mip_d = std::max(base_depth >> mip, 1u);

        const auto [src_layers, dst_layers] = SanitizeCopyLayers(src->info, dst->info, mip_d);

        vk::ImageCopy region{};
        region.srcSubresource.aspectMask = src_aspect;
        region.srcSubresource.mipLevel = mip;
        region.srcSubresource.baseArrayLayer = 0;
        region.dstSubresource.aspectMask = dst_aspect;
        region.dstSubresource.mipLevel = mip;
        region.dstSubresource.baseArrayLayer = 0;

        if (is_same_type) {
            // 2D->2D OR 3D->3D
            if (src_is_3d) {
                // 3D images must use layerCount=1
                region.srcSubresource.layerCount = 1;
                region.dstSubresource.layerCount = 1;
                region.extent = vk::Extent3D(mip_w, mip_h, mip_d);
            } else {
                // Array images
                const u32 copy_layers = std::min(src_layers, dst_layers);
                region.srcSubresource.layerCount = copy_layers;
                region.dstSubresource.layerCount = copy_layers;
                region.extent = vk::Extent3D(mip_w, mip_h, 1);
            }
        } else if (is_2d_to_3d) {
            // 2D array -> 3D volume
            region.srcSubresource.layerCount = src_layers;
            region.dstSubresource.layerCount = 1;
            region.extent = vk::Extent3D(mip_w, mip_h, src_layers);
        } else if (is_3d_to_2d) {
            // 3D volume -> 2D array
            region.srcSubresource.layerCount = 1;
            region.dstSubresource.layerCount = dst_layers;
            region.extent = vk::Extent3D(mip_w, mip_h, dst_layers);
        }

        regions.push_back(region);
    }

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      regions](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, regions);
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyImageWithBuffer(VideoCore::Image* src, VideoCore::Image* dst,
                                  const VideoCore::Buffer* buffer, u64 offset) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);
    const u32 num_layers = std::min(src->info.resources.layers, dst->info.resources.layers);
    ASSERT(src->info.resources.layers == dst->info.resources.layers && num_mips == 1);

    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    vk::BufferImageCopy buffer_copy = {
        .bufferOffset = offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource{
            .aspectMask = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
            .mipLevel = 0u,
            .baseArrayLayer = 0,
            .layerCount = num_layers,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {src->info.size.width, src->info.size.height, src->info.size.depth},
    };
    const auto copy_size = BufferImageCopySize(buffer_copy, src->info.pixel_format);

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    needs_flush |= IsBufferAccessed(buffer, offset, copy_size);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto download_copy = buffer_copy;
    buffer_copy.imageSubresource.aspectMask = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      handle = buffer->Handle(), download_copy,
                      upload_copy = buffer_copy](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImageToBuffer(src_image, vk::ImageLayout::eTransferSrcOptimal, handle,
                                 download_copy);
        const vk::MemoryBarrier2 post_copy_barrier = {
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .dependencyFlags = vk::DependencyFlagBits::eByRegion,
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &post_copy_barrier,
        });
        cmdbuf.copyBufferToImage(handle, dst_image, vk::ImageLayout::eTransferDstOptimal,
                                 upload_copy);
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice) {
    const auto dst_dim = dst->info.props.is_block ? 2 : 0;
    const auto mip_block_w = std::max(dst->info.size.width >> (mip + dst_dim), 1u);
    const auto mip_block_h = std::max(dst->info.size.height >> (mip + dst_dim), 1u);
    const auto mip_block_p = std::max(dst->info.mips_layout[mip].pitch >> dst_dim, 1u);

    const auto src_dim = src->info.props.is_block ? 2 : 0;
    ASSERT(mip_block_w == (src->info.size.width >> src_dim));
    ASSERT(mip_block_h == (src->info.size.height >> src_dim));
    ASSERT(mip_block_p == (src->info.pitch >> src_dim));

    const auto [src_layers, dst_layers] =
        SanitizeCopyLayers(src->info, dst->info, src->info.size.depth);

    const vk::ImageCopy image_copy{
        .srcSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = src_layers,
        },
        .dstSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = mip,
            .baseArrayLayer = slice,
            .layerCount = dst_layers,
        },
        .extent = {src->info.size.width, src->info.size.height, src->info.size.depth},
    };

    SetBackingSamples(dst, dst->info.num_samples);
    SetBackingSamples(src, src->info.num_samples);

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      image_copy](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, image_copy);
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst) {
    if (src->info.num_samples == 1 && dst->info.num_samples == 1) {
        if (instance.IsMaintenance8Supported() ||
            src->info.props.is_depth == dst->info.props.is_depth) {
            CopyImage(src, dst);
        } else {
            // Perform depth from/to color copy using the intermediate copy buffer.
            // g2-arm64: a buffer of the copy's size, not a fixed 128 MiB: without maintenance8
            // (Turnip 26.2) every depth<->color overlap took a dedicated 128 MiB device-local
            // buffer, which the pool freed 20 s later and created again (the Memory line's VMA
            // swinging by 128 MiB every ~30 s in U3, 64 MiB mapped and unmapped by KGSL each
            // time). A 720p depth copy is ~3.5 MiB.
            const vk::BufferImageCopy probe = {
                .imageSubresource{
                    .aspectMask = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                    .layerCount = std::min(src->info.resources.layers, dst->info.resources.layers),
                },
                .imageExtent = {src->info.size.width, src->info.size.height, src->info.size.depth},
            };
            const u64 copy_size = BufferImageCopySize(probe, src->info.pixel_format);
            const auto copy_ref = staging_pool.Request(std::max<u64>(copy_size, 64_KB),
                                                       VideoCore::MemoryType::DeviceLocal);
            CopyImageWithBuffer(src, dst, copy_ref.buffer, copy_ref.offset);
        }
    } else if (src->info.num_samples == 1 && dst->info.num_samples > 1 &&
               dst->info.props.is_depth) {
        // Perform a rendering pass to transfer the channels of source as samples in dest.
        bool needs_flush =
            Transit(src, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);
        needs_flush |= Transit(dst, vk::ImageLayout::eDepthStencilAttachmentOptimal,
                               vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits2::eLateFragmentTests,
                               vk::AccessFlagBits2::eDepthStencilAttachmentWrite);
        if (needs_flush) {
            FlushBarriers();
        }

        blit_helper->ReinterpretColorAsMsDepth(
            dst->info.size.width, dst->info.size.height, dst->info.num_samples,
            src->info.pixel_format, dst->info.pixel_format, src->GetImage(), dst->GetImage());
    } else {
        LOG_WARNING(Render_Vulkan, "Unimplemented depth overlap copy");
    }
}

void Runtime::CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                               const VideoCore::SubresourceRange& sub_range) {
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto aspect_mask = src->aspect_mask & dst->aspect_mask;

    const vk::ImageCopy region = {
        .srcSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = sub_range.extent.layers,
        },
        .srcOffset = {0, 0, 0},
        .dstSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = sub_range.extent.layers,
        },
        .dstOffset = {0, 0, 0},
        .extent = {dst->info.size.width, dst->info.size.height, 1},
    };

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      region](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, region);
    });

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                           const VideoCore::SubresourceRange& src_range,
                           const VideoCore::SubresourceRange& dst_range) {
    SetBackingSamples(dst, 1, false);
    scheduler.EndRendering();

    const bool needs_resolve = src->backing->num_samples != 1;
    const auto dst_stage =
        needs_resolve ? vk::PipelineStageFlagBits2::eResolve : vk::PipelineStageFlagBits2::eCopy;

    bool needs_flush = Transit(src, vk::ImageLayout::eTransferSrcOptimal, dst_stage,
                               vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal, dst_stage,
                           vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto [src_layers, dst_layers] = SanitizeCopyLayers(src->info, dst->info, 1);
    if (!needs_resolve) {
        const vk::ImageCopy region = {
            .srcSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = src_range.base.layer,
                .layerCount = src_layers,
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = dst_range.base.layer,
                .layerCount = dst_layers,
            },
            .dstOffset = {0, 0, 0},
            .extent = {src->info.size.width, src->info.size.height, 1},
        };
        scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                          region](vk::CommandBuffer cmdbuf) {
            cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                             vk::ImageLayout::eTransferDstOptimal, region);
        });
    } else {
        const vk::ImageResolve region = {
            .srcSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = src_range.base.layer,
                .layerCount = src_layers,
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = dst_range.base.layer,
                .layerCount = dst_layers,
            },
            .dstOffset = {0, 0, 0},
            .extent = {src->info.size.width, src->info.size.height, 1},
        };
        scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                          region](vk::CommandBuffer cmdbuf) {
            cmdbuf.resolveImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                                vk::ImageLayout::eTransferDstOptimal, region);
        });
    }

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                         const vk::ClearValue& clear_value) {
    scheduler.EndRendering();

    const bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear,
                vk::AccessFlagBits2::eTransferWrite, range);
    if (needs_flush) {
        FlushBarriers();
    }

    const vk::ImageSubresourceRange vk_range = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = range.base.level,
        .levelCount = range.extent.levels,
        .baseArrayLayer = range.base.layer,
        .layerCount = range.extent.layers,
    };
    scheduler.Record([image = dst->GetImage(), color = clear_value.color,
                      vk_range](vk::CommandBuffer cmdbuf) {
        cmdbuf.clearColorImage(image, vk::ImageLayout::eTransferDstOptimal, color, vk_range);
    });

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing) {
    BeforeImageAccess();
    auto& backing = image->backing;
    auto& backing_images = image->backing_images;
    const auto& info = image->info;
    if (!backing || backing->num_samples == num_samples) {
        return;
    }
    ASSERT_MSG(!image->info.props.is_depth, "Swapping samples is only valid for color images");
    VideoCore::Image::BackingImage* new_backing;
    auto it = std::ranges::find(backing_images, num_samples,
                                &VideoCore::Image::BackingImage::num_samples);
    if (it == backing_images.end()) {
        auto new_image_ci = backing->image.image_ci;
        new_image_ci.samples = LiverpoolToVK::NumSamples(num_samples, image->supported_samples);

        new_backing = &backing_images.emplace_back();
        new_backing->num_samples = num_samples;
        new_backing->image = VideoCore::UniqueImage{instance.GetDevice(), instance.GetAllocator()};
        new_backing->image.Create(new_image_ci);

        Vulkan::SetObjectName(instance.GetDevice(), new_backing->image.image,
                              "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{} (backing)",
                              info.size.width, info.size.height, info.size.depth,
                              AmdGpu::NameOf(info.tile_mode), vk::to_string(info.pixel_format),
                              info.guest_address, info.guest_size, info.resources.layers,
                              info.resources.levels, num_samples);
    } else {
        new_backing = std::addressof(*it);
    }

    if (copy_backing) {
        scheduler.EndRendering();
        ASSERT(image->info.resources.levels == 1 && image->info.resources.layers == 1);

        // Transition current backing to shader read layout
        Transit(image, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);

        // Transition dest backing to color attachment layout, not caring of previous contents
        constexpr auto dst_stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
        constexpr auto dst_access =
            vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite;
        constexpr auto dst_layout = vk::ImageLayout::eColorAttachmentOptimal;
        image_barriers.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = new_backing->image,
            .subresourceRange{
                .aspectMask = image->aspect_mask,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = image->info.resources.layers,
            },
        });
        FlushBarriers();

        // Copy between ms and non ms backing images
        blit_helper->CopyBetweenMsImages(
            info.size.width, info.size.height, new_backing->num_samples, info.pixel_format,
            backing->num_samples > 1, backing->image, new_backing->image);

        // Update current layout in tracker to new backings layout
        new_backing->state.layout = dst_layout;
        new_backing->state.access_mask = dst_access;
        new_backing->state.pl_stage = dst_stage;
    }

    backing = new_backing;
}

bool Runtime::IsBufferAccessed(const VideoCore::Buffer* handle, u64 offset, u64 size,
                               bool check_read_access) {
    const AddressRange range = {
        .resource = reinterpret_cast<u64>(handle),
        .range_start = offset,
        .range_end = offset + size - 1,
    };
    bool has_access = barrier_tracker.FindRange(range, Access::Write);
    if (check_read_access && !has_access) {
        has_access |= barrier_tracker.FindRange(range, Access::Read);
    }
    return has_access;
}

void Runtime::AccessBuffer(const VideoCore::Buffer* handle, u64 offset, u64 size,
                           vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access) {
    AddressRange range = {
        .resource = reinterpret_cast<u64>(handle),
        .range_start = offset,
        .range_end = offset + size - 1,
    };

    constexpr static vk::AccessFlags2 READ_MASK =
        vk::AccessFlagBits2::eIndexRead | vk::AccessFlagBits2::eVertexAttributeRead |
        vk::AccessFlagBits2::eUniformRead | vk::AccessFlagBits2::eShaderRead |
        vk::AccessFlagBits2::eColorAttachmentRead |
        vk::AccessFlagBits2::eDepthStencilAttachmentRead | vk::AccessFlagBits2::eTransferRead |
        vk::AccessFlagBits2::eMemoryRead;

    constexpr static vk::AccessFlags2 WRITE_MASK =
        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eColorAttachmentWrite |
        vk::AccessFlagBits2::eDepthStencilAttachmentWrite | vk::AccessFlagBits2::eTransferWrite |
        vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eTransformFeedbackWriteEXT;

    // bbport: reads are tracked at 4 KiB granularity. Constant data comes from ring allocations
    // at a new offset every draw; rounded, they land in ranges already present and the
    // insert returns early instead of growing the tree until the next barrier flush.
    // Wider read ranges only add barriers, never drop one.
    if (!(src_access & WRITE_MASK) && !BbToggle::Disabled(BbToggle::CoarseReadTracking)) {
        range.range_start &= ~u64{0xFFF};
        range.range_end |= 0xFFF;
    }
    const auto insert = [&](Access access) {
        if (BbToggle::Disabled(BbToggle::AccessMemo)) {
            barrier_tracker.InsertRange(range, access);
            return;
        }
        u64 hash = range.resource ^ range.range_start * 0x9E3779B97F4A7C15ull ^
                   range.range_end << 13 ^ u64(access) << 61;
        hash = (hash ^ hash >> 31) * 0xFF51AFD7ED558CCDull;
        auto& memo = access_memo[(hash ^ hash >> 29) % access_memo.size()];
        if (memo.epoch == access_epoch && memo.resource == range.resource &&
            memo.start == range.range_start && memo.end == range.range_end &&
            memo.access == u32(access)) {
            return;
        }
        barrier_tracker.InsertRange(range, access);
        memo = {range.resource, range.range_start, range.range_end, access_epoch, u32(access)};
    };
    if (src_access & WRITE_MASK) {
        writer_stages |= src_stage;
        insert(Access::Write);
    }
    if (src_access & READ_MASK) {
        insert(Access::Read);
    }

    memory_barrier.srcStageMask |= src_stage;
    memory_barrier.srcAccessMask |= src_access & WRITE_MASK;
}

namespace {
// Profiling (detailed, deep): the image barriers flushed while a render pass was open, by layout
// change and whether the image was written before (a write needs the barrier; the pass ends for
// it). Written by the front thread; the writer thread reports once a second.
struct BreakKind {
    std::atomic<u32> key{0}; // old layout << 16 | new layout << 1 | src had writes; 0 = empty
    std::atomic<u64> count{0};
};
constexpr size_t kBreakKinds = 64;
BreakKind g_break_kinds[kBreakKinds];
std::atomic<u64> g_break_memory_only{0};

void NoteBreakBarrier(const vk::ImageMemoryBarrier2& b) {
    constexpr auto writes = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderWrite |
                            vk::AccessFlagBits2::eShaderStorageWrite | vk::AccessFlagBits2::eMemoryWrite |
                            vk::AccessFlagBits2::eColorAttachmentWrite |
                            vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
    const u32 key = (u32(b.oldLayout) & 0x7fff) << 16 | (u32(b.newLayout) & 0x7fff) << 1 |
                    u32(bool(b.srcAccessMask & writes)) | 0x80000000u;
    for (size_t i = 0, h = (key * 2654435761u) % kBreakKinds; i < kBreakKinds; ++i, h = (h + 1) % kBreakKinds) {
        u32 cur = g_break_kinds[h].key.load(std::memory_order_relaxed);
        if (cur == 0) {
            g_break_kinds[h].key.store(key, std::memory_order_relaxed);
            cur = key;
        }
        if (cur == key) {
            g_break_kinds[h].count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

// bbport diagnosis: which barriers end a pass that then resumes (the same attachments begin
// again): FlushBarriers arms the barriers of the break, the scheduler's next BeginRendering
// counts them when it is a resume (NoteResumeCause) and disarms them either way. Layouts raw.
struct LastBreak {
    bool armed = false;
    bool memory_only = false;
    u32 count = 0;
    std::array<std::array<u32, 4>, 8> barriers{}; // old layout, new layout, aspect, after write
};
LastBreak g_last_break;
std::mutex g_resume_mutex;
std::map<std::array<u32, 4>, u64> g_resume_causes;
u64 g_resume_memory_only = 0;

void ResumeCauseReport(void* file, uint64_t now) {
    FILE* f = static_cast<FILE*>(file);
    std::scoped_lock lk{g_resume_mutex};
    std::fprintf(f, "{\"type\":\"pass_resume_causes\",\"ns\":%llu,\"memory_only\":%llu,\"barriers\":[",
                 (unsigned long long)now, (unsigned long long)g_resume_memory_only);
    bool first = true;
    for (const auto& [k, n] : g_resume_causes) {
        std::fprintf(f, "%s{\"old\":%u,\"new\":%u,\"aspect\":%u,\"after_write\":%u,\"count\":%llu}",
                     first ? "" : ",", k[0], k[1], k[2], k[3], (unsigned long long)n);
        first = false;
    }
    std::fputs("]}\n", f);
}

void BreakReport(void* file, uint64_t now) {
    FILE* f = static_cast<FILE*>(file);
    std::fprintf(f, "{\"type\":\"pass_break_barriers\",\"ns\":%llu,\"memory_only\":%llu,\"kinds\":[",
                 (unsigned long long)now, (unsigned long long)g_break_memory_only.load(std::memory_order_relaxed));
    bool first = true;
    for (auto& k : g_break_kinds) {
        const u32 key = k.key.load(std::memory_order_relaxed);
        if (!key) continue;
        std::fprintf(f, "%s{\"old\":\"%s\",\"new\":\"%s\",\"after_write\":%d,\"count\":%llu}", first ? "" : ",",
                     vk::to_string(vk::ImageLayout((key >> 16) & 0x7fff)).c_str(),
                     vk::to_string(vk::ImageLayout((key >> 1) & 0x7fff)).c_str(), int(key & 1),
                     (unsigned long long)k.count.load(std::memory_order_relaxed));
        first = false;
    }
    std::fputs("]}\n", f);
}
} // namespace

// bbport: images that a compute shader wrote (GENERAL) and a draw then sampled in the middle
// of a render pass: their transition broke the pass, which then resumed (U3 museum: ~3.5 a
// frame). Learned here; the rasterizer moves them to "sampled" right after the dispatches that
// write them, outside any pass (EagerSampleImage). BB_EAGER_SAMPLE=0: off.
namespace {
std::array<VkImage, 64> g_eager_images{};
u32 g_eager_count = 0;
} // namespace

bool EagerSampleEnabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_EAGER_SAMPLE");
        return !(env && env[0] == '0');
    }();
    return on;
}

bool EagerSampleImage(vk::Image image) {
    const VkImage handle = image;
    for (u32 i = 0; i < g_eager_count; ++i) {
        if (g_eager_images[i] == handle) {
            return true;
        }
    }
    return false;
}

static void LearnEagerSample(vk::Image image) {
    if (EagerSampleImage(image) || g_eager_count == g_eager_images.size()) {
        return;
    }
    g_eager_images[g_eager_count++] = image;
}

// Called by the scheduler at BeginRendering (bbp_detail): `resume` when it reopens the pass that
// just ended.
void NoteResumeCause(bool resume) {
    if (!g_last_break.armed) {
        return;
    }
    g_last_break.armed = false;
    if (!resume) {
        return;
    }
    std::scoped_lock lk{g_resume_mutex};
    if (g_last_break.memory_only) {
        ++g_resume_memory_only;
    }
    for (u32 i = 0; i < g_last_break.count; ++i) {
        ++g_resume_causes[g_last_break.barriers[i]];
    }
}

void Runtime::FlushBarriers() {
    BeforeImageAccess();
    vk::DependencyInfo dep_info{};

    if (memory_barrier.srcStageMask) {
        dep_info.pMemoryBarriers = &memory_barrier;
        dep_info.memoryBarrierCount = 1U;
    }
    if (!image_barriers.empty()) {
        dep_info.pImageMemoryBarriers = image_barriers.data();
        dep_info.imageMemoryBarrierCount = static_cast<u32>(image_barriers.size());
    }

    if (!dep_info.memoryBarrierCount && !dep_info.imageMemoryBarrierCount) {
        return;
    }

    BBP_ADD(barriers, 1);
    BBP_ADD(image_barriers, dep_info.imageMemoryBarrierCount);
    if (bbp_detail && scheduler.IsRendering()) {
        static const bool registered = (bbp_add_reporter(BreakReport), true);
        (void)registered;
        if (!dep_info.imageMemoryBarrierCount) {
            g_break_memory_only.fetch_add(1, std::memory_order_relaxed);
        }
        for (const auto& b : image_barriers) {
            NoteBreakBarrier(b);
        }
        static const bool resume_registered = (bbp_add_reporter(ResumeCauseReport), true);
        (void)resume_registered;
        constexpr auto writes = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderWrite |
                                vk::AccessFlagBits2::eShaderStorageWrite | vk::AccessFlagBits2::eMemoryWrite |
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
        g_last_break.armed = true;
        g_last_break.memory_only = dep_info.imageMemoryBarrierCount == 0;
        g_last_break.count = 0;
        for (const auto& b : image_barriers) {
            if (g_last_break.count == g_last_break.barriers.size()) {
                break;
            }
            g_last_break.barriers[g_last_break.count++] = {
                u32(b.oldLayout), u32(b.newLayout), u32(b.subresourceRange.aspectMask),
                u32(bool(b.srcAccessMask & writes))};
        }
    }
    if (EagerSampleEnabled() && scheduler.IsRendering()) {
        for (const auto& b : image_barriers) {
            if (b.oldLayout == vk::ImageLayout::eGeneral &&
                b.newLayout == vk::ImageLayout::eShaderReadOnlyOptimal) {
                LearnEagerSample(b.image);
            }
        }
    }
    if (!dep_info.imageMemoryBarrierCount && scheduler.IsRendering()) {
        ++buffer_pass_breaks;
        BBP_ADD(buffer_breaks, 1);
    }
    scheduler.EndRendering();
    scheduler.Record([memory = memory_barrier, has_memory = dep_info.memoryBarrierCount != 0,
                      images = scheduler.RecordData(std::span<const vk::ImageMemoryBarrier2>(
                          image_barriers.data(), image_barriers.size()))](vk::CommandBuffer cmdbuf) {
        const vk::DependencyInfo info = {
            .memoryBarrierCount = has_memory ? 1U : 0U,
            .pMemoryBarriers = has_memory ? &memory : nullptr,
            .imageMemoryBarrierCount = static_cast<u32>(images.size()),
            .pImageMemoryBarriers = images.data(),
        };
        cmdbuf.pipelineBarrier2(info);
    });

    writer_stages = {};
    memory_barrier.srcStageMask = vk::PipelineStageFlagBits2::eNone;
    memory_barrier.srcAccessMask = vk::AccessFlagBits2::eNone;

    image_barriers.clear();
    barrier_tracker.Clear();
    ++access_epoch;
}

} // namespace Vulkan
