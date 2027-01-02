// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/logging.h"
#include "video_core/renderer_vulkan/pipeline_updates.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

PipelineUpdates::PipelineUpdates(VideoCommon::ShaderJobScheduler& jobs_, std::filesystem::path file,
                                 const VideoCommon::ShaderCacheV2::DeviceIdentity& identity,
                                 u64 settings, bool saves_driver_cache_)
    : jobs{jobs_}, shaders{std::move(file), identity, settings},
      saves_driver_cache{saves_driver_cache_} {}

void PipelineUpdates::Replaced(const VideoCommon::ShaderCacheV2::FinishedKey& key,
                               std::span<const VideoCommon::ShaderCacheV2::FinishedStage> stages,
                               vk::Pipeline older) {
    {
        std::scoped_lock lock{mutex};
        replaced.push_back(std::move(older));
    }
    shaders.StoreReplacement(key, stages, saves_driver_cache);
}

size_t PipelineUpdates::TickFrame(Scheduler& scheduler) {
    while (!retired.empty() && scheduler.IsFree(retired.front().first)) {
        retired.pop_front();
    }
    std::vector<vk::Pipeline> taken;
    {
        std::scoped_lock lock{mutex};
        taken.swap(replaced);
    }
    const size_t count = taken.size();
    if (count == 0) {
        return 0;
    }
    retired.emplace_back(scheduler.CurrentTick(), std::move(taken));
    if (const auto counts = shaders.GetCounts(); counts.Left() == 0 && !reported) {
        reported = true;
        LOG_INFO(Render_Vulkan,
                 "All {} pipelines that started with an earlier build's shaders have this build's "
                 "now ({} refused by the driver)",
                 counts.replaced, counts.refused);
    }
    return count;
}

} // namespace Vulkan
