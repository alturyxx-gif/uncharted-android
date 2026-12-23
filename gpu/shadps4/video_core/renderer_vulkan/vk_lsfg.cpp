// SPDX-License-Identifier: GPL-2.0-or-later
// AHardwareBuffer ownership pattern adapted from the GOW3 Android GPL-2.0-or-later
// integration (1e3350ee), using the MIT Bloodframe C API.
#ifdef __ANDROID__
#include "video_core/renderer_vulkan/vk_lsfg.h"
#include <android/hardware_buffer.h>
#include <vulkan/vulkan_android.h>
#include <dlfcn.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <vector>
#include <vk_mem_alloc.h>
#include "video_core/texture_cache/image.h"
#include <mutex>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "bbport_settings.h"
#include "../../../third_party/bloodframe/bb_lsfg.h"

namespace Vulkan {
namespace {
constexpr u64 WaitNs = 2'000'000'000;
constexpr u32 WarmupFrames = 4;
constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
constexpr vk::ImageSubresourceLayers ColorLayers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};

struct SharedImage {
    AHardwareBuffer* buffer{};
    vk::Image image{};
    vk::DeviceMemory memory{};
    bool initialized{};
};

vk::ImageMemoryBarrier Barrier(vk::Image image, vk::ImageLayout old_layout,
                               vk::ImageLayout new_layout, vk::AccessFlags src,
                               vk::AccessFlags dst, u32 src_family = VK_QUEUE_FAMILY_IGNORED,
                               u32 dst_family = VK_QUEUE_FAMILY_IGNORED) {
    return {.srcAccessMask = src, .dstAccessMask = dst, .oldLayout = old_layout,
            .newLayout = new_layout, .srcQueueFamilyIndex = src_family,
            .dstQueueFamilyIndex = dst_family, .image = image, .subresourceRange = ColorRange};
}

void Blit(vk::CommandBuffer cmd, vk::Image src, vk::Image dst, u32 w, u32 h) {
    const std::array offsets{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(w), s32(h), 1}};
    const vk::ImageBlit blit{ColorLayers, offsets, ColorLayers, offsets};
    cmd.blitImage(src, vk::ImageLayout::eTransferSrcOptimal, dst,
                  vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eNearest);
}
}

struct LosslessFrameGenerator::Impl {
    const Instance& instance;
    void* library{};
    decltype(&bb_lsfg_init) init{};
    decltype(&bb_lsfg_create_context) create_context{};
    decltype(&bb_lsfg_present) present{};
    decltype(&bb_lsfg_wait) wait{};
    decltype(&bb_lsfg_destroy_context) destroy_context{};
    decltype(&bb_lsfg_shutdown) shutdown{};
    decltype(&bb_lsfg_shader_set) shader_set{};
    decltype(&bb_lsfg_diagnostics) diagnostics{};
    BbLsfgInfo info{};
    bool started{};
    bool failed{};
    int context{-1};
    u32 width{}, height{}, multiplier{}, frame{};
    vk::Format format{vk::Format::eR16G16B16A16Sfloat};
    std::array<SharedImage, 2> inputs;
    std::array<SharedImage, 3> outputs;
    vk::UniqueFence fence;
    std::chrono::steady_clock::time_point last{};
    std::chrono::steady_clock::time_point stats_start{};
    u32 real_count{}, generated_count{};
    double total_ms{};

    explicit Impl(const Instance& inst) : instance(inst) {}

    ~Impl() {
        // No transport work remains after a successful frame. Wait for outstanding work on
        // failure before disposing imported images.
        if (fence && failed) {
            std::scoped_lock lock{Scheduler::submit_mutex};
            (void)instance.GetDevice().waitIdle();
        }
        DestroyContext();
        if (started) shutdown();
        if (library) dlclose(library);
    }

    int Fail(const char* reason) {
        std::printf("LSFG: %s; native presentation continues\n", reason);
        std::fflush(stdout);
        failed = true;
        BbSettings::Get().frame_gen_problem = "Lossless Scaling failed; see game log";
        BbSettings::Get().frame_gen = BbSettings::FrameGenOff;
        return -1;
    }

    bool Start(u32 mult) {
        if (!instance.LsfgExternalMemory()) {
            Fail("VK_ANDROID_external_memory_android_hardware_buffer unavailable");
            return false;
        }
        const char* path = std::getenv("BB_LSFG_DLL");
        if (!path || !*path || access(path, R_OK) != 0) {
            Fail("Lossless.dll is missing; import it in the launcher");
            return false;
        }
        library = dlopen("libbloodframe.so", RTLD_NOW | RTLD_LOCAL);
        if (!library) {
            Fail(dlerror());
            return false;
        }
        const auto load = [&](auto& func, const char* name) {
            func = reinterpret_cast<std::remove_reference_t<decltype(func)>>(dlsym(library, name));
            return func != nullptr;
        };
        if (!load(init,"bb_lsfg_init") || !load(create_context,"bb_lsfg_create_context") ||
            !load(present,"bb_lsfg_present") || !load(wait,"bb_lsfg_wait") ||
            !load(destroy_context,"bb_lsfg_destroy_context") || !load(shutdown,"bb_lsfg_shutdown") ||
            !load(shader_set,"bb_lsfg_shader_set") || !load(diagnostics,"bb_lsfg_diagnostics")) {
            Fail("Bloodframe API mismatch");
            return false;
        }
        BbLsfgConfig config{};
        config.vk_get_instance_proc_addr =
            reinterpret_cast<void*>(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr);
        config.dll_path = path;
        const auto props = instance.GetPhysicalDevice().getProperties2<
            vk::PhysicalDeviceProperties2, vk::PhysicalDeviceIDProperties>();
        const auto& ids = props.get<vk::PhysicalDeviceIDProperties>();
        std::memcpy(config.device_uuid, ids.deviceUUID.data(), 16);
        std::memcpy(config.driver_uuid, ids.driverUUID.data(), 16);
        config.flow_scale = BbSettings::Get().lsfg_flow_scale;
        config.performance = BbSettings::Get().lsfg_performance ? 1 : 0;
        config.fp16 = 1;
        if (const char* value = std::getenv("BB_LSFG_FORMAT"); value && std::strcmp(value,"rgba8")==0)
            format = vk::Format::eR8G8B8A8Unorm;
        config.shared_format = static_cast<int32_t>(format);
        config.generation_count = mult - 1;
        char error[512]{};
        if (init(&config, &info, error, sizeof(error)) != 0) {
            Fail(error[0] ? error : "engine initialization failed");
            return false;
        }
        started = true;
        multiplier = mult;
        auto [result, next_fence] = instance.GetDevice().createFenceUnique({});
        if (result != vk::Result::eSuccess) {
            Fail("could not create transport fence");
            return false;
        }
        fence = std::move(next_fence);
        char detail[768]{};
        diagnostics(detail, sizeof(detail));
        std::printf("LSFG: x%u, flow %.2f, %s, format %d, bounded host sync; %s\n",
                    mult, config.flow_scale, config.performance ? "performance" : "quality",
                    config.shared_format, detail);
        BbSettings::Get().frame_gen_problem = nullptr;
        return true;
    }

    void DestroyImage(SharedImage& image) {
        const auto device = instance.GetDevice();
        if (image.image) device.destroyImage(image.image);
        if (image.memory) device.freeMemory(image.memory);
        if (image.buffer) AHardwareBuffer_release(image.buffer);
        image = {};
    }

    void DestroyContext() {
        if (context >= 0) {
            destroy_context(context);
            context = -1;
        }
        for (auto& image : inputs) DestroyImage(image);
        for (auto& image : outputs) DestroyImage(image);
        width = height = frame = 0;
    }

    bool Allocate(SharedImage& image, u64 usage, bool output) {
        const auto device = instance.GetDevice();
        const AHardwareBuffer_Desc desc{
            .width = width, .height = height, .layers = 1,
            .format = format == vk::Format::eR8G8B8A8Unorm ?
                AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM : AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT,
            .usage = usage
        };
        if (AHardwareBuffer_allocate(&desc, &image.buffer) != 0 || !image.buffer) return false;
        // This renderer loads Vulkan dynamically. Use the Android C extension directly
        // so Vulkan-Hpp's dispatcher ABI remains identical in every translation unit.
        const auto get_properties = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
            VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(
                static_cast<VkDevice>(device), "vkGetAndroidHardwareBufferPropertiesANDROID"));
        if (!get_properties) return false;
        VkAndroidHardwareBufferFormatPropertiesANDROID formats{
            .sType=VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
        VkAndroidHardwareBufferPropertiesANDROID properties{
            .sType=VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,.pNext=&formats};
        if (get_properties(static_cast<VkDevice>(device), image.buffer, &properties)!=VK_SUCCESS)
            return false;
        const auto required = output ? VK_FORMAT_FEATURE_BLIT_SRC_BIT : VK_FORMAT_FEATURE_BLIT_DST_BIT;
        if (formats.format != static_cast<VkFormat>(format) || !(formats.formatFeatures & required))
            return false;
        const vk::ExternalMemoryImageCreateInfo external{
            .handleTypes = static_cast<vk::ExternalMemoryHandleTypeFlagBits>(VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID)};
        auto [image_result, handle] = device.createImage({
            .pNext=&external, .imageType=vk::ImageType::e2D, .format=format,
            .extent={width,height,1}, .mipLevels=1, .arrayLayers=1,
            .samples=vk::SampleCountFlagBits::e1, .tiling=vk::ImageTiling::eOptimal,
            .usage=output ? vk::ImageUsageFlagBits::eTransferSrc : vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode=vk::SharingMode::eExclusive, .initialLayout=vk::ImageLayout::eUndefined});
        if (image_result != vk::Result::eSuccess) return false;
        image.image = handle;
        if (!properties.memoryTypeBits) return false;
        const auto memory_props = instance.GetPhysicalDevice().getMemoryProperties();
        u32 type = u32(std::countr_zero(properties.memoryTypeBits));
        for (u32 i=0; i<memory_props.memoryTypeCount; ++i) {
            if ((properties.memoryTypeBits & (1u<<i)) &&
                (memory_props.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
                type=i;
                break;
            }
        }
        const vk::MemoryDedicatedAllocateInfo dedicated{.image=handle};
        const VkImportAndroidHardwareBufferInfoANDROID import{
            .sType=VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
            .pNext=&dedicated,.buffer=image.buffer};
        auto [memory_result, memory] = device.allocateMemory({
            .pNext=&import,.allocationSize=properties.allocationSize,.memoryTypeIndex=type});
        if (memory_result != vk::Result::eSuccess) return false;
        image.memory=memory;
        return device.bindImageMemory(handle,memory,0)==vk::Result::eSuccess;
    }

    bool EnsureContext(u32 w,u32 h) {
        if (context>=0 && width==w && height==h) return true;
        DestroyContext();
        width=w;
        height=h;
        for (auto& image:inputs)
            if (!Allocate(image,info.input_ahb_usage,false)) return false;
        std::array<AHardwareBuffer*,3> buffers{};
        for (u32 i=0;i<multiplier-1;++i) {
            if (!Allocate(outputs[i],info.output_ahb_usage,true)) return false;
            buffers[i]=outputs[i].buffer;
        }
        char error[512]{};
        context=create_context(inputs[0].buffer,inputs[1].buffer,buffers.data(),
                               multiplier-1,w,h,static_cast<int32_t>(format),error,sizeof(error));
        if (context<0) {
            Fail(error[0] ? error : "context creation failed");
            return false;
        }
        char detail[512]{};
        int shader=shader_set(detail,sizeof(detail));
        std::printf("LSFG: context %ux%u, shader set %d (%s)\n",w,h,shader,detail);
        std::fflush(stdout);
        return true;
    }

    bool SubmitAndWait(Scheduler& scheduler, SubmitInfo& submit) {
        auto device=instance.GetDevice();
        if (device.resetFences(*fence)!=vk::Result::eSuccess) return false;
        submit.AddSignal(*fence);
        scheduler.Flush(submit);
        return device.waitForFences(*fence,VK_TRUE,WaitNs)==vk::Result::eSuccess;
    }

    int Generate(Scheduler& scheduler, vk::Image source, vk::Semaphore ready, u64 tick,
                 u32 w,u32 h,u32 mult,std::span<const vk::Image> destination) {
        if (failed) return -1;
        if (!started && !Start(mult)) return -1;
        if (mult!=multiplier || !EnsureContext(w,h)) return Fail("context unavailable");
        const auto now=std::chrono::steady_clock::now();
        // Measure inactivity after the preceding completed frame, rather than including
        // shader compilation or generation in the discontinuity detector. Slow generation
        // must never trigger a perpetual context rebuild and warm-up loop.
        if (last!=decltype(last){} && now-last>std::chrono::seconds(2)) {
            DestroyContext();
            if (!EnsureContext(w,h)) return Fail("history reset failed");
        }
        const auto family=instance.GetGraphicsQueueFamilyIndex();
        SharedImage& input=inputs[frame&1];
        auto cmd=scheduler.CommandBuffer();
        const std::array before{
            Barrier(input.image,input.initialized?vk::ImageLayout::eGeneral:vk::ImageLayout::eUndefined,
                    vk::ImageLayout::eTransferDstOptimal,{},vk::AccessFlagBits::eTransferWrite,
                    VK_QUEUE_FAMILY_EXTERNAL,family),
            Barrier(source,vk::ImageLayout::eGeneral,vk::ImageLayout::eTransferSrcOptimal,
                    vk::AccessFlagBits::eMemoryWrite,vk::AccessFlagBits::eTransferRead)};
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,vk::PipelineStageFlagBits::eTransfer,
                            {},{},{},before);
        Blit(cmd,source,input.image,w,h);
        const std::array after{
            Barrier(input.image,vk::ImageLayout::eTransferDstOptimal,vk::ImageLayout::eGeneral,
                    vk::AccessFlagBits::eTransferWrite,{},family,VK_QUEUE_FAMILY_EXTERNAL),
            Barrier(source,vk::ImageLayout::eTransferSrcOptimal,vk::ImageLayout::eGeneral,
                    vk::AccessFlagBits::eTransferRead,vk::AccessFlagBits::eMemoryRead)};
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eAllCommands,
                            {},{},{},after);
        SubmitInfo submit{};
        submit.AddWait(ready,tick);
        if (!SubmitAndWait(scheduler,submit)) return Fail("input transport timed out");
        input.initialized=true;
        const u32 count=frame<WarmupFrames?0:multiplier-1;
        BbLsfgPresent result{{-1,-1,-1},-1,0};
        char error[512]{};
        if (present(context,-1,count,&result,error,sizeof(error))!=0)
            return Fail(error[0]?error:"engine generation failed");
        for (int fd:result.out_ready_fd) if (fd>=0) close(fd);
        if (result.batch_complete_fd>=0) close(result.batch_complete_fd);
        if (wait(context,WaitNs)!=0) return Fail("engine generation timed out");
        ++frame;
        if (count) {
            cmd=scheduler.CommandBuffer();
            for (u32 i=0;i<count;++i) {
                const std::array acquire{
                    Barrier(outputs[i].image,vk::ImageLayout::eGeneral,vk::ImageLayout::eTransferSrcOptimal,
                            {},vk::AccessFlagBits::eTransferRead,VK_QUEUE_FAMILY_EXTERNAL,family),
                    Barrier(destination[i],vk::ImageLayout::eUndefined,vk::ImageLayout::eTransferDstOptimal,
                            {},vk::AccessFlagBits::eTransferWrite)};
                cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,vk::PipelineStageFlagBits::eTransfer,
                                    {},{},{},acquire);
                Blit(cmd,outputs[i].image,destination[i],w,h);
                const std::array release{
                    Barrier(outputs[i].image,vk::ImageLayout::eTransferSrcOptimal,vk::ImageLayout::eGeneral,
                            vk::AccessFlagBits::eTransferRead,{},family,VK_QUEUE_FAMILY_EXTERNAL),
                    Barrier(destination[i],vk::ImageLayout::eTransferDstOptimal,vk::ImageLayout::eGeneral,
                            vk::AccessFlagBits::eTransferWrite,vk::AccessFlagBits::eMemoryRead)};
                cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eAllCommands,
                                    {},{},{},release);
            }
            SubmitInfo copy{};
            if (!SubmitAndWait(scheduler,copy)) return Fail("output transport timed out");
        }
        if (stats_start==decltype(stats_start){}) stats_start=now;
        ++real_count;
        generated_count+=count;
        total_ms+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-now).count();
        const double seconds=std::chrono::duration<double>(now-stats_start).count();
        if (seconds>=5) {
            std::printf("LSFG: %.1f source/s, %.1f generated/s, %.2f ms transport+generation\n",
                        real_count/seconds,generated_count/seconds,total_ms/real_count);
            stats_start=now;
            real_count=generated_count=0;
            total_ms=0;
        }
        last=std::chrono::steady_clock::now();
        return int(count);
    }
};

LosslessFrameGenerator::LosslessFrameGenerator(const Instance& inst):impl(std::make_unique<Impl>(inst)) {}
LosslessFrameGenerator::~LosslessFrameGenerator()=default;
int LosslessFrameGenerator::Generate(Scheduler& scheduler,vk::Image source,vk::Semaphore ready,
                                    u64 tick,u32 width,u32 height,u32 multiplier,
                                    std::span<const vk::Image> outputs) {
    if (multiplier<2 || multiplier>4 || outputs.size()<multiplier-1) return -1;
    return impl->Generate(scheduler,source,ready,tick,width,height,multiplier,outputs);
}
bool LosslessFrameGenerator::RunStaticDiagnostic(const Instance& instance, Scheduler& scheduler,
                                                  unsigned options) {
    constexpr u32 width=960;
    const u32 height=(options&256)?544:540;
    const size_t bytes=width*height*4;
    // Bits 64/128/256 select engine/test modifiers (quality model, rgba8 transport,
    // 544-tall allocation); every other bit is a DXBC translator flag passed through to
    // BB_LSFG_DXBC_OPTIONS. Bit 512 downgrades the translated SPIR-V to the GLSL450
    // memory model (the Turnip TGSM availability/visibility workaround).
    const auto option_string=std::to_string(options & ~0x1C0u);
    auto& settings=BbSettings::Get();
    const bool old_performance=settings.lsfg_performance.load();
    const char* format_env=std::getenv("BB_LSFG_FORMAT");
    const std::string old_format=format_env?format_env:"";
    struct ResetSettings {
        bool performance;
        int provider;
        const char* problem;
        std::string format;
        ~ResetSettings() {
            BbSettings::Get().lsfg_performance=performance;
            BbSettings::Get().frame_gen=provider;
            BbSettings::Get().frame_gen_problem=problem;
            if(format.empty()) unsetenv("BB_LSFG_FORMAT");
            else setenv("BB_LSFG_FORMAT",format.c_str(),1);
        }
    } reset{old_performance,settings.frame_gen.load(),settings.frame_gen_problem.load(),old_format};
    settings.lsfg_performance=(options&64)?false:old_performance;
    if(options&128) setenv("BB_LSFG_FORMAT","rgba8",1);
    setenv("BB_LSFG_DXBC_OPTIONS",option_string.c_str(),1);
    std::printf("LSFG static diagnostic: DXBC options %u\n",options);
    const auto device=instance.GetDevice();
    const auto allocator=instance.GetAllocator();
    struct Staging {
        VmaAllocator allocator;
        VkBuffer buffer{};
        VmaAllocation allocation{};
        VmaAllocationInfo info{};
        ~Staging() { if(buffer) vmaDestroyBuffer(allocator,buffer,allocation); }
        bool Allocate(VkBufferUsageFlags usage,size_t size) {
            const VkBufferCreateInfo desc{.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .size=size,.usage=usage};
            const VmaAllocationCreateInfo memory{
                .flags=VMA_ALLOCATION_CREATE_MAPPED_BIT|VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
                .usage=VMA_MEMORY_USAGE_AUTO,.requiredFlags=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
            return vmaCreateBuffer(allocator,&desc,&memory,&buffer,&allocation,&info)==VK_SUCCESS;
        }
        u32* Pixels() const { return static_cast<u32*>(info.pMappedData); }
    } upload{allocator}, readback{allocator};
    if(!upload.Allocate(VK_BUFFER_USAGE_TRANSFER_SRC_BIT,bytes) ||
       !readback.Allocate(VK_BUFFER_USAGE_TRANSFER_DST_BIT,bytes)) return false;
    VideoCore::UniqueImage source(device,allocator), output(device,allocator);
    const vk::ImageCreateInfo desc{
        .imageType=vk::ImageType::e2D,.format=vk::Format::eR8G8B8A8Unorm,
        .extent={width,height,1},.mipLevels=1,.arrayLayers=1,.samples=vk::SampleCountFlagBits::e1,
        .tiling=vk::ImageTiling::eOptimal,
        .usage=vk::ImageUsageFlagBits::eTransferSrc|vk::ImageUsageFlagBits::eTransferDst};
    source.Create(desc);
    output.Create(desc);
    for(u32 y=0;y<height;++y) for(u32 x=0;x<width;++x) {
        const bool square=x>120 && x<280 && y>150 && y<330;
        upload.Pixels()[y*width+x]=square?0xffeeeeee:
            (x/32+y/32)%2==0?0xff203858:0xffa07020;
    }
    const vk::BufferImageCopy region{.imageSubresource=ColorLayers,.imageExtent={width,height,1}};
    auto cmd=scheduler.CommandBuffer();
    auto transition=Barrier(source,vk::ImageLayout::eUndefined,vk::ImageLayout::eTransferDstOptimal,
                            {},vk::AccessFlagBits::eTransferWrite);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,vk::PipelineStageFlagBits::eTransfer,
                        {},{},{},transition);
    cmd.copyBufferToImage(upload.buffer,source,vk::ImageLayout::eTransferDstOptimal,region);
    transition=Barrier(source,vk::ImageLayout::eTransferDstOptimal,vk::ImageLayout::eGeneral,
                       vk::AccessFlagBits::eTransferWrite,vk::AccessFlagBits::eMemoryRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eAllCommands,
                        {},{},{},transition);
    const u64 tick=scheduler.CurrentTick();
    scheduler.Flush();
    LosslessFrameGenerator generator(instance);
    const std::array<vk::Image,1> targets{vk::Image(output)};
    unsigned generated=0,bad=0;
    double sum=0,worst=0;
    for(unsigned frame=0;frame<36;++frame) {
        const int count=generator.Generate(scheduler,source,scheduler.GetWorkSemaphore()->Handle(),
                                           tick,width,height,2,targets);
        if(count<0) break;
        if(!count) continue;
        ++generated;
        cmd=scheduler.CommandBuffer();
        transition=Barrier(output,vk::ImageLayout::eGeneral,vk::ImageLayout::eTransferSrcOptimal,
                           vk::AccessFlagBits::eMemoryWrite,vk::AccessFlagBits::eTransferRead);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,vk::PipelineStageFlagBits::eTransfer,
                            {},{},{},transition);
        cmd.copyImageToBuffer(output,vk::ImageLayout::eTransferSrcOptimal,readback.buffer,region);
        const vk::MemoryBarrier host{.srcAccessMask=vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask=vk::AccessFlagBits::eHostRead};
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eHost,
                            {},host,{},{});
        scheduler.Finish();
        u64 error=0, changed=0;
        for(size_t i=0;i<width*height;++i) {
            const u32 a=upload.Pixels()[i],b=readback.Pixels()[i];
            unsigned pixel_error=0;
            for(unsigned channel=0;channel<3;++channel)
                pixel_error+=std::abs(int((a>>(8*channel))&255)-int((b>>(8*channel))&255));
            error+=pixel_error;
            changed+=pixel_error>12;
        }
        const double mae=double(error)/(width*height*3);
        sum+=mae;
        worst=std::max(worst,mae);
        bad+=mae>1.0;
        std::printf("LSFG static options=%u frame=%u MAE=%.3f changed=%llu\n",
                    options,frame,mae,static_cast<unsigned long long>(changed));
    }
    scheduler.Finish();
    std::printf("LSFG static result options=%u generated=%u bad=%u mean=%.3f max=%.3f\n",
                options,generated,bad,generated?sum/generated:0,worst);
    std::fflush(stdout);
    return generated==32 && bad==0;
}

void LosslessFrameGenerator::ResetHistory() {
    if (!impl->failed) impl->DestroyContext();
}
}
#endif
