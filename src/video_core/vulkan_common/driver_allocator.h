// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vulkan/vulkan_core.h>

namespace Vulkan::vk {

/// Host memory callbacks to create the Vulkan instance with, or null for the driver's own
/// allocator. Set on Windows with an AMD GPU: when one allocation of a pipeline build fails and a
/// later one succeeds, AMD's compiler goes on without its result and reads through a bad pointer
/// (amdvlk64.dll 2.0.279 on Polaris). See PipelineBuildMemory.
[[nodiscard]] const VkAllocationCallbacks* DriverAllocator();

/// Held around a driver pipeline build. Once an allocation of DriverAllocator's fails on this
/// thread, the rest of the build's fail too, and the driver returns VK_ERROR_OUT_OF_HOST_MEMORY.
class PipelineBuildMemory {
public:
    PipelineBuildMemory() noexcept;
    ~PipelineBuildMemory();

    PipelineBuildMemory(const PipelineBuildMemory&) = delete;
    PipelineBuildMemory& operator=(const PipelineBuildMemory&) = delete;

    /// Whether an allocation of the build this thread is in has failed.
    [[nodiscard]] static bool Exhausted() noexcept;

    /// Records a failed allocation. Does nothing outside a pipeline build.
    static void MarkExhausted() noexcept;

private:
    bool outer_building;
    bool outer_exhausted;
};

} // namespace Vulkan::vk
