// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstring>
#include <latch>
#include <span>
#include <thread>
#include <utility>

#include <catch2/catch_test_macros.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/engines/maxwell_3d.h"

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/gpu_split.h"
#include "video_core/nx2.h"
#include "video_core/renderer_vulkan/nx2_list_slots.h"
#include "video_core/renderer_vulkan/vk_buffer_arena.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

TEST_CASE("List words are read back on GPURender, which owns the scheduler",
          "[video_core][gpu_split][render_follower]") {
    using VideoCommon::GpuSplit;
    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::MemoryAllocator allocator(*test.device);
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler(*test.device, tracker);
    Vulkan::BufferArena arena(*test.device, scheduler);
    Vulkan::Nx2ListSlots slots(allocator, scheduler, arena, 4);

    constexpr std::array<u32, 3> list{11, 22, 33};
    auto source = allocator.CreateBuffer(
        VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = sizeof(list),
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        },
        Vulkan::MemoryUsage::Upload);
    std::memcpy(source.Mapped().data(), list.data(), sizeof(list));
    source.Flush();
    const auto slot = slots.Acquire();
    REQUIRE(slot);
    slots.Snapshot(*source, 0, static_cast<u32>(list.size()), *slot);
    scheduler.Finish();

    auto& split = GpuSplit::Get();
    REQUIRE_FALSE(split.Active());
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    const bool ampere = Tegra::g_nx2_ampere.exchange(true);
    const auto backend = Settings::values.renderer_backend.GetValue();
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);

    // GPURender is inside its flush hook, where it submits deferred work, until released.
    struct Hook {
        std::latch entered{1};
        std::latch release{1};
        bool ran{};
    } hook;
    split.SetRenderFlushHook(
        [](void* argument) {
            auto& self = *static_cast<Hook*>(argument);
            if (!std::exchange(self.ran, true)) {
                self.entered.count_down();
                self.release.wait();
            }
        },
        &hook);
    SCOPE_EXIT {
        split.Stop();
        split.SetRenderFlushHook(nullptr, nullptr);
        split.ConfigureRenderFollower(false, false, false);
        Settings::values.renderer_backend.SetValue(backend);
        Tegra::g_nx2_ampere.store(ampere);
    };
    split.ConfigureRenderFollower(true, true, true);
    split.MaybeStart(system);
    REQUIRE(split.Active());
    bool lends = false;
    split.Run([&] { lends = GpuSplit::LendsToRender(); });
    REQUIRE(lends);

    while (!split.RenderFlushActive()) {
        std::this_thread::yield();
    }
    split.RequestIdleHook();
    hook.entered.wait();
    const u64 tick = scheduler.CurrentTick();
    u64 tick_in_hook = 0;
    std::jthread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{200});
        tick_in_hook = scheduler.CurrentTick();
        hook.release.count_down();
    });
    std::array<u32, 3> words{};
    split.Run([&] { slots.Read(std::span{&*slot, 1}, words); });
    releaser.join();

    CHECK(tick_in_hook == tick);
    CHECK(words == list);
}
