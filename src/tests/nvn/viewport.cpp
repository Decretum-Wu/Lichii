// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/nvn/nvn_viewport.h"

TEST_CASE("NVN draw: viewport and winding rules of the window origin", "[nvn]") {
    using Vulkan::Nvn::PresentFlipsY;
    using Vulkan::Nvn::ToVulkanViewport;
    using Vulkan::Nvn::ViewportRect;
    using Vulkan::Nvn::VulkanFrontFaceCcw;

    const ViewportRect full{0.0f, 0.0f, 1440.0f, 810.0f};
    for (const bool lower_left : {false, true}) {
        const ViewportRect v = ToVulkanViewport(full, lower_left);
        CHECK(v.x == 0.0f);
        CHECK(v.y == (lower_left ? 0.0f : 810.0f));
        CHECK(v.width == 1440.0f);
        CHECK(v.height == (lower_left ? 810.0f : -810.0f));
    }

    const ViewportRect sub{10.0f, 100.0f, 200.0f, 300.0f};
    const ViewportRect upper = ToVulkanViewport(sub, false);
    CHECK(upper.y == 400.0f);
    CHECK(upper.height == -300.0f);
    const ViewportRect lower = ToVulkanViewport(sub, true);
    CHECK(lower.y == 100.0f);
    CHECK(lower.height == 300.0f);

    const ViewportRect inverted = ToVulkanViewport(sub, false, true);
    CHECK(inverted.y == 100.0f);
    CHECK(inverted.height == 300.0f);

    CHECK(PresentFlipsY(0));
    CHECK_FALSE(PresentFlipsY(1));

    CHECK(VulkanFrontFaceCcw(true, false));
    CHECK_FALSE(VulkanFrontFaceCcw(false, false));
    CHECK_FALSE(VulkanFrontFaceCcw(true, true));
    CHECK(VulkanFrontFaceCcw(false, true));
    for (const bool lower_left : {false, true}) {
        const bool positive_height = ToVulkanViewport(full, lower_left).height > 0.0f;
        CHECK(positive_height == lower_left);
        const float sign = positive_height ? 1.0f : -1.0f;
        const float fb[3][2]{{0.0f, -sign}, {1.0f, -sign}, {0.0f, sign}};
        float area = 0.0f;
        for (int i = 0; i < 3; ++i) {
            const int j = (i + 1) % 3;
            area += fb[i][0] * fb[j][1] - fb[j][0] * fb[i][1];
        }
        area *= -0.5f;
        CHECK((area > 0.0f) == VulkanFrontFaceCcw(true, positive_height));
    }
    CHECK_FALSE(VulkanFrontFaceCcw(true, false, true));
}
