// SPDX-License-Identifier: GPL-2.0-or-later
// Android device test of the production LSFG adapter with synthetic moving images.
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "bbport_settings.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_lsfg.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image.h"
#include <vk_mem_alloc.h>

namespace {
constexpr u32 Width=960, Height=540;
constexpr size_t Bytes=Width*Height*4;
constexpr vk::ImageSubresourceRange Range{vk::ImageAspectFlagBits::eColor,0,1,0,1};
constexpr vk::BufferImageCopy Region{.imageSubresource={vk::ImageAspectFlagBits::eColor,0,0,1},
                                      .imageExtent={Width,Height,1}};

struct Staging {
    VmaAllocator allocator;
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    Staging(VmaAllocator a, VkBufferUsageFlags usage):allocator(a) {
        const VkBufferCreateInfo create{.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=Bytes,.usage=usage};
        const VmaAllocationCreateInfo memory{
            .flags=VMA_ALLOCATION_CREATE_MAPPED_BIT|VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
            .usage=VMA_MEMORY_USAGE_AUTO,.requiredFlags=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
        assert(vmaCreateBuffer(a,&create,&memory,&buffer,&allocation,&info)==VK_SUCCESS);
    }
    ~Staging() { vmaDestroyBuffer(allocator,buffer,allocation); }
    u32* Pixels() { return static_cast<u32*>(info.pMappedData); }
};

void Transition(vk::CommandBuffer command,vk::Image image,vk::ImageLayout from,vk::ImageLayout to,
                vk::AccessFlags src,vk::AccessFlags dst) {
    const vk::ImageMemoryBarrier barrier{.srcAccessMask=src,.dstAccessMask=dst,.oldLayout=from,
        .newLayout=to,.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.image=image,.subresourceRange=Range};
    command.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                            vk::PipelineStageFlagBits::eAllCommands,{},{},{},barrier);
}
}

int main(int argc,char** argv) {
    if (argc<2 || argc>3) {
        std::fprintf(stderr,"usage: lsfg-transport-test /path/to/Lossless.dll [static|moving]\n");
        return 2;
    }
    setenv("BB_LSFG_DLL",argv[1],1);
    const bool stationary=argc==3 && std::strcmp(argv[2],"static")==0;
    if (const char* flow=std::getenv("BB_LSFG_FLOW_SCALE"))
        BbSettings::Get().lsfg_flow_scale = std::strtof(flow,nullptr);
    if (const char* model=std::getenv("BB_LSFG_PERFORMANCE"))
        BbSettings::Get().lsfg_performance = std::atoi(model)!=0;
    const char* dump_dir=std::getenv("BB_LSFG_TEST_DUMP");
    Vulkan::Instance instance(0,false);
    Vulkan::Scheduler scheduler(instance,false);
    Vulkan::LosslessFrameGenerator generator(instance);
    VideoCore::UniqueImage source(instance.GetDevice(),instance.GetAllocator());
    VideoCore::UniqueImage output(instance.GetDevice(),instance.GetAllocator());
    const vk::ImageCreateInfo image{.imageType=vk::ImageType::e2D,.format=vk::Format::eR8G8B8A8Unorm,
        .extent={Width,Height,1},.mipLevels=1,.arrayLayers=1,
        .samples=vk::SampleCountFlagBits::e1,.tiling=vk::ImageTiling::eOptimal,
        .usage=vk::ImageUsageFlagBits::eTransferSrc|vk::ImageUsageFlagBits::eTransferDst};
    source.Create(image);
    output.Create(image);
    Staging upload(instance.GetAllocator(),VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    Staging readback(instance.GetAllocator(),VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    std::vector<u32> previous(Width*Height);
    bool distinct=false;
    u32 generated=0;
    unsigned bad_frames=0;
    for (u32 frame=0;frame<32;++frame) {
        for (u32 y=0;y<Height;++y) for (u32 x=0;x<Width;++x) {
            const u32 shift=stationary ? 0 : frame*8;
            const bool square=x>=100+shift && x<220+shift && y>=120 && y<300;
            const bool grid=(x/32+y/32)%2==0;
            upload.Pixels()[y*Width+x]=square?0xffeeeeee:
                grid?0xff203858:0xffa07020;
        }
        auto command=scheduler.CommandBuffer();
        Transition(command,source,frame?vk::ImageLayout::eGeneral:vk::ImageLayout::eUndefined,
                   vk::ImageLayout::eTransferDstOptimal,{},vk::AccessFlagBits::eTransferWrite);
        command.copyBufferToImage(upload.buffer,source,vk::ImageLayout::eTransferDstOptimal,Region);
        Transition(command,source,vk::ImageLayout::eTransferDstOptimal,vk::ImageLayout::eGeneral,
                   vk::AccessFlagBits::eTransferWrite,vk::AccessFlagBits::eMemoryRead);
        const u64 tick=scheduler.CurrentTick();
        scheduler.Flush();
        const std::array<vk::Image,1> outputs{vk::Image(output)};
        const int count=generator.Generate(scheduler,source,scheduler.GetWorkSemaphore()->Handle(),
                                          tick,Width,Height,2,outputs);
        if (count<0) return 1;
        if (count) {
            ++generated;
            command=scheduler.CommandBuffer();
            Transition(command,output,vk::ImageLayout::eGeneral,vk::ImageLayout::eTransferSrcOptimal,
                       vk::AccessFlagBits::eMemoryWrite,vk::AccessFlagBits::eTransferRead);
            command.copyImageToBuffer(output,vk::ImageLayout::eTransferSrcOptimal,readback.buffer,Region);
            const vk::MemoryBarrier host{.srcAccessMask=vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask=vk::AccessFlagBits::eHostRead};
            command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eHost,
                                    {},host,{},{});
            scheduler.Finish();
            const auto* pixels=readback.Pixels();
            const auto same_current=std::equal(pixels,pixels+Width*Height,upload.Pixels());
            const auto same_previous=std::equal(pixels,pixels+Width*Height,previous.data());
            const bool any_rgb=std::any_of(pixels,pixels+Width*Height,[](u32 p){return (p&0xffffff)!=0;});
            assert(any_rgb);
            distinct |= !same_current && !same_previous;
            u64 error=0, changed=0;
            for (size_t i=0;i<Width*Height;++i) {
                const u32 original=upload.Pixels()[i];
                unsigned pixel_error=0;
                for(unsigned channel=0;channel<3;++channel) {
                    const int a=(pixels[i]>>(8*channel))&255;
                    const int b=(original>>(8*channel))&255;
                    pixel_error+=std::abs(a-b);
                }
                error+=pixel_error;
                changed+=pixel_error>12;
            }
            const double mae=double(error)/(Width*Height*3);
            std::printf("Frame %u: current=%d, previous=%d, RGB MAE=%.3f, changed=%llu\n",
                        frame,same_current,same_previous,mae,static_cast<unsigned long long>(changed));
            if(stationary && mae>1.0) ++bad_frames;
            if(dump_dir && (frame==4 || frame==5 || frame==6 || frame==7 || frame==8 || frame==9)) {
                const auto write_ppm=[&](const char* kind,const u32* data) {
                    char path[512];
                    std::snprintf(path,sizeof(path),"%s/%s-%u.ppm",dump_dir,kind,frame);
                    if(FILE* f=std::fopen(path,"wb")) {
                        std::fprintf(f,"P6\n%u %u\n255\n",Width,Height);
                        for(size_t i=0;i<Width*Height;++i) {
                            const unsigned char rgb[]{static_cast<unsigned char>(data[i]),
                                static_cast<unsigned char>(data[i]>>8),static_cast<unsigned char>(data[i]>>16)};
                            std::fwrite(rgb,1,3,f);
                        }
                        std::fclose(f);
                    }
                };
                write_ppm("input",upload.Pixels());
                write_ppm("generated",pixels);
            }
        }
        std::copy_n(upload.Pixels(),Width*Height,previous.data());
    }
    assert(generated>0 && (stationary || distinct));
    scheduler.Finish();
    generator.ResetHistory();
    std::printf("LSFG transport: %u generated frames, %u stationary-image errors\n",generated,bad_frames);
    return bad_frames ? 1 : 0;
}
