// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "video_core/renderer_vulkan/viewport_fixup.h"

namespace Vulkan {

TEST_CASE("Fitting an oversized viewport keeps a fractional clip edge", "[video_core][viewport]") {
    const float limit = GENERATE(4096.0f, 16384.0f, 32768.0f);
    const ViewportLimits limits{limit, limit, -2 * limit, 2 * limit - 1};
    const float extent = limit + 1;
    const float edge = GENERATE(0.25f, 0.75f);
    ViewportRect rect{edge - extent, edge, extent, -extent};

    const auto transform = FitViewport(rect, limits);
    REQUIRE(transform);
    CHECK(rect.x + rect.width == edge);
    CHECK(rect.y == edge);
    CHECK_FALSE(ExceedsLimits(rect, limits));

    const auto [sx, sy, ox, oy] = *transform;
    const float center = 1.0f + (1.0f - 2.0f * edge) / extent;
    CHECK((std::abs(std::fma(center, sx, ox)) > 1.0f) == (edge < 0.5f));
    CHECK((std::abs(std::fma(-center, sy, oy)) > 1.0f) == (edge < 0.5f));
}

TEST_CASE("Fitting a full target keeps its last column and row", "[video_core][viewport]") {
    const float limit = GENERATE(4096.0f, 16384.0f, 32768.0f);
    const ViewportLimits limits{limit, limit, -2 * limit, 2 * limit - 1};
    ViewportRect rect{-limit, limit, 2 * limit, -2 * limit};

    const auto transform = FitViewport(rect, limits);
    REQUIRE(transform);
    CHECK(rect.x + rect.width == limit);
    CHECK(rect.y == limit);
    CHECK_FALSE(ExceedsLimits(rect, limits));

    const auto [sx, sy, ox, oy] = *transform;
    const float last = (limit - 0.5f) / limit;
    CHECK(std::abs(std::fma(last, sx, ox)) < 1.0f);
    CHECK(std::abs(std::fma(-last, sy, oy)) < 1.0f);
}

} // namespace Vulkan
