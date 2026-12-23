// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the production scheduler's pipeline tracking and compare real Vulkan outputs.
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include "bb_profile.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image.h"
#include "video_core/host_shaders/fs_tri_vert.h"
#include "pipeline_bind_test_comp.h"
#include "pipeline_bind_test_frag.h"
#include <vk_mem_alloc.h>

namespace {
using Vulkan::Scheduler;
using Point = vk::PipelineBindPoint;
using Dispatch = vk::detail::DispatchLoaderDynamic;

struct MappedBuffer {
    VmaAllocator allocator;
    VkBuffer handle{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    MappedBuffer(VmaAllocator allocator_, size_t bytes, VkBufferUsageFlags usage)
        : allocator{allocator_} {
        const VkBufferCreateInfo buffer{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = usage,
        };
        const VmaAllocationCreateInfo memory{
            .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO, .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        };
        assert(vmaCreateBuffer(allocator, &buffer, &memory, &handle, &allocation, &info) == VK_SUCCESS);
        std::memset(info.pMappedData, 0, bytes);
    }
    ~MappedBuffer() { vmaDestroyBuffer(allocator, handle, allocation); }
    MappedBuffer(const MappedBuffer&) = delete;
    MappedBuffer& operator=(const MappedBuffer&) = delete;
    const u32* Values() const { return static_cast<const u32*>(info.pMappedData); }
};

void TestTracking() {
    Vulkan::PipelineBindState state;
    const vk::Pipeline a{reinterpret_cast<VkPipeline>(uintptr_t{1})};
    const vk::Pipeline b{reinterpret_cast<VkPipeline>(uintptr_t{2})};
    assert(!state.Observe(Point::eGraphics, a));
    assert(state.Observe(Point::eGraphics, a));
    assert(!state.Observe(Point::eCompute, a));
    assert(state.Observe(Point::eGraphics, a)); // independent bind points
    assert(!state.Observe(Point::eCompute, b));
    state.Invalidate(Point::eGraphics); // host graphics pass or render scope change
    assert(state.Observe(Point::eCompute, b));
    assert(!state.Observe(Point::eGraphics, a));
    state.Reset(); // new or externally accessed command buffer
    assert(!state.Observe(Point::eCompute, b));
    assert(!state.Observe(Point::eGraphics, a));
}

void TestCompute(const Vulkan::Instance& instance, Scheduler& scheduler, const Dispatch& d) {
    const auto device = instance.GetDevice();
    MappedBuffer a(instance.GetAllocator(), 8 * sizeof(u32), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    MappedBuffer b(instance.GetAllocator(), 8 * sizeof(u32), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    const vk::DescriptorSetLayoutBinding binding{
        .binding = 0, .descriptorType = vk::DescriptorType::eStorageBuffer,
        .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute,
    };
    auto descriptors = device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = 1, .pBindings = &binding}, nullptr, d).value;
    const vk::PushConstantRange range{vk::ShaderStageFlagBits::eCompute, 0, 2 * sizeof(u32)};
    auto layout = device.createPipelineLayoutUnique({.setLayoutCount = 1, .pSetLayouts = &*descriptors,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &range}, nullptr, d).value;
    auto module = device.createShaderModuleUnique({.codeSize = sizeof(PIPELINE_BIND_TEST_COMP),
        .pCode = PIPELINE_BIND_TEST_COMP}, nullptr, d).value;
    const vk::SpecializationMapEntry entry{.constantID = 0, .offset = 0, .size = sizeof(u32)};
    const auto make_pipeline = [&](u32 multiplier) {
        const vk::SpecializationInfo spec{.mapEntryCount = 1, .pMapEntries = &entry,
            .dataSize = sizeof(multiplier), .pData = &multiplier};
        auto [result, pipeline] = device.createComputePipelineUnique({}, {
            .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = *module,
                      .pName = "main", .pSpecializationInfo = &spec}, .layout = *layout}, nullptr, d);
        assert(result == vk::Result::eSuccess);
        return std::move(pipeline);
    };
    const auto one = make_pipeline(1);
    const auto three = make_pipeline(3);
    const auto dispatch = [&](vk::Pipeline pipeline, const MappedBuffer& target, u32 index,
                              u32 value, bool host = false, bool force = false) {
        scheduler.Record([&, pipeline, buffer = target.handle, index, value, host, force](vk::CommandBuffer cmd) {
            const vk::DescriptorBufferInfo info{buffer, 0, 8 * sizeof(u32)};
            const vk::WriteDescriptorSet write{.dstBinding = 0, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &info};
            const std::array<u32, 2> params{index, value};
            cmd.pushDescriptorSetKHR(Point::eCompute, *layout, 0, write, d);
            cmd.pushConstants(*layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(params), params.data(), d);
            if (host) {
                scheduler.BindHostPipeline(cmd, Point::eCompute, pipeline);
            } else {
                scheduler.BindGuestPipeline(cmd, Point::eCompute, pipeline, force);
            }
            cmd.dispatch(1, 1, 1, d);
        });
    };
    dispatch(*one, a, 0, 10);
    dispatch(*one, a, 1, 11); // same pipeline, different push constants
    dispatch(*one, b, 0, 12); // same pipeline, different descriptor
    dispatch(*three, a, 2, 13, true); // host bind invalidates guest state
    dispatch(*one, a, 3, 14);
    dispatch(*three, a, 4, 15);
    dispatch(*three, b, 1, 16);
    dispatch(*three, b, 2, 17, false, true);
    scheduler.Flush(); // deferred submission starts another command buffer mid-stream
    dispatch(*three, b, 3, 18);
    scheduler.CommandBuffer().bindPipeline(Point::eCompute, *one, d); // untracked raw bind
    scheduler.KickRecording(true);
    dispatch(*three, b, 4, 19);
    // A long stream of otherwise identical bind requests exercises tracking across recording
    // chunks and recorder wakeups. No extra dispatches are needed for a state-only command.
    for (u32 i = 0; i < 35'000; ++i) {
        scheduler.Record([&](vk::CommandBuffer cmd) {
            scheduler.BindGuestPipeline(cmd, Point::eCompute, *three);
        });
        if ((i + 1) % 256 == 0) {
            scheduler.KickRecording(true);
        }
    }
    scheduler.Record([&](vk::CommandBuffer cmd) {
        const vk::MemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite, .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier}, d);
    });
    scheduler.Finish();
    const std::array<u32, 8> expected_a{10, 11, 39, 14, 45, 0, 0, 0};
    const std::array<u32, 8> expected_b{12, 48, 51, 54, 57, 0, 0, 0};
    assert(std::equal(expected_a.begin(), expected_a.end(), a.Values()));
    assert(std::equal(expected_b.begin(), expected_b.end(), b.Values()));
    std::puts("Compute: descriptors, pushes, host bind, forced bind, deferred submit and raw bind passed");
}

void TestGraphics(const Vulkan::Instance& instance, Scheduler& scheduler, const Dispatch& d) {
    constexpr u32 width = 16;
    constexpr vk::Format format = vk::Format::eR8G8B8A8Unorm;
    const auto device = instance.GetDevice();
    VideoCore::UniqueImage image(device, instance.GetAllocator());
    image.Create({.imageType = vk::ImageType::e2D, .format = format, .extent = {width, 1, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc});
    const auto image_handle = vk::Image(image);
    auto view = device.createImageViewUnique({.image = image_handle, .viewType = vk::ImageViewType::e2D,
        .format = format, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}, nullptr, d).value;
    MappedBuffer result(instance.GetAllocator(), width * sizeof(u32), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const vk::PushConstantRange range{vk::ShaderStageFlagBits::eFragment, 0, 4 * sizeof(float)};
    auto layout = device.createPipelineLayoutUnique({.pushConstantRangeCount = 1,
        .pPushConstantRanges = &range}, nullptr, d).value;
    auto vert = device.createShaderModuleUnique({.codeSize = sizeof(FS_TRI_VERT), .pCode = FS_TRI_VERT}, nullptr, d).value;
    auto frag = device.createShaderModuleUnique({.codeSize = sizeof(PIPELINE_BIND_TEST_FRAG),
        .pCode = PIPELINE_BIND_TEST_FRAG}, nullptr, d).value;
    const vk::SpecializationMapEntry entry{.constantID = 0, .offset = 0, .size = sizeof(u32)};
    const auto make_pipeline = [&](u32 swap) {
        const vk::SpecializationInfo spec{.mapEntryCount = 1, .pMapEntries = &entry,
            .dataSize = sizeof(swap), .pData = &swap};
        const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
            {.stage = vk::ShaderStageFlagBits::eVertex, .module = *vert, .pName = "main"},
            {.stage = vk::ShaderStageFlagBits::eFragment, .module = *frag, .pName = "main", .pSpecializationInfo = &spec},
        }};
        const vk::PipelineRenderingCreateInfo rendering{.colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
        const vk::PipelineVertexInputStateCreateInfo input{};
        const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
        const vk::PipelineViewportStateCreateInfo viewport{};
        const vk::PipelineRasterizationStateCreateInfo raster{.polygonMode = vk::PolygonMode::eFill,
            .cullMode = vk::CullModeFlagBits::eNone, .lineWidth = 1.0f};
        const vk::PipelineMultisampleStateCreateInfo samples{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const vk::PipelineColorBlendAttachmentState attachment{.colorWriteMask =
            vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA};
        const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1, .pAttachments = &attachment};
        const std::array dynamic{vk::DynamicState::eViewportWithCount, vk::DynamicState::eScissorWithCount};
        const vk::PipelineDynamicStateCreateInfo dynamic_state{.dynamicStateCount = u32(dynamic.size()),
            .pDynamicStates = dynamic.data()};
        auto [status, pipeline] = device.createGraphicsPipelineUnique({}, {.pNext = &rendering,
            .stageCount = u32(stages.size()), .pStages = stages.data(), .pVertexInputState = &input,
            .pInputAssemblyState = &assembly, .pViewportState = &viewport, .pRasterizationState = &raster,
            .pMultisampleState = &samples, .pColorBlendState = &blend, .pDynamicState = &dynamic_state,
            .layout = *layout}, nullptr, d);
        assert(status == vk::Result::eSuccess);
        return std::move(pipeline);
    };
    const auto normal = make_pipeline(0);
    const auto swapped = make_pipeline(1);
    const auto transition = [&](vk::ImageLayout old_layout, vk::ImageLayout new_layout,
                                vk::PipelineStageFlags2 src, vk::AccessFlags2 src_access,
                                vk::PipelineStageFlags2 dst, vk::AccessFlags2 dst_access) {
        scheduler.Record([&, old_layout, new_layout, src, src_access, dst, dst_access](vk::CommandBuffer cmd) {
            const vk::ImageMemoryBarrier2 barrier{.srcStageMask = src, .srcAccessMask = src_access,
                .dstStageMask = dst, .dstAccessMask = dst_access, .oldLayout = old_layout,
                .newLayout = new_layout, .image = image_handle,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier}, d);
        });
    };
    const auto color_stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
    const auto color_write = vk::AccessFlagBits2::eColorAttachmentWrite;
    const auto color_rw = color_write | vk::AccessFlagBits2::eColorAttachmentRead;
    const auto color_layout = vk::ImageLayout::eColorAttachmentOptimal;
    transition(vk::ImageLayout::eUndefined, color_layout, vk::PipelineStageFlagBits2::eNone,
               vk::AccessFlagBits2::eNone, color_stage, color_write);
    Vulkan::RenderState state{};
    state.width = width;
    state.height = 1;
    state.num_layers = 1;
    state.num_color_attachments = 1;
    state.color_attachments[0] = {.image_view = *view, .image_layout = color_layout, .is_clear = 1};
    scheduler.BeginRendering(state);
    using Color = std::array<float, 4>;
    constexpr Color red{1, 0, 0, 1}, green{0, 1, 0, 1}, blue{0, 0, 1, 1};
    const auto draw = [&](vk::Pipeline pipeline, u32 x, Color color, bool host = false, bool force = false) {
        scheduler.Record([&, pipeline, x, color, host, force](vk::CommandBuffer cmd) {
            cmd.setViewportWithCount(vk::Viewport{0, 0, float(width), 1, 0, 1}, d);
            cmd.setScissorWithCount(vk::Rect2D{{s32(x), 0}, {1, 1}}, d);
            cmd.pushConstants(*layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(color), color.data(), d);
            if (host) {
                scheduler.BindHostPipeline(cmd, Point::eGraphics, pipeline);
            } else {
                scheduler.BindGuestPipeline(cmd, Point::eGraphics, pipeline, force);
            }
            cmd.draw(3, 1, 0, 0, d);
        });
    };
    draw(*normal, 0, red);
    draw(*normal, 1, green);
    draw(*normal, 2, blue);
    draw(*swapped, 3, red, true);
    draw(*normal, 4, red);
    draw(*swapped, 5, red);
    draw(*swapped, 6, green);
    draw(*swapped, 7, blue, false, true);
    scheduler.EndRendering();
    transition(color_layout, color_layout, color_stage, color_write, color_stage, color_rw);
    state.color_attachments[0].is_clear = 0;
    scheduler.BeginRendering(state);
    draw(*swapped, 8, red);
    draw(*swapped, 9, blue);
    scheduler.Flush();
    transition(color_layout, color_layout, color_stage, color_write, color_stage, color_rw);
    scheduler.BeginRendering(state);
    draw(*swapped, 10, green);
    draw(*swapped, 11, red);
    scheduler.CommandBuffer().bindPipeline(Point::eGraphics, *normal, d);
    scheduler.KickRecording(true);
    draw(*swapped, 12, red);
    draw(*swapped, 13, green);
    draw(*normal, 14, red);
    draw(*normal, 15, blue);
    scheduler.EndRendering();
    transition(color_layout, vk::ImageLayout::eTransferSrcOptimal, color_stage, color_write,
               vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    scheduler.Record([&](vk::CommandBuffer cmd) {
        const vk::BufferImageCopy copy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageExtent = {width, 1, 1}};
        cmd.copyImageToBuffer(image_handle, vk::ImageLayout::eTransferSrcOptimal, result.handle, copy, d);
        const vk::MemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite, .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier}, d);
    });
    scheduler.Finish();
    constexpr u32 r = 0xff0000ff, g = 0xff00ff00, b = 0xffff0000;
    const std::array<u32, width> expected{r, g, b, b, r, b, g, r, b, r, g, b, b, g, r, b};
    for (u32 i = 0; i < width; ++i) {
        if (result.Values()[i] != expected[i]) {
            std::fprintf(stderr, "Pixel %u: %08x expected %08x\n", i, result.Values()[i], expected[i]);
            std::abort();
        }
    }
    std::puts("Graphics: all 16 pixels passed (dynamic scissor, pushes, host pass, render restart, submissions and raw bind)");
}
} // namespace

int main() {
    TestTracking();
    Vulkan::Instance instance(0, false);
    static vk::detail::DynamicLoader loader;
    Dispatch dispatch;
    dispatch.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
    dispatch.init(instance.GetInstance());
    dispatch.init(instance.GetDevice());
    bbp_start();
    {
        Scheduler scheduler(instance, true);
        TestCompute(instance, scheduler, dispatch);
        TestGraphics(instance, scheduler, dispatch);
    }
    // The detailed profiler records the actual emitted/skipped counts once per second.
    std::this_thread::sleep_for(std::chrono::milliseconds(1250));
    bbp_stop();
    std::puts("Pipeline binding tests passed");
}
