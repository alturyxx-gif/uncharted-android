// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

// State of one actively recorded command buffer. The scheduler invalidates it on a new
// command buffer, raw command-buffer access, host binds and relevant graphics state changes.
class PipelineBindState {
public:
    // Returns whether the handle was already bound at this bind point.
    [[nodiscard]] bool Observe(vk::PipelineBindPoint point, vk::Pipeline pipeline) {
        auto& bound = point == vk::PipelineBindPoint::eGraphics ? graphics : compute;
        const bool same = bound && bound == pipeline;
        bound = pipeline;
        return same;
    }

    void Invalidate(vk::PipelineBindPoint point) {
        (point == vk::PipelineBindPoint::eGraphics ? graphics : compute) = nullptr;
    }

    void Reset() {
        graphics = nullptr;
        compute = nullptr;
    }

private:
    vk::Pipeline graphics{};
    vk::Pipeline compute{};
};

} // namespace Vulkan
