// SPDX-License-Identifier: GPL-3.0-or-later

#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "video_core/vulkan_common/driver_allocator.h"

using Vulkan::vk::PipelineBuildMemory;

TEST_CASE("A failed allocation lasts until its pipeline build ends",
          "[video_core][vulkan_driver_allocator]") {
    {
        const PipelineBuildMemory build;
        REQUIRE_FALSE(PipelineBuildMemory::Exhausted());
        PipelineBuildMemory::MarkExhausted();
        REQUIRE(PipelineBuildMemory::Exhausted());
        {
            const PipelineBuildMemory nested;
            REQUIRE_FALSE(PipelineBuildMemory::Exhausted());
        }
        REQUIRE(PipelineBuildMemory::Exhausted());
    }
    REQUIRE_FALSE(PipelineBuildMemory::Exhausted());
    const PipelineBuildMemory next;
    REQUIRE_FALSE(PipelineBuildMemory::Exhausted());
}

TEST_CASE("A failed allocation outside a pipeline build is not kept",
          "[video_core][vulkan_driver_allocator]") {
    PipelineBuildMemory::MarkExhausted();
    REQUIRE_FALSE(PipelineBuildMemory::Exhausted());
}

TEST_CASE("A failed allocation does not reach another thread's pipeline build",
          "[video_core][vulkan_driver_allocator]") {
    const PipelineBuildMemory build;
    PipelineBuildMemory::MarkExhausted();
    bool other = true;
    std::thread{[&other] {
        const PipelineBuildMemory other_build;
        other = PipelineBuildMemory::Exhausted();
    }}.join();
    REQUIRE_FALSE(other);
}
