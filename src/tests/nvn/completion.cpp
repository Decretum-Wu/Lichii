// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <functional>
#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "tests/nvn/vulkan_fixture.h"
#include "video_core/renderer_vulkan/nvn/nvn_impl.h"

TEST_CASE("VTX shutdown retains submitted uploads across timeline timeouts", "[nvn][vtx]") {
    using namespace Vulkan::Nvn;
    NvnTest::HeadlessVulkan vulkan;
    auto context = std::make_unique<Context::Impl>(*vulkan.device, vulkan.submit_mutex, nullptr,
                                                   ContextOptions{.report_device_loss = false});
    auto flight = std::make_shared<InFlight>();
    flight->seq = 1;
    flight->staging.push_back(context->AcquireStaging(Context::Impl::STAGING_CHUNK));
    context->inflight.push_back(flight);
    context->MarkSubmitted(*flight, *context->GetQueue(0).timeline, 1);
    context->stopping = true;

    VkResult terminal{};
    SECTION("the timeline signals") {
        terminal = VK_SUCCESS;
    }
    SECTION("the wait reports device loss") {
        terminal = VK_ERROR_DEVICE_LOST;
    }
    SECTION("another worker reports device loss during the wait") {
        terminal = VK_TIMEOUT;
    }

    auto& dispatch = const_cast<Vulkan::vk::DeviceDispatch&>(context->dld);
    const auto wait = dispatch.vkWaitSemaphores;
    static thread_local std::function<VkResult()> poll;
    SCOPE_EXIT {
        dispatch.vkWaitSemaphores = wait;
        poll = {};
    };
    unsigned waits{};
    poll = [&] {
        CHECK_FALSE(flight->staging.empty());
        CHECK(context->completed_seq.load() == 0);
        if (++waits < 3) {
            return VK_TIMEOUT;
        }
        if (terminal == VK_TIMEOUT) {
            context->NoteDeviceLost("queue submit");
            return waits == 3 ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST;
        }
        return terminal;
    };
    dispatch.vkWaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo*, u64) { return poll(); };
    context->CompleteMain();

    CHECK(waits == 3);
    CHECK(context->device_lost.load() == (terminal != VK_SUCCESS));
    CHECK(flight->staging.empty());
    CHECK(static_cast<bool>(context->staging_cache.front()) == (terminal == VK_SUCCESS));
    CHECK(context->completed_seq.load() == flight->seq);
    CHECK(context->inflight.empty());
}
