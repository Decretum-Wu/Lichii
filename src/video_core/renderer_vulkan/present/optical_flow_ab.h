// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdlib>
#include <optional>
#include <string_view>

#include "common/logging.h"
#include "video_core/renderer_vulkan/present/optical_flow_frame_gen.h"
#include "video_core/renderer_vulkan/present/optical_flow_frame_gen_753.h"

namespace Vulkan {

/// Test builds only, never for nx2: the changed optical flow estimator, or build 753's with
/// EDEN_NX2_FRAME_GEN_753=1.
class OpticalFlowAb {
public:
    explicit OpticalFlowAb(const Device& device, MemoryAllocator& memory_allocator,
                           VkExtent2D extent, VkFormat format) {
        const char* const value = std::getenv("EDEN_NX2_FRAME_GEN_753");
        if (value && std::string_view{value} == "1") {
            m_old.emplace(device, memory_allocator, extent, format);
        } else {
            m_new.emplace(device, memory_allocator, extent, format);
        }
        LOG_INFO(Render_Vulkan, "Frame generation test: optical flow from {}",
                 m_old ? "build 753 (EDEN_NX2_FRAME_GEN_753=1)" : "lichii#2709");
    }

    void Process(const Device& device, Scheduler& scheduler, VkImage current_frame,
                 VkImageView current_view, u64 frame_count) {
        if (m_old) {
            m_old->Process(device, scheduler, current_frame, current_view, frame_count);
        } else {
            m_new->Process(device, scheduler, current_frame, current_view, frame_count);
        }
    }

    void Generate(const Device& device, Scheduler& scheduler, VkImage destination,
                  VkImageView destination_storage_view, float blend_factor, float flow_scale) {
        if (m_old) {
            m_old->Generate(device, scheduler, destination, destination_storage_view, blend_factor,
                            flow_scale);
        } else {
            m_new->Generate(device, scheduler, destination, destination_storage_view, blend_factor,
                            flow_scale);
        }
    }

private:
    std::optional<OpticalFlowFrameGen> m_new;
    std::optional<Build753::OpticalFlowFrameGen> m_old;
};

} // namespace Vulkan
