// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#ifdef __ANDROID__
#include <memory>
#include "common/types.h"
#include <span>
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
class Scheduler;

// Native Bloodframe adapter. All calls are on the presenter thread.
// The initial version waits for the shared-image transfers and engine batch;
// this makes image ownership explicit before introducing pipelined sync-fds.
class LosslessFrameGenerator {
public:
    explicit LosslessFrameGenerator(const Instance& instance);
    ~LosslessFrameGenerator();
    int Generate(Scheduler& scheduler, vk::Image source, vk::Semaphore ready,
                 u64 tick, u32 width, u32 height, u32 multiplier,
                 std::span<const vk::Image> outputs);
    void ResetHistory();
    // Executes a controlled static-input diagnostic on the already initialized game device.
    static bool RunStaticDiagnostic(const Instance& instance, Scheduler& scheduler, unsigned options);
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
#endif
