// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <span>

#include "common/common_types.h"

namespace VideoCommon {

// The last field used is the previous view-projection matrix at 0x180, ending at 0x1c0.
inline constexpr size_t OcarinaCameraBytes = 0x1c0;
using OcarinaCameraBuffer = std::array<f32, OcarinaCameraBytes / sizeof(f32)>;

enum class OcarinaCameraIssue { None, ShortBuffer, Extent, Projection, Viewport };
/// What the caller accepts besides a camera that names its color target exactly.
enum class OcarinaCameraPadding {
    /// Up to 15 pixels of padding per dimension: DLSS Balanced's 2276x1280 in 2288x1280.
    Bounded,
    /// Any smaller size, where the draw's viewport says which rect it rasterized.
    Inside,
};
/// Where a scene draw put the camera it names inside its color target.
enum class OcarinaCameraMatch { None, Camera, Target };

struct OcarinaCamera {
    OcarinaCameraIssue issue{OcarinaCameraIssue::ShortBuffer};
    u32 width{}, height{};
    std::array<f32, 16> current{}, previous{};
};

inline OcarinaCamera DecodeOcarinaCamera(std::span<const f32> values, u32 target_width,
                                        u32 target_height, OcarinaCameraPadding padding) {
    OcarinaCamera camera;
    if (values.size_bytes() < OcarinaCameraBytes) {
        return camera;
    }
    const f32 width = values[0x120 / sizeof(f32)];
    const f32 height = values[0x124 / sizeof(f32)];
    camera.issue = OcarinaCameraIssue::Extent;
    // DLSS needs a camera close to its target: a smaller one would change its render scale.
    // FSR also takes the rect OoT's smallest dynamic resolution step draws (427x240 inside its
    // 864x480 target), which the draw's viewport confirms.
    const f32 min_width = padding == OcarinaCameraPadding::Bounded ? 640.0f : 160.0f;
    const f32 min_height = padding == OcarinaCameraPadding::Bounded ? 360.0f : 90.0f;
    if (!std::isfinite(width) || !std::isfinite(height) || width < min_width ||
        height < min_height || static_cast<f64>(width) > target_width ||
        static_cast<f64>(height) > target_height) {
        return camera;
    }
    camera.width = static_cast<u32>(width);
    camera.height = static_cast<u32>(height);
    // DLSS Balanced draws 2276x1280 into 2288x1280 (QuincyForbes' f7d0938b5b), with the existing
    // limit of 15 pixels per dimension.
    if (static_cast<f32>(camera.width) != width || static_cast<f32>(camera.height) != height ||
        (padding == OcarinaCameraPadding::Bounded &&
         (target_width - camera.width >= 16 || target_height - camera.height >= 16))) {
        return camera;
    }
    camera.issue = OcarinaCameraIssue::Projection;
    if (values[0xa8 / sizeof(f32)] != -1.0f || values[0xac / sizeof(f32)] != 0.0f) {
        return camera;
    }
    std::copy_n(values.begin() + 0x30 / sizeof(f32), 16, camera.current.begin());
    std::copy_n(values.begin() + 0x180 / sizeof(f32), 16, camera.previous.begin());
    camera.issue = OcarinaCameraIssue::None;
    return camera;
}

/// The camera's matrices at the extent the draw's viewport gives it, for a buffer whose size
/// fields are not written yet: OoT fills them after some of the frame's draws have read it, which
/// reads as 0x0. The projection fields still have to be the perspective ones.
inline OcarinaCamera CameraAtViewport(std::span<const f32> values, u32 width, u32 height) {
    OcarinaCamera camera;
    if (values.size_bytes() < OcarinaCameraBytes) {
        return camera;
    }
    camera.issue = OcarinaCameraIssue::Extent;
    if (width < 160 || height < 90) {
        return camera;
    }
    camera.issue = OcarinaCameraIssue::Projection;
    if (values[0xa8 / sizeof(f32)] != -1.0f || values[0xac / sizeof(f32)] != 0.0f) {
        return camera;
    }
    camera.width = width;
    camera.height = height;
    std::copy_n(values.begin() + 0x30 / sizeof(f32), 16, camera.current.begin());
    std::copy_n(values.begin() + 0x180 / sizeof(f32), 16, camera.previous.begin());
    camera.issue = OcarinaCameraIssue::None;
    return camera;
}

/// Which rect the draw that carried the camera rasterized, from its viewport in target pixels
/// (x, y, width, height): the camera's own, the whole target, or neither, in which case the camera
/// describes content this draw did not put at the target's origin.
inline OcarinaCameraMatch MatchOcarinaCameraDraw(u32 camera_width, u32 camera_height,
                                                 u32 target_width, u32 target_height,
                                                 const std::array<f32, 4>& viewport) {
    // Not "near": that is a macro in the Windows SDK.
    const auto matches = [](f32 value, u32 expected) {
        return std::abs(value - static_cast<f32>(expected)) <= 1.0f;
    };
    if (std::abs(viewport[0]) > 1.0f || std::abs(viewport[1]) > 1.0f) {
        return OcarinaCameraMatch::None;
    }
    if (matches(viewport[2], camera_width) && matches(viewport[3], camera_height)) {
        return OcarinaCameraMatch::Camera;
    }
    if (matches(viewport[2], target_width) && matches(viewport[3], target_height)) {
        return OcarinaCameraMatch::Target;
    }
    return OcarinaCameraMatch::None;
}

/// Whether a rect is its target less the padding the game aligns targets with (854x480 in 864x480).
constexpr bool OcarinaRectFills(u32 width, u32 height, u32 target_width, u32 target_height) {
    return width <= target_width && height <= target_height && target_width - width < 16 &&
           target_height - height < 16;
}

/// The camera a scene draw carries, at the rect it drew. A size the game has not written yet reads
/// as 0x0: the viewport stands in for it only where it fills the target, because on its own it
/// cannot tell the scene from a smaller pass drawn into the scene's target.
inline OcarinaCamera OcarinaCameraAtDraw(std::span<const f32> values, u32 target_width,
                                        u32 target_height, const std::array<f32, 4>& viewport,
                                        bool dlss) {
    if (dlss) {
        return DecodeOcarinaCamera(values, target_width, target_height,
                                   OcarinaCameraPadding::Bounded);
    }
    auto camera =
        DecodeOcarinaCamera(values, target_width, target_height, OcarinaCameraPadding::Inside);
    if (camera.issue == OcarinaCameraIssue::Extent &&
        (values[0x120 / sizeof(f32)] == 0.0f || values[0x124 / sizeof(f32)] == 0.0f)) {
        const auto rect = CameraAtViewport(values, static_cast<u32>(std::lround(viewport[2])),
                                           static_cast<u32>(std::lround(viewport[3])));
        if (rect.issue == OcarinaCameraIssue::None &&
            OcarinaRectFills(rect.width, rect.height, target_width, target_height)) {
            camera = rect;
        }
    }
    if (camera.issue != OcarinaCameraIssue::None) {
        return camera;
    }
    switch (MatchOcarinaCameraDraw(camera.width, camera.height, target_width, target_height,
                                   viewport)) {
    case OcarinaCameraMatch::Camera:
        break;
    case OcarinaCameraMatch::Target:
        camera.width = target_width;
        camera.height = target_height;
        break;
    case OcarinaCameraMatch::None:
        camera.issue = OcarinaCameraIssue::Viewport;
        break;
    }
    return camera;
}

/// Whether a frame can take the scene depth its reader pass named. The game does not run that pass
/// on every frame, so the last one it named stands in for up to two seconds, but only while the
/// game still draws that image: written_tick is its last write, evaluated_tick the one the last
/// upscale read.
constexpr bool OcarinaDepthCurrent(u64 reader_frame, u64 frame, u64 written_tick,
                                   u64 evaluated_tick) {
    if (reader_frame == frame) {
        return true;
    }
    return reader_frame != 0 && frame - reader_frame <= 120 && written_tick > evaluated_tick;
}

/// Reproject the current frame's clip space into the previous camera's clip space. Row-major, as the
/// motion shader reads it; empty when the current matrix has no inverse.
inline std::optional<std::array<f32, 16>> OcarinaClipToPreviousClip(
    const std::array<f32, 16>& current, const std::array<f32, 16>& previous) {
    std::array<std::array<f64, 8>, 4> rows{};
    for (size_t i = 0; i < 4; ++i) {
        std::copy_n(current.begin() + i * 4, 4, rows[i].begin());
        rows[i][i + 4] = 1.0;
    }
    for (size_t col = 0; col < 4; ++col) {
        const auto pivot = std::max_element(rows.begin() + col, rows.end(),
            [col](const auto& a, const auto& b) { return std::abs(a[col]) < std::abs(b[col]); });
        std::swap(rows[col], *pivot);
        const f64 divisor = rows[col][col];
        if (!std::isfinite(divisor) || std::abs(divisor) < 1e-10) {
            return std::nullopt;
        }
        for (f64& value : rows[col]) {
            value /= divisor;
        }
        for (size_t row = 0; row < 4; ++row) {
            if (row == col) {
                continue;
            }
            const f64 scale = rows[row][col];
            for (size_t i = 0; i < 8; ++i) {
                rows[row][i] -= scale * rows[col][i];
            }
        }
    }
    std::array<f32, 16> result{};
    for (size_t row = 0; row < 4; ++row) {
        for (size_t col = 0; col < 4; ++col) {
            f64 value{};
            for (size_t i = 0; i < 4; ++i) {
                value += previous[row * 4 + i] * rows[i][col + 4];
            }
            result[row * 4 + col] = static_cast<f32>(value);
        }
    }
    if (!std::ranges::all_of(result, [](f32 value) { return std::isfinite(value); })) {
        return std::nullopt;
    }
    return result;
}

/// How far a reprojection moves the frame, as the largest NDC displacement it gives the far plane
/// over the frame's corners. Ordinary motion leaves this well inside the screen however fast the
/// camera turns; a cut throws the far plane across it or puts a corner behind the camera.
inline f32 OcarinaReprojectionReach(const std::array<f32, 16>& motion) {
    f32 reach = 0.0f;
    for (const f32 x : {-1.0f, 1.0f}) {
        for (const f32 y : {-1.0f, 1.0f}) {
            // The captured path keeps [-1, 1] clip depth, where 1 is the far plane.
            const f32 w = motion[12] * x + motion[13] * y + motion[14] + motion[15];
            if (!(w > 1e-6f)) {
                return std::numeric_limits<f32>::infinity();
            }
            const f32 ndc_x = (motion[0] * x + motion[1] * y + motion[2] + motion[3]) / w;
            const f32 ndc_y = (motion[4] * x + motion[5] * y + motion[6] + motion[7]) / w;
            reach = (std::max)(reach,
                               (std::max)(std::abs(ndc_x - x), std::abs(ndc_y - y)));
        }
    }
    return reach;
}

/// Half the screen. A cut puts a corner of the far plane behind the camera or throws it off the
/// frame, while a turn stays inside this even at a few frames per second.
inline constexpr f32 OcarinaCutReach = 1.0f;

/// The temporal upscalers keep their history across camera motion, because the motion pass supplies
/// the vectors for it; only a break in the frame sequence, or a frame the history cannot be warped
/// into, invalidates that history. Comparing the two cameras element by element cannot tell the two
/// apart: an absolute tolerance resets on every frame once an element reaches the hundreds, and a
/// relative one resets on any rotation, because the rotation terms are the small ones.
inline bool OcarinaHistoryReset(std::optional<u64> last_frame, u64 frame,
                                const std::optional<std::array<f32, 16>>& recorded_motion) {
    if (!last_frame || frame != *last_frame + 1 || !recorded_motion) {
        return true;
    }
    return OcarinaReprojectionReach(*recorded_motion) > OcarinaCutReach;
}

/// History is stale after a stall, but a machine that is merely slow has to keep accumulating, so
/// this limit sits well above a plausible frame time rather than at one.
inline constexpr f32 OcarinaHistoryStallMs = 1000.0f;

/// The FSR jitter for a phase (from 1) as a Halton (2, 3) offset in render pixels, applied to the
/// scene's viewport. AMD's own drivers (PAL) clip each viewport to an integer scissor that drops
/// the fraction of its right and bottom edges, so a negative offset loses the last column and row
/// of every jittered draw there; on those drivers the offsets stay in [0, 1) instead of
/// [-0.5, 0.5).
inline std::array<f32, 2> OcarinaJitter(u32 index, bool truncated_viewport_edges) {
    const auto halton = [](u32 value, u32 base) {
        f32 fraction = 1.0f;
        f32 result = 0.0f;
        while (value > 0) {
            fraction /= static_cast<f32>(base);
            result += fraction * static_cast<f32>(value % base);
            value /= base;
        }
        return result;
    };
    const f32 center = truncated_viewport_edges ? 0.0f : 0.5f;
    return {halton(index, 2) - center, halton(index, 3) - center};
}

} // namespace VideoCommon
