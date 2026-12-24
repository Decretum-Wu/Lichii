// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <limits>
#include <numbers>

#include <catch2/catch_test_macros.hpp>

#include "video_core/ocarina_camera.h"

namespace {
VideoCommon::OcarinaCameraBuffer Camera(f32 width = 2560.0f, f32 height = 1440.0f) {
    VideoCommon::OcarinaCameraBuffer values{};
    for (size_t index = 0; index < 16; ++index) {
        values[0x30 / sizeof(f32) + index] = 100.0f + static_cast<f32>(index);
        values[0x180 / sizeof(f32) + index] = 200.0f + static_cast<f32>(index);
    }
    values[0xa8 / sizeof(f32)] = -1.0f;
    values[0xac / sizeof(f32)] = 0.0f;
    values[0x120 / sizeof(f32)] = width;
    values[0x124 / sizeof(f32)] = height;
    return values;
}
// A perspective view-projection in the guest's row-major layout and [-1, 1] clip depth, for a camera
// moved to (x, z) and turned by yaw about y.
std::array<f32, 16> ViewProjection(f32 yaw_degrees, f32 x, f32 z) {
    const f32 yaw = yaw_degrees * std::numbers::pi_v<f32> / 180.0f;
    const f32 c = std::cos(yaw);
    const f32 s = std::sin(yaw);
    const f32 f = 1.0f / std::tan(std::numbers::pi_v<f32> / 6.0f);
    const f32 depth_bias = 0.1f;
    return {
        f * c, 0.0f, -f * s, -f * (c * x - s * z),
        0.0f,  f,    0.0f,   0.0f,
        -s,    0.0f, -c,     (s * x + c * z) + depth_bias,
        -s,    0.0f, -c,     s * x + c * z,
    };
}
using VideoCommon::CameraAtViewport;
using VideoCommon::DecodeOcarinaCamera;
using VideoCommon::MatchOcarinaCameraDraw;
using VideoCommon::OcarinaCameraAtDraw;
using VideoCommon::OcarinaCameraIssue;
using VideoCommon::OcarinaCameraMatch;
using VideoCommon::OcarinaDepthCurrent;
using VideoCommon::OcarinaRectFills;
using enum VideoCommon::OcarinaCameraPadding;
} // namespace

TEST_CASE("Ocarina camera needs only the bytes through its previous matrix",
          "[video_core][ocarina]") {
    const auto values = Camera();
    REQUIRE(sizeof(values) == 0x1c0);
    const auto camera = DecodeOcarinaCamera(values, 2560, 1440, Bounded);
    REQUIRE(camera.issue == OcarinaCameraIssue::None);
    CHECK(camera.width == 2560);
    CHECK(camera.height == 1440);
    for (size_t index = 0; index < 16; ++index) {
        CHECK(camera.current[index] == 100.0f + static_cast<f32>(index));
        CHECK(camera.previous[index] == 200.0f + static_cast<f32>(index));
    }
}

TEST_CASE("Ocarina camera refuses a buffer missing any part of its previous matrix",
          "[video_core][ocarina]") {
    const auto values = Camera();
    for (const size_t count : {size_t{0}, size_t{0x180 / sizeof(f32)}, values.size() - 1}) {
        CHECK(DecodeOcarinaCamera(std::span{values}.first(count), 2560, 1440, Bounded).issue ==
              OcarinaCameraIssue::ShortBuffer);
    }
}

TEST_CASE("Ocarina camera keeps scene extent and perspective checks", "[video_core][ocarina]") {
    // DLSS still needs a camera that names its target, up to its 15 pixels of padding.
    CHECK(DecodeOcarinaCamera(Camera(1280, 720), 2560, 1440, Bounded).issue ==
          OcarinaCameraIssue::Extent);
    CHECK(DecodeOcarinaCamera(Camera(2561, 1440), 2560, 1440, Bounded).issue ==
          OcarinaCameraIssue::Extent);
    CHECK(DecodeOcarinaCamera(Camera(2560.5f, 1440), 2561, 1440, Bounded).issue ==
          OcarinaCameraIssue::Extent);
    CHECK(DecodeOcarinaCamera(Camera(320, 180), 320, 180, Bounded).issue ==
          OcarinaCameraIssue::Extent);
    // FSR takes any smaller camera; the draw's viewport then says which rect it rasterized.
    CHECK(DecodeOcarinaCamera(Camera(427, 240), 864, 480, Inside).issue ==
          OcarinaCameraIssue::None);
    CHECK(DecodeOcarinaCamera(Camera(427, 240), 428, 240, Inside).issue ==
          OcarinaCameraIssue::None);
    CHECK(DecodeOcarinaCamera(Camera(159, 90), 864, 480, Inside).issue ==
          OcarinaCameraIssue::Extent);
    CHECK(DecodeOcarinaCamera(Camera(160, 90), 864, 480, Inside).issue ==
          OcarinaCameraIssue::None);
    for (const f32 invalid : {std::numeric_limits<f32>::quiet_NaN(),
                              std::numeric_limits<f32>::infinity(), -1.0f}) {
        CHECK(DecodeOcarinaCamera(Camera(invalid, 1440), 2560, 1440, Inside).issue ==
              OcarinaCameraIssue::Extent);
    }
    auto orthographic = Camera();
    orthographic[0xa8 / sizeof(f32)] = 0.0f;
    orthographic[0xac / sizeof(f32)] = 1.0f;
    CHECK(DecodeOcarinaCamera(orthographic, 2560, 1440, Inside).issue ==
          OcarinaCameraIssue::Projection);
}

TEST_CASE("Ocarina camera accepts DLSS padding only within the existing tolerance",
          "[video_core][ocarina]") {
    CHECK(DecodeOcarinaCamera(Camera(2276, 1280), 2288, 1280, Bounded).issue ==
          OcarinaCameraIssue::None);
    CHECK(DecodeOcarinaCamera(Camera(2276, 1280), 2288, 1280, Inside).issue ==
          OcarinaCameraIssue::None);
    CHECK(DecodeOcarinaCamera(Camera(2276, 1280), 2292, 1280, Bounded).issue ==
          OcarinaCameraIssue::Extent);
    CHECK(DecodeOcarinaCamera(Camera(2276, 1280), 2292, 1280, Inside).issue ==
          OcarinaCameraIssue::None);
}

TEST_CASE("Ocarina camera takes the rect its draw rasterized", "[video_core][ocarina]") {
    // OoT's smallest dynamic resolution step, drawn into the target it pads to 864x480.
    CHECK(MatchOcarinaCameraDraw(427, 240, 864, 480, {0.0f, 0.0f, 427.0f, 240.0f}) ==
          OcarinaCameraMatch::Camera);
    // The same camera on a draw that filled the target: the content is the whole image.
    CHECK(MatchOcarinaCameraDraw(427, 240, 864, 480, {0.0f, 0.0f, 864.0f, 480.0f}) ==
          OcarinaCameraMatch::Target);
    // The floor's 854x480 scene inside its padded target.
    CHECK(MatchOcarinaCameraDraw(854, 480, 864, 480, {0.0f, 0.0f, 854.0f, 480.0f}) ==
          OcarinaCameraMatch::Camera);
    CHECK(MatchOcarinaCameraDraw(427, 240, 864, 480, {0.4f, 0.9f, 426.6f, 240.4f}) ==
          OcarinaCameraMatch::Camera);
    // A draw that put the camera's content somewhere else, or at another size, is not the scene.
    CHECK(MatchOcarinaCameraDraw(427, 240, 864, 480, {10.0f, 0.0f, 427.0f, 240.0f}) ==
          OcarinaCameraMatch::None);
    CHECK(MatchOcarinaCameraDraw(427, 240, 864, 480, {0.0f, 0.0f, 854.0f, 480.0f}) ==
          OcarinaCameraMatch::None);
    CHECK(MatchOcarinaCameraDraw(427, 240, 864, 480, {0.0f, 0.0f, 433.0f, 240.0f}) ==
          OcarinaCameraMatch::None);
    CHECK(MatchOcarinaCameraDraw(427, 240, 864, 480, {0.0f, 0.0f, 432.0f, 240.0f}) ==
          OcarinaCameraMatch::None);
}

TEST_CASE("Ocarina camera takes the draw's rect while its size fields are unwritten",
          "[video_core][ocarina]") {
    auto unwritten = Camera(0.0f, 0.0f);
    const auto camera = CameraAtViewport(unwritten, 864, 480);
    REQUIRE(camera.issue == OcarinaCameraIssue::None);
    CHECK(camera.width == 864);
    CHECK(camera.height == 480);
    CHECK(camera.current[0] == 100.0f);
    CHECK(camera.previous[0] == 200.0f);
    CHECK(CameraAtViewport(unwritten, 0, 480).issue == OcarinaCameraIssue::Extent);
    CHECK(CameraAtViewport(unwritten, 100, 50).issue == OcarinaCameraIssue::Extent);
    CHECK(CameraAtViewport(std::span{unwritten}.first(8), 864, 480).issue ==
          OcarinaCameraIssue::ShortBuffer);
    auto empty = Camera(0.0f, 0.0f);
    empty[0xa8 / sizeof(f32)] = 0.0f;
    CHECK(CameraAtViewport(empty, 864, 480).issue == OcarinaCameraIssue::Projection);
}

TEST_CASE("Ocarina scene camera at the dynamic resolution floor", "[video_core][ocarina]") {
    // The floor's 854x480 scene in its 864x480 target, with and without its size written.
    for (const auto& values : {Camera(854.0f, 480.0f), Camera(0.0f, 0.0f)}) {
        const auto camera =
            OcarinaCameraAtDraw(values, 864, 480, {0.0f, 0.0f, 854.0f, 480.0f}, false);
        REQUIRE(camera.issue == OcarinaCameraIssue::None);
        CHECK(camera.width == 854);
        CHECK(camera.height == 480);
    }
    CHECK(OcarinaCameraAtDraw(Camera(0.0f, 0.0f), 864, 480, {0.0f, 0.0f, 854.0f, 480.0f}, true)
              .issue == OcarinaCameraIssue::Extent);
}

TEST_CASE("Ocarina scene camera refuses a smaller pass drawn before the size is written",
          "[video_core][ocarina]") {
    // Its viewport alone would pass for the scene, and FSR would show that corner full screen.
    for (const auto& viewport : {std::array{0.0f, 0.0f, 427.0f, 240.0f},
                                 std::array{0.0f, 0.0f, 848.0f, 480.0f},
                                 std::array{0.0f, 0.0f, 1280.0f, 720.0f}}) {
        CHECK(OcarinaCameraAtDraw(Camera(0.0f, 0.0f), 864, 480, viewport, false).issue ==
              OcarinaCameraIssue::Extent);
    }
    CHECK(OcarinaCameraAtDraw(Camera(0.0f, 0.0f), 864, 480, {5.0f, 0.0f, 854.0f, 480.0f}, false)
              .issue == OcarinaCameraIssue::Viewport);
}

TEST_CASE("Ocarina scene camera is taken at the rect its draw covers", "[video_core][ocarina]") {
    const auto small = Camera(427.0f, 240.0f);
    const auto rect = OcarinaCameraAtDraw(small, 864, 480, {0.0f, 0.0f, 427.0f, 240.0f}, false);
    REQUIRE(rect.issue == OcarinaCameraIssue::None);
    CHECK(rect.width == 427);
    CHECK_FALSE(OcarinaRectFills(rect.width, rect.height, 864, 480));
    const auto full = OcarinaCameraAtDraw(small, 864, 480, {0.0f, 0.0f, 864.0f, 480.0f}, false);
    REQUIRE(full.issue == OcarinaCameraIssue::None);
    CHECK(full.width == 864);
    CHECK(OcarinaCameraAtDraw(small, 864, 480, {0.0f, 0.0f, 854.0f, 480.0f}, false).issue ==
          OcarinaCameraIssue::Viewport);
    CHECK(OcarinaRectFills(854, 480, 864, 480));
    CHECK(OcarinaRectFills(864, 480, 864, 480));
    CHECK_FALSE(OcarinaRectFills(848, 480, 864, 480));
    CHECK_FALSE(OcarinaRectFills(864, 481, 864, 480));
}

TEST_CASE("Ocarina scene depth is reused only while the game still draws it",
          "[video_core][ocarina]") {
    CHECK(OcarinaDepthCurrent(500, 500, 7, 7));
    CHECK(OcarinaDepthCurrent(499, 500, 8, 7));
    CHECK(OcarinaDepthCurrent(380, 500, 8, 7));
    CHECK_FALSE(OcarinaDepthCurrent(379, 500, 8, 7));
    CHECK_FALSE(OcarinaDepthCurrent(499, 500, 7, 7));
    CHECK_FALSE(OcarinaDepthCurrent(0, 60, 8, 7));
}

TEST_CASE("Ocarina jitter keeps the viewport's right and bottom edges where AMD truncates them",
          "[video_core][ocarina]") {
    // PAL's viewport scissor ends at static_cast<int32>(origin + size).
    constexpr f32 width = 1920.0f;
    constexpr f32 height = 1080.0f;
    for (u32 index = 1; index <= 72; ++index) {
        const auto [x, y] = VideoCommon::OcarinaJitter(index, true);
        CHECK(x >= 0.0f);
        CHECK(x < 1.0f);
        CHECK(y >= 0.0f);
        CHECK(y < 1.0f);
        CHECK(static_cast<s32>(x) == 0);
        CHECK(static_cast<s32>(y) == 0);
        CHECK(static_cast<s32>(width + x) == 1920);
        CHECK(static_cast<s32>(height + y) == 1080);
        CHECK((x != 0.0f || y != 0.0f));
    }
}

TEST_CASE("Ocarina jitter stays centred on the pixel elsewhere", "[video_core][ocarina]") {
    bool negative_x = false;
    bool negative_y = false;
    for (u32 index = 1; index <= 72; ++index) {
        const auto [x, y] = VideoCommon::OcarinaJitter(index, false);
        CHECK(x >= -0.5f);
        CHECK(x < 0.5f);
        CHECK(y >= -0.5f);
        CHECK(y < 0.5f);
        negative_x |= x < 0.0f;
        negative_y |= y < 0.0f;
    }
    CHECK(negative_x);
    CHECK(negative_y);
    const auto first = VideoCommon::OcarinaJitter(1, false);
    CHECK(first[0] == 0.0f);
    CHECK(first[1] == 1.0f / 3.0f - 0.5f);
}

TEST_CASE("Ocarina history follows the camera and restarts on a cut", "[video_core][ocarina]") {
    using VideoCommon::OcarinaClipToPreviousClip;
    using VideoCommon::OcarinaCutReach;
    using VideoCommon::OcarinaHistoryReset;
    using VideoCommon::OcarinaReprojectionReach;
    const auto straight = ViewProjection(0.0f, 0.0f, 0.0f);
    const auto turned = ViewProjection(1.0f, 0.0f, 0.0f);
    const auto away = ViewProjection(90.0f, 0.0f, 0.0f);
    const auto walk = ViewProjection(0.0f, 0.5f, 0.0f);
    const auto pan = OcarinaClipToPreviousClip(turned, straight);
    REQUIRE(pan);
    // A degree per frame, at any frame rate, is motion the motion pass carries.
    CHECK(OcarinaReprojectionReach(*pan) < 0.1f);
    CHECK_FALSE(OcarinaHistoryReset(u64{40}, 41, pan));
    // Stepping sideways moves the far plane nowhere, so the history only needs the vectors.
    const auto step = OcarinaClipToPreviousClip(walk, straight);
    REQUIRE(step);
    CHECK_FALSE(OcarinaHistoryReset(u64{40}, 41, step));
    // A quarter turn leaves the far plane off the frame, where nothing can be warped.
    const auto cut = OcarinaClipToPreviousClip(away, straight);
    REQUIRE(cut);
    CHECK(OcarinaReprojectionReach(*cut) > OcarinaCutReach);
    CHECK(OcarinaHistoryReset(u64{40}, 41, cut));
    CHECK(OcarinaHistoryReset(u64{40}, 42, pan));
    CHECK(OcarinaHistoryReset(std::nullopt, 41, pan));
    CHECK(OcarinaHistoryReset(u64{40}, 41, std::nullopt));
}
