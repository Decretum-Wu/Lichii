// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "video_core/shader_cache_v2/finished_shaders.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCommon {
class ShaderJobScheduler;
}

namespace Vulkan {

class Scheduler;

/// Starts pipelines whose shaders an update changed with the SPIR-V the build before finished, and
/// compiles the new SPIR-V while the game runs. A pipeline object stays what it is: only the
/// VkPipeline its draws bind is replaced.
class PipelineUpdates {
public:
    /// `saves_driver_cache`: the driver's results last only once SerializeVulkanPipelineCache wrote
    /// them
    PipelineUpdates(VideoCommon::ShaderJobScheduler& jobs, std::filesystem::path file,
                    const VideoCommon::ShaderCacheV2::DeviceIdentity& identity, u64 settings,
                    bool saves_driver_cache);

    [[nodiscard]] VideoCommon::ShaderCacheV2::FinishedShaders& Shaders() noexcept {
        return shaders;
    }

    [[nodiscard]] VideoCommon::ShaderJobScheduler& Jobs() const noexcept {
        return jobs;
    }

    /// The driver finished the new SPIR-V, and draws bind its pipeline from now on. `older` goes
    /// once the GPU is done with it. From any thread.
    void Replaced(const VideoCommon::ShaderCacheV2::FinishedKey& key,
                  std::span<const VideoCommon::ShaderCacheV2::FinishedStage> stages,
                  vk::Pipeline older);

    /// Destroys the replaced pipelines the GPU is done with, on the GPU thread.
    /// @return How many were replaced since the last call.
    size_t TickFrame(Scheduler& scheduler);

private:
    VideoCommon::ShaderJobScheduler& jobs;
    VideoCommon::ShaderCacheV2::FinishedShaders shaders;
    const bool saves_driver_cache;
    std::mutex mutex;
    std::vector<vk::Pipeline> replaced; ///< Since the last TickFrame
    std::deque<std::pair<u64, std::vector<vk::Pipeline>>> retired; ///< By tick
    bool reported{};
};

} // namespace Vulkan
