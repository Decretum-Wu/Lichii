// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <memory>
#include <mutex>
#include <optional>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/set/system_settings_server.h"
#include "hid_core/hid_core.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/shared_memory_format.h"
#include "hid_core/resources/touch_screen/touch_screen_driver.h"
#include "hid_core/resources/touch_screen/touch_screen_resource.h"
#include "tests/core/system_test_context.h"

// https://switchbrew.org/wiki/HID_services#SetTouchScreenOutputRanges
// Switch 2 games ask for 1920x1080 before they activate the touch screen.
TEST_CASE("Touches are reported in the range each applet asked for", "[hid][touch]") {
    using namespace Service::HID;

    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    constexpr u64 switch2_game = 1;
    constexpr u64 switch1_game = 2;
    constexpr u64 no_request = 3;
    constexpr u64 late_request = 4;

    auto applets = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    std::mutex input_mutex;
    TouchResource touch{system, std::make_shared<Service::Set::ISystemSettingsServer>(system)};
    touch.SetTouchDriver(std::make_shared<TouchDriver>(system.HIDCore()));
    touch.SetAppletResource(applets, &shared_mutex);
    touch.SetInputEvent(nullptr, &input_mutex);
    touch.SetHandheldConfig(std::make_shared<HandheldConfig>());
    touch.SetTimerEvent(Core::Timing::CreateEvent(
        "touch-range-test",
        [](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
            return std::nullopt;
        }));

    for (const u64 aruid : {switch2_game, switch1_game, no_request, late_request}) {
        REQUIRE(applets->RegisterAppletResourceUserId(aruid, true).IsSuccess());
        REQUIRE(applets->CreateAppletResource(aruid).IsSuccess());
    }
    REQUIRE(touch.SetTouchScreenResolution(1920, 1080, switch2_game).IsSuccess());
    REQUIRE(touch.SetTouchScreenResolution(1280, 720, switch1_game).IsSuccess());
    for (const u64 aruid : {switch2_game, switch1_game, no_request, late_request}) {
        REQUIRE(touch.ActivateTouch().IsSuccess());
        REQUIRE(touch.ActivateTouch(aruid).IsSuccess());
    }

    const auto check_touch = [&](u64 aruid, u32 x, u32 y) {
        SharedMemoryFormat* shared{};
        REQUIRE(applets->GetSharedMemoryFormat(&shared, aruid).IsSuccess());
        const auto& state = shared->touch_screen.touch_screen_lifo.ReadCurrentEntry().state;
        CAPTURE(aruid);
        REQUIRE(state.entry_count == 1);
        CHECK(state.states[0].position.x == x);
        CHECK(state.states[0].position.y == y);
    };

    AutoPilotState finger{};
    finger.count = 1;
    finger.state[0].position = {.x = 640, .y = 360};
    REQUIRE(touch.SetTouchScreenAutoPilotState(finger).IsSuccess());
    touch.OnTouchUpdate(4'000'000);
    check_touch(switch2_game, 960, 540);
    check_touch(switch1_game, 640, 360);
    check_touch(no_request, 640, 360);
    check_touch(late_request, 640, 360);

    // Lift the finger: a move would signal the input event, which this test doesn't have.
    REQUIRE(touch.UnsetTouchScreenAutoPilotState().IsSuccess());
    touch.OnTouchUpdate(8'000'000);

    REQUIRE(touch.SetTouchScreenResolution(1920, 1080, late_request).IsSuccess());
    finger.state[0].position = {.x = 1000, .y = 600};
    REQUIRE(touch.SetTouchScreenAutoPilotState(finger).IsSuccess());
    touch.OnTouchUpdate(12'000'000);
    check_touch(switch2_game, 1500, 900);
    check_touch(switch1_game, 1000, 600);
    check_touch(no_request, 1000, 600);
    check_touch(late_request, 1500, 900);

    REQUIRE(touch.UnsetTouchScreenAutoPilotState().IsSuccess());
    touch.OnTouchUpdate(16'000'000);
    finger.state[0].position = {.x = 640, .y = 360};
    REQUIRE(touch.SetTouchScreenAutoPilotState(finger).IsSuccess());

    s64 timestamp = 16'000'000;
    const auto check_center = [&](u32 width, u32 height, u32 x, u32 y) {
        CAPTURE(width, height);
        REQUIRE(touch.SetTouchScreenResolution(width, height, late_request).IsSuccess());
        timestamp += 4'000'000;
        touch.OnTouchUpdate(timestamp);
        check_touch(late_request, x, y);
        check_touch(switch2_game, 960, 540);
        check_touch(switch1_game, 640, 360);
        check_touch(no_request, 640, 360);
    };
    check_center(0, 1080, 640, 360);
    check_center(1920, 0, 640, 360);
    check_center(0, 0, 640, 360);
    for (const u32 dimension : {65'535u, 65'536u, 65'537u, 2'147'483'647u}) {
        check_center(dimension, 1080, dimension / 2, 540);
        check_center(1920, dimension, 960, dimension / 2);
    }
}
