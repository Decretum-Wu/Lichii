// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>

#include "common/common_types.h"
#include "video_core/engines/maxwell_3d.h"

// The guest's viewport transform has no size limit, while a Vulkan viewport must lie within
// maxViewportDimensions and viewportBoundsRange. Games zoom into a small region with a viewport
// many times the render target's size: Mario Tennis Fever's occlusion tests draw through
// viewports 186325 pixels wide, beyond the 32768 Intel allows, and the Intel Windows driver hangs
// the GPU on them. A pipeline that may meet such a viewport gets the viewport fixup: its last
// stage before rasterization moves Position.xy into the clip space of a legal viewport that
// covers the same pixels of any render target, so the draw lands where the guest's would.

namespace Vulkan {

/// Viewports the fixup covers; Shader::Backend::SPIRV::NUM_VIEWPORT_FIXUPS.
constexpr size_t NumViewportFixups = 4;

/// The device's viewport limits.
struct ViewportLimits {
    f32 max_width;
    f32 max_height;
    f32 bounds_min;
    f32 bounds_max;
};

/// A viewport as Vulkan takes it: origin and signed size, in pixels.
struct ViewportRect {
    f32 x;
    f32 y;
    f32 width;
    f32 height;
};

/// Guest viewport `index` in host pixels, as GetViewportState sets it before a y negation (which
/// covers the same pixels).
inline ViewportRect GuestViewportRect(const Tegra::Engines::Maxwell3D::Regs& regs, size_t index,
                                      f32 scale) {
    using Maxwell = Tegra::Engines::Maxwell3D::Regs;
    const auto& src = regs.viewport_transform[index];
    const auto conv = [scale](f32 value) {
        f32 new_value = value * scale;
        if (scale < 1.0f) {
            const bool sign = std::signbit(value);
            new_value = std::round(std::abs(new_value));
            new_value = sign ? -new_value : new_value;
        }
        return new_value;
    };
    ViewportRect rect{
        .x = conv(src.translate_x - src.scale_x),
        .y = conv(src.translate_y - src.scale_y),
        .width = conv(src.scale_x * 2.0f),
        .height = conv(src.scale_y * 2.0f),
    };
    if (regs.window_origin.mode != Maxwell::WindowOrigin::Mode::UpperLeft) {
        // Flip by surface clip height
        rect.y += conv(static_cast<f32>(regs.surface_clip.height));
        rect.height = -rect.height;
    }
    return rect;
}

/// A finite viewport beyond the limits. One that isn't finite is left to the clamp.
inline bool ExceedsLimits(const ViewportRect& rect, const ViewportLimits& limits) {
    if (!std::isfinite(rect.x) || !std::isfinite(rect.y) || !std::isfinite(rect.width) ||
        !std::isfinite(rect.height)) {
        return false;
    }
    const auto exceeds = [&](f32 origin, f32 extent, f32 max_extent) {
        const f32 low = (std::min)(origin, origin + extent);
        const f32 high = (std::max)(origin, origin + extent);
        return std::abs(extent) > max_extent || low < limits.bounds_min ||
               high > limits.bounds_max;
    };
    return exceeds(rect.x, rect.width, limits.max_width) ||
           exceeds(rect.y, rect.height, limits.max_height);
}

/// Whether a viewport the fixup covers is beyond the limits at the given resolution scale.
inline bool NeedsViewportFixup(const Tegra::Engines::Maxwell3D::Regs& regs,
                               const ViewportLimits& limits, f32 scale) {
    if (!regs.viewport_scale_offset_enabled) {
        return false;
    }
    for (size_t index = 0; index < NumViewportFixups; ++index) {
        if (ExceedsLimits(GuestViewportRect(regs, index, scale), limits)) {
            return true;
        }
    }
    return false;
}

/// For a viewport beyond the limits: make `rect` a legal viewport that covers the same pixels of
/// any render target, and return the clip space transform (sx, sy, ox, oy) that draws through it
/// (ViewportFixupLayout). Only an axis beyond the limits is refitted. Pixels left of or above 0
/// don't exist, so its legal viewport starts at the guest's start or at 0 (at -1 when the guest's
/// lies wholly before 0, to draw nothing), and it ends at the guest's end or where the limits do.
inline std::optional<std::array<f32, 4>> FitViewport(ViewportRect& rect,
                                                     const ViewportLimits& limits) {
    if (!ExceedsLimits(rect, limits)) {
        return std::nullopt;
    }
    struct Axis {
        f32 origin;
        f32 extent;
        f32 scale;
        f32 offset;
    };
    // Pixel p = center + ndc * half, before and after: ndc' = ndc * scale + offset.
    const auto fit = [&limits](f32 origin, f32 extent, f32 max_extent, bool keep_sign) {
        const double low = (std::min)(origin, origin + extent);
        const double high = (std::max)(origin, origin + extent);
        const double bounds_min = limits.bounds_min;
        const double bounds_max = limits.bounds_max;
        // A legal axis is left as it is. A width that isn't positive (or a zero height) would be
        // replaced by the clamp, so it is refitted, which keeps its mapping in the transform.
        const bool legal_extent = keep_sign ? extent != 0.0f : extent > 0.0f;
        if (legal_extent && std::abs(extent) <= max_extent && low >= bounds_min &&
            high <= bounds_max) {
            return Axis{.origin = origin, .extent = extent, .scale = 1.0f, .offset = 0.0f};
        }
        const double first_pixel = high > 0.0 ? 0.0 : -1.0;
        const double new_low =
            std::clamp(low, (std::max)(first_pixel, bounds_min), bounds_max - 1.0);
        const double new_high =
            std::clamp(high, new_low + 1.0, (std::min)(new_low + max_extent, bounds_max));
        const bool negative = keep_sign && extent < 0.0f;
        const double new_extent = negative ? new_low - new_high : new_high - new_low;
        const double new_origin = negative ? new_high : new_low;
        const double half = static_cast<double>(extent) / 2.0;
        const double center = static_cast<double>(origin) + half;
        const double new_half = new_extent / 2.0;
        const double new_center = new_origin + new_half;
        return Axis{
            .origin = static_cast<f32>(new_origin),
            .extent = static_cast<f32>(new_extent),
            .scale = static_cast<f32>(half / new_half),
            .offset = static_cast<f32>((center - new_center) / new_half),
        };
    };
    // Vulkan takes only a positive width; a negative height flips y (VK_KHR_maintenance1).
    const Axis x = fit(rect.x, rect.width, limits.max_width, false);
    const Axis y = fit(rect.y, rect.height, limits.max_height, true);
    rect = ViewportRect{.x = x.origin, .y = y.origin, .width = x.extent, .height = y.extent};
    return std::array<f32, 4>{x.scale, y.scale, x.offset, y.offset};
}

} // namespace Vulkan
