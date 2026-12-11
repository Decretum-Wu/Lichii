// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/texture_cache_base.h"

namespace {

using VideoCommon::DownloadRange;
using VideoCommon::Extent3D;
using VideoCommon::ImageType;
using VideoCommon::SupersedesDownload;
using VideoCore::Surface::PixelFormat;

constexpr DownloadRange Linear(DAddr addr, u64 size, u64 tick, u32 width, u32 height, u32 pitch) {
    return DownloadRange{
        .cpu_addr = addr,
        .size = size,
        .tick = tick,
        .format = PixelFormat::A8B8G8R8_UNORM,
        .type = ImageType::e2D,
        .extent = Extent3D{width, height, 1},
        .block = Extent3D{},
        .pitch = pitch,
        .levels = 1,
        .layers = 1,
        .tiled = false,
        .maxwell_gob = false,
        .sparse = false,
    };
}

constexpr DownloadRange Tiled(DAddr addr, u64 size, u64 tick, u32 width, u32 height) {
    return DownloadRange{
        .cpu_addr = addr,
        .size = size,
        .tick = tick,
        .format = PixelFormat::D24_UNORM_S8_UINT,
        .type = ImageType::e2D,
        .extent = Extent3D{width, height, 1},
        .block = Extent3D{4, 8, 1},
        .pitch = 0,
        .levels = 1,
        .layers = 1,
        .tiled = true,
        .maxwell_gob = false,
        .sparse = false,
    };
}

TEST_CASE("A grown pitch-linear image covers the older size's download",
          "[video_core][texture_cache][download]") {
    // One stride, one format, a texel extent no larger: every row the older copy writes sits inside
    // a row the newer copy writes.
    const DownloadRange older = Linear(0x1000, 1024, 10, 64, 4, 256);
    const DownloadRange newer = Linear(0x1000, 1536, 11, 64, 6, 256);
    CHECK(SupersedesDownload(newer, older));
    const DownloadRange wider = Linear(0x1000, 1536, 12, 80, 6, 256);
    CHECK(SupersedesDownload(wider, older));
    CHECK_FALSE(SupersedesDownload(older, newer));
}

TEST_CASE("A different pitch leaves both downloads", "[video_core][texture_cache][download]") {
    // The newer image's rows start at different offsets, so the older copy's bytes are not inside
    // them: 4-255 of the older row would keep stale data.
    const DownloadRange older = Linear(0x1000, 256, 10, 64, 1, 256);
    const DownloadRange newer = Linear(0x1000, 1024, 11, 1, 2, 512);
    CHECK_FALSE(SupersedesDownload(newer, older));
    CHECK_FALSE(SupersedesDownload(older, newer));
}

TEST_CASE("Two tiled widths share no rows", "[video_core][texture_cache][download]") {
    // MP4's Switch 2 Edition depth target: 3840x2160 and 2048x1152 D24S8 over one address. A
    // block-linear row's stride follows its width, so the smaller copy writes bytes the larger copy
    // leaves alone; both downloads stay.
    const DownloadRange smaller = Tiled(0x81067C0000, 3'686'400, 10, 2048, 1152);
    const DownloadRange larger = Tiled(0x81067C0000, 12'441'600, 11, 3840, 2160);
    CHECK_FALSE(SupersedesDownload(larger, smaller));
    CHECK_FALSE(SupersedesDownload(smaller, larger));
}

TEST_CASE("A taller tiled image covers one of its width", "[video_core][texture_cache][download]") {
    const DownloadRange older = Tiled(0x1000, 2048, 10, 512, 8);
    const DownloadRange newer = Tiled(0x1000, 4096, 11, 512, 16);
    CHECK(SupersedesDownload(newer, older));
    CHECK_FALSE(SupersedesDownload(older, newer));
}

TEST_CASE("Tiling, format and base address must agree", "[video_core][texture_cache][download]") {
    const DownloadRange tiled = Tiled(0x1000, 2048, 10, 512, 8);
    const DownloadRange linear = Linear(0x1000, 2048, 11, 512, 8, 2048);
    CHECK_FALSE(SupersedesDownload(linear, tiled));
    CHECK_FALSE(SupersedesDownload(tiled, linear));
    // A dozen bytes lower moves every row: a larger image elsewhere does not cover these bytes.
    const DownloadRange elsewhere = Linear(0x0F00, 4096, 11, 512, 8, 2048);
    CHECK_FALSE(SupersedesDownload(elsewhere, linear));
    DownloadRange other_format = Linear(0x1000, 4096, 11, 512, 8, 2048);
    other_format.format = PixelFormat::R32G32B32A32_FLOAT;
    CHECK_FALSE(SupersedesDownload(other_format, linear));
}

TEST_CASE("Mips, layers and slices keep both downloads", "[video_core][texture_cache][download]") {
    // Beyond level 0 and past the first layer the allocation strides by more than a row, so the
    // newer copy's rows do not line up with the older one's.
    DownloadRange older = Linear(0x1000, 1024, 10, 64, 4, 256);
    DownloadRange newer = Linear(0x1000, 2048, 11, 64, 8, 256);
    newer.levels = 2;
    CHECK_FALSE(SupersedesDownload(newer, older));
    newer.levels = 1;
    newer.layers = 2;
    CHECK_FALSE(SupersedesDownload(newer, older));
    newer.layers = 1;
    newer.extent.depth = 2;
    CHECK_FALSE(SupersedesDownload(newer, older));
}

TEST_CASE("A linear image without a pitch covers only its own width",
          "[video_core][texture_cache][download]") {
    // Packed texels: a wider image starts a new row sooner, so its rows are not the older's rows.
    const DownloadRange older = Linear(0x1000, 256, 10, 8, 8, 0);
    const DownloadRange newer = Linear(0x1000, 512, 11, 16, 8, 0);
    CHECK_FALSE(SupersedesDownload(newer, older));
}

TEST_CASE("A covering image writes the same bytes of an equal range",
          "[video_core][texture_cache][download]") {
    // One resource registered twice: both copies write identical bytes, so the newer one landing
    // them is enough.
    const DownloadRange older = Linear(0x1000, 1024, 10, 64, 4, 256);
    const DownloadRange newer = Linear(0x1000, 1024, 11, 64, 4, 256);
    CHECK(SupersedesDownload(newer, older));
    CHECK_FALSE(SupersedesDownload(older, newer));
    // Different formats write different bytes into the one range: both are kept.
    DownloadRange other_format = newer;
    other_format.format = PixelFormat::R32G32B32A32_FLOAT;
    CHECK_FALSE(SupersedesDownload(other_format, older));
}

TEST_CASE("The older image never covers the newer one's download",
          "[video_core][texture_cache][download]") {
    const DownloadRange older = Linear(0x1000, 2048, 7, 64, 8, 256);
    const DownloadRange newer = Linear(0x1000, 1024, 8, 64, 4, 256);
    CHECK_FALSE(SupersedesDownload(older, newer));
}

TEST_CASE("A partial cover leaves both downloads", "[video_core][texture_cache][download]") {
    const DownloadRange older = Linear(0x1000, 1024, 10, 64, 4, 256);
    const DownloadRange overlapping = Linear(0x1200, 1024, 11, 64, 4, 256);
    CHECK_FALSE(SupersedesDownload(overlapping, older));
    CHECK_FALSE(SupersedesDownload(older, overlapping));
}

TEST_CASE("At one tick only the larger image covers", "[video_core][texture_cache][download]") {
    const DownloadRange smaller = Linear(0x1000, 1024, 10, 64, 4, 256);
    const DownloadRange larger = Linear(0x1000, 2048, 10, 64, 8, 256);
    CHECK(SupersedesDownload(larger, smaller));
    CHECK_FALSE(SupersedesDownload(smaller, larger));
}

TEST_CASE("A sparse image keeps its own download", "[video_core][texture_cache][download]") {
    // A sparse image's guest range is a reservation its segments are mapped into: it does not
    // describe contiguous bytes.
    DownloadRange older = Linear(0x1000, 1024, 10, 64, 4, 256);
    older.sparse = true;
    const DownloadRange newer = Linear(0x1000, 2048, 11, 64, 8, 256);
    CHECK_FALSE(SupersedesDownload(newer, older));
    CHECK_FALSE(SupersedesDownload(older, newer));
}

TEST_CASE("Disjoint images leave both downloads", "[video_core][texture_cache][download]") {
    const DownloadRange first = Linear(0x1000, 1024, 10, 64, 4, 256);
    const DownloadRange second = Linear(0x2000, 1024, 11, 64, 4, 256);
    CHECK_FALSE(SupersedesDownload(second, first));
    CHECK_FALSE(SupersedesDownload(first, second));
}

} // Anonymous namespace
