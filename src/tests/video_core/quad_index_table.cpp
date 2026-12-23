// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/renderer_vulkan/draw_params.h"
#include "video_core/renderer_vulkan/quad_index_table.h"

using Vulkan::QuadCount;
using Vulkan::QuadTableStart;

namespace {

/// The first vertex of each quad of the table, in QuadIndexBuffer::UpdateBuffer's order.
std::vector<u32> TableQuadVertices(u32 table_vertices, bool is_strip) {
    std::vector<u32> result;
    for (u32 part = 0; part < 4; ++part) {
        for (u32 quad = 0; quad < QuadCount(table_vertices, is_strip); ++quad) {
            result.push_back(part + quad * (is_strip ? 2 : 4));
        }
    }
    return result;
}

} // Anonymous namespace

TEST_CASE("Array quad draws start at their first vertex in the index table", "[quad_index_table]") {
    for (const bool is_strip : {false, true}) {
        const u32 step = is_strip ? 2 : 4;
        for (u32 first = 0; first < 12; ++first) {
            for (u32 count = 4; count < 24; ++count) {
                // The table holds the draw's vertices exactly, or more
                for (u32 table_vertices = first + count; table_vertices < first + count + 9;
                     ++table_vertices) {
                    CAPTURE(is_strip, first, count, table_vertices);
                    const auto table = TableQuadVertices(table_vertices, is_strip);
                    const size_t part_quads = table.size() / 4;
                    const size_t start = QuadTableStart(table_vertices, first, is_strip);
                    const u32 quads = QuadCount(count, is_strip);
                    REQUIRE(quads != 0);
                    REQUIRE(start + quads <= table.size());
                    // The draw doesn't run into the next part
                    REQUIRE(start / part_quads == (start + quads - 1) / part_quads);
                    bool matches = true;
                    for (u32 quad = 0; quad < quads; ++quad) {
                        matches &= table[start + quad] == first + quad * step;
                    }
                    REQUIRE(matches);
                }
            }
        }
    }
}

TEST_CASE("Quad counts of lists and strips", "[quad_index_table]") {
    for (u32 vertices = 0; vertices < 4; ++vertices) {
        CHECK(QuadCount(vertices, false) == 0);
        CHECK(QuadCount(vertices, true) == 0);
    }
    CHECK(QuadCount(4, false) == 1);
    CHECK(QuadCount(4, true) == 1);
    CHECK(QuadCount(11, false) == 2);
    CHECK(QuadCount(11, true) == 4);
}

TEST_CASE("Quad draws take their count from their quads", "[quad_index_table]") {
    using Topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    Tegra::Engines::Maxwell3D::DrawManager::State state{};
    for (const bool is_strip : {false, true}) {
        state.topology = is_strip ? Topology::QuadStrip : Topology::Quads;
        for (const bool is_indexed : {false, true}) {
            for (u32 count = 0; count < 12; ++count) {
                CAPTURE(is_strip, is_indexed, count);
                // The count of the other kind of draw is not used
                state.index_buffer.count = is_indexed ? count : 100;
                state.vertex_buffer.count = is_indexed ? 100 : count;
                const auto params = Vulkan::MakeDrawParams(state, 1, is_indexed);
                CHECK(params.is_indexed);
                CHECK(params.num_vertices == QuadCount(count, is_strip) * 6);
            }
        }
    }
}
