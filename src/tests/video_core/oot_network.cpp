// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "video_core/oot_network.h"

using namespace VideoCommon::OotNetwork;

TEST_CASE("The network is not bypassed while a temporal upscale really runs",
          "[video_core][oot_network]") {
    CHECK(UpscaleRanRecently(true, true, false, 11, 11));
    CHECK(UpscaleRanRecently(true, true, false, 10, 11));
    // Two frames without an upscale, none ever run, a failed evaluation, no upscaler on this
    // device, or the setting off: all of them keep the network bypassed.
    CHECK_FALSE(UpscaleRanRecently(true, true, false, 9, 11));
    CHECK_FALSE(UpscaleRanRecently(true, true, false, 0, 11));
    CHECK_FALSE(UpscaleRanRecently(true, true, true, 11, 11));
    CHECK_FALSE(UpscaleRanRecently(true, false, false, 11, 11));
    CHECK_FALSE(UpscaleRanRecently(false, true, false, 11, 11));
}

TEST_CASE("The network is bypassed between declines only while the upscaler is parked",
          "[video_core][oot_network]") {
    // Never parked: the network runs, which is how the upscaler gets tried at all.
    CHECK_FALSE(BypassWhileParked(0, 500));
    CHECK(BypassWhileParked(530, 500));
    CHECK(BypassWhileParked(530, 529));
    // The parked frame is the retry itself, so it runs the network.
    CHECK_FALSE(BypassWhileParked(530, 530));
    CHECK_FALSE(BypassWhileParked(530, 531));
}

TEST_CASE("The bypass composes temporal state with the park", "[video_core][oot_network]") {
    // Temporal upscaling off, or resolved to Native: the bypass is the whole feature and always
    // applies, whether or not a park was ever set.
    CHECK(BypassOotNetworkNow(false, 0, 500));
    CHECK(BypassOotNetworkNow(false, 530, 500));
    CHECK(BypassOotNetworkNow(false, 530, 599));
    // Temporal upscaling on: the network runs unless the upscaler is parked, because that dispatch
    // is how it gets tried again.
    CHECK_FALSE(BypassOotNetworkNow(true, 0, 500));
    CHECK(BypassOotNetworkNow(true, 530, 500));
    CHECK(BypassOotNetworkNow(true, 530, 529));
    CHECK_FALSE(BypassOotNetworkNow(true, 530, 530));
}

TEST_CASE("Unused AA dispatch requires confirmed output replacement and a skipped prepass",
          "[video_core][oot_network]") {
    CHECK_FALSE(ShouldSkipUnusedDispatch(UnusedDispatchProgramKey, false, false));
    CHECK_FALSE(ShouldSkipUnusedDispatch(UnusedDispatchProgramKey, false, true));
    CHECK_FALSE(ShouldSkipUnusedDispatch(UnusedDispatchProgramKey, true, false));
    CHECK(ShouldSkipUnusedDispatch(UnusedDispatchProgramKey, true, true));
    CHECK_FALSE(ShouldSkipUnusedDispatch(UnusedDispatchProgramKey ^ 1, true, true));
    CHECK_FALSE(ShouldSkipUnusedDispatch(0xd9ee412f00ce399aULL, true, true));
    CHECK_FALSE(ShouldSkipUnusedDispatch(PrepassProgramKey, true, true));
    CHECK_FALSE(ShouldSkipUnusedDispatch(NetworkProgramKey, true, true));
    CHECK_FALSE(ShouldSkipUnusedDispatch(OutputProgramKey, true, true));
    for (const auto& output : BaseOutputPrograms) {
        CHECK_FALSE(ShouldSkipUnusedDispatch(output.key, true, true));
    }
}

TEST_CASE("The tonemap candidate is a draw of the output pass's input size, not its output",
          "[video_core][oot_network]") {
    // 1.1.1 at 1080p: the HDR scene (the input), the tonemapped image and the output.
    constexpr u64 scene = 0x8126a71000ULL;
    constexpr u64 tonemapped = 0x8128876000ULL;
    constexpr u64 output = 0x814b4ff000ULL;
    STATIC_REQUIRE(IsTonemapCandidate(tonemapped, 1920, 1080, 1920, 1080, output));
    STATIC_REQUIRE(IsTonemapCandidate(scene, 1920, 1080, 1920, 1080, output));
    STATIC_REQUIRE_FALSE(IsTonemapCandidate(output, 1920, 1080, 1920, 1080, output));
    // The game also draws into the tonemapped image's memory at half size earlier in the frame.
    STATIC_REQUIRE_FALSE(IsTonemapCandidate(tonemapped, 960, 540, 1920, 1080, output));
    // Before the first output pass, the input's size is not known.
    STATIC_REQUIRE_FALSE(IsTonemapCandidate(tonemapped, 1920, 1080, 0, 0, 0));
    STATIC_REQUIRE_FALSE(IsTonemapCandidate(0, 1920, 1080, 1920, 1080, output));
}

TEST_CASE("The tonemapped image is found at the size the scene has this frame",
          "[video_core][oot_network]") {
    constexpr u64 output = 0x814b4ff000ULL;
    BypassState state;
    const auto draw = [&state](u64 address, u32 width, u32 height) {
        BypassState::RenderTargetConfig target{};
        target.address_high = static_cast<u32>(address >> 32);
        target.address_low = static_cast<u32>(address);
        target.width = width;
        target.height = height;
        TrackDraw(state, target);
    };
    draw(0x1000, 1920, 1080);
    draw(0x2000, 960, 540);
    draw(0x3000, 1920, 1080);
    draw(0x4000, 480, 270);
    CHECK(TakeTonemappedImage(state, 1920, 1080, output).Address() == 0x3000);
    CHECK(state.latest_address == 0);
    // Taken: the next output pass has to see its own frame's draws.
    CHECK(TakeTonemappedImage(state, 1920, 1080, output).Address() == 0);

    // The next frame's scene is smaller, and more targets follow than the ring holds.
    for (u64 i = 1; i <= 20; ++i) {
        draw(i << 16, 64, 64);
    }
    draw(0x5000, 1280, 720);
    draw(output, 1280, 720);
    CHECK(TakeTonemappedImage(state, 1280, 720, output).Address() == 0x5000);
    draw(0x6000, 1280, 720);
    CHECK(TakeTonemappedImage(state, 1920, 1080, output).Address() == 0);

    // A target's width is rounded up to 16 pixels.
    draw(0x7000, 1152, 640);
    CHECK(TakeTonemappedImage(state, 1138, 640, output).Address() == 0x7000);
    draw(0x7000, 1152, 640);
    CHECK(TakeTonemappedImage(state, 1130, 640, output).Address() == 0);

    // The tonemap draws to memory that just held a smaller image.
    draw(0x8000, 1920, 1080);
    draw(0x9000, 960, 540);
    draw(0x9000, 1920, 1080);
    draw(0x9000, 1920, 1080);
    CHECK(state.num_draws == 3);
    CHECK(TakeTonemappedImage(state, 1920, 1080, output).Address() == 0x9000);
}

TEST_CASE("Every output program of both versions is replaced, and no other network pass",
          "[video_core][oot_network]") {
    STATIC_REQUIRE(IsOutputProgram(OutputProgramKey));
    STATIC_REQUIRE(IsOutputProgram(0x6f9367bd41dc0b58ULL)); // 1080p to 1440p
    STATIC_REQUIRE(IsOutputProgram(0xe4cda162ff6009e2ULL)); // other scales
    STATIC_REQUIRE(IsOutputProgram(0xd8efd9f0c95abd80ULL));
    STATIC_REQUIRE(IsOutputProgram(0x6093c9143ba0904dULL));
    for (const auto& output : BaseOutputPrograms) {
        CHECK(IsOutputProgram(output.key));
        CHECK(IsBaseOutputProgram(output.key));
    }
    STATIC_REQUIRE_FALSE(IsBaseOutputProgram(OutputProgramKey));
    STATIC_REQUIRE_FALSE(IsOutputProgram(PrepassProgramKey));
    STATIC_REQUIRE_FALSE(IsOutputProgram(UnusedDispatchProgramKey));
    STATIC_REQUIRE_FALSE(IsOutputProgram(NetworkProgramKey));
    STATIC_REQUIRE_FALSE(IsOutputProgram(0));
}

TEST_CASE("Ocarina of Time network bypass follows the setting and the game",
          "[video_core][oot_network]") {
    auto& setting = Settings::values.oot_anti_aliasing;
    const auto previous = setting.GetValue();

    setting.SetValue(Settings::OotAntiAliasing::Game);
    CHECK_FALSE(BypassEnabled(ProgramId));

    setting.SetValue(Settings::OotAntiAliasing::NoSharpening);
    CHECK(BypassEnabled(ProgramId));
    CHECK_FALSE(BypassEnabled(0x0400C3F00006E000ULL));

    setting.SetValue(previous);
}
