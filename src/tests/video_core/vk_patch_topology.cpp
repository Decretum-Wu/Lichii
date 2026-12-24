// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/vulkan_test_device.h"

using Topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
using Vulkan::MaxwellToVK::DynamicTopology;
using Vulkan::MaxwellToVK::PipelineTopology;
using Vulkan::MaxwellToVK::PrimitiveTopology;

// Luigi's Mansion 3 draws patches with only a vertex shader on its 10th floor (#3671).
TEST_CASE("A draw sets the topology its pipeline was built with", "[video_core][vulkan][topology]") {
    VideoCore::Tests::VulkanTestDevice test;
    const auto& device = *test.device;
    for (const VkDriverId driver :
         {VK_DRIVER_ID_MESA_RADV, VK_DRIVER_ID_AMD_PROPRIETARY,
          VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS,
          VK_DRIVER_ID_MESA_NVK}) {
        CAPTURE(driver);
        CHECK(DynamicTopology(device, driver, Topology::Patches, false) ==
              VK_PRIMITIVE_TOPOLOGY_POINT_LIST);
        CHECK(DynamicTopology(device, driver, Topology::Patches, true) ==
              VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
        CHECK(DynamicTopology(device, driver, Topology::Triangles, true) ==
              VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
        for (u32 raw = 0; raw < static_cast<u32>(Topology::Patches); ++raw) {
            const auto topology = static_cast<Topology>(raw);
            CAPTURE(raw);
            CHECK(DynamicTopology(device, driver, topology, false) ==
                  PrimitiveTopology(device, topology));
        }
    }
}

TEST_CASE("NVIDIA's driver keeps drawing the guest's topology", "[video_core][vulkan][topology]") {
    VideoCore::Tests::VulkanTestDevice test;
    const auto& device = *test.device;
    constexpr VkDriverId driver = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
    CHECK(DynamicTopology(device, driver, Topology::Patches, false) ==
          VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
    CHECK(DynamicTopology(device, driver, Topology::Triangles, true) ==
          VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
}

TEST_CASE("Pipelines take patches with tessellation stages only",
          "[video_core][vulkan][topology]") {
    VideoCore::Tests::VulkanTestDevice test;
    const auto& device = *test.device;
    CHECK(PipelineTopology(device, Topology::Patches, false) == VK_PRIMITIVE_TOPOLOGY_POINT_LIST);
    CHECK(PipelineTopology(device, Topology::Patches, true) == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
    CHECK(PipelineTopology(device, Topology::Triangles, true) == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
    CHECK(PipelineTopology(device, Topology::TriangleStrip, false) ==
          VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
}

TEST_CASE("A pipeline without tessellation after one with it sets the topology again",
          "[video_core][vulkan][topology]") {
    Vulkan::StateTracker tracker;
    CHECK(tracker.ChangePrimitiveTopology(Topology::Patches, true));
    CHECK_FALSE(tracker.ChangePrimitiveTopology(Topology::Patches, true));
    CHECK(tracker.ChangePrimitiveTopology(Topology::Patches, false));
    CHECK_FALSE(tracker.ChangePrimitiveTopology(Topology::Patches, false));
    CHECK(tracker.ChangePrimitiveTopology(Topology::Triangles, false));
}
