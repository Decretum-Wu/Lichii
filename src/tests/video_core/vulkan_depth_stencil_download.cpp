// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/engines/maxwell_dma.h"
#include "video_core/renderer_vulkan/vk_depth_stencil_download.h"
#include "video_core/texture_cache/util.h"

TEST_CASE("D24S8 downloads place odd-sized mip and layer planes at disjoint aligned offsets",
          "[video_core][d24s8_download]") {
    const VkBufferImageCopy copy{
        .bufferOffset = 24,
        .bufferRowLength = 5,
        .bufferImageHeight = 3,
        .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 2, 1, 2},
        .imageOffset = {7, 9, 0},
        .imageExtent = {3, 1, 1},
    };
    const auto first = Vulkan::SplitD24S8Download(copy, 9, 16);
    const auto [depth, stencil] = first.copies;
    CHECK(first.texels == 6);
    CHECK(depth.bufferOffset == 16);
    CHECK(stencil.bufferOffset == 48);
    CHECK(first.End() == 56);
    CHECK(depth.imageSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
    CHECK(stencil.imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);
    for (const auto& plane : first.copies) {
        CHECK(plane.bufferRowLength == 0);
        CHECK(plane.bufferImageHeight == 0);
        CHECK(plane.imageSubresource.mipLevel == 2);
        CHECK(plane.imageSubresource.baseArrayLayer == 1);
        CHECK(plane.imageSubresource.layerCount == 2);
        CHECK(plane.imageOffset.x == 7);
        CHECK(plane.imageExtent.width == 3);
    }
    const auto next = Vulkan::SplitD24S8Download(copy, first.End(), 16);
    CHECK(next.copies[0].bufferOffset == 64);
}

TEST_CASE("D24S8 scatter skips the row and slice padding", "[video_core][d24s8_download]") {
    VkBufferImageCopy dst{
        .bufferOffset = 24,
        .bufferRowLength = 5,
        .bufferImageHeight = 3,
        .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 2},
        .imageOffset = {},
        .imageExtent = {3, 2, 1},
    };
    std::vector<VkBufferCopy> copies;
    Vulkan::AppendD24S8DownloadScatter(dst, 64, 8, copies);
    REQUIRE(copies.size() == 4);
    CHECK(copies[0].dstOffset == 32);
    CHECK(copies[1].dstOffset == 52);
    CHECK(copies[2].dstOffset == 92);
    CHECK(copies[3].dstOffset == 112);
    for (std::size_t i = 0; i < copies.size(); ++i) {
        CHECK(copies[i].srcOffset == 64 + i * 12);
        CHECK(copies[i].size == 12);
    }

    copies.clear();
    dst.bufferRowLength = 0;
    dst.bufferImageHeight = 0;
    Vulkan::AppendD24S8DownloadScatter(dst, 64, 8, copies);
    REQUIRE(copies.size() == 1);
    CHECK(copies[0].srcOffset == 64);
    CHECK(copies[0].dstOffset == 32);
    CHECK(copies[0].size == 48);
}

TEST_CASE("D24S8 DMA rejects pitches or origins that cut through a texel",
          "[video_core][d24s8_download]") {
    CHECK(Vulkan::IsD24S8DmaLayout(12, 16, 4));
    CHECK_FALSE(Vulkan::IsD24S8DmaLayout(12, 13, 4));
    CHECK_FALSE(Vulkan::IsD24S8DmaLayout(10, 16, 4));
    CHECK_FALSE(Vulkan::IsD24S8DmaLayout(12, 16, 2));
    CHECK_FALSE(Vulkan::IsD24S8DmaLayout(12, 8, 4));
    CHECK_FALSE(Vulkan::IsD24S8DmaLayout(0, 16, 4));
}

TEST_CASE("MaxwellDMA identity remap extracts element bytes per pixel safely",
          "[video_core][d24s8_download]") {
    using Remap = Tegra::Engines::MaxwellDMA::RemapConst;
    using Swizzle = Remap::Swizzle;

    auto make_remap = [](u32 comp_size, u32 num_src, u32 num_dst, Swizzle x, Swizzle y, Swizzle z,
                         Swizzle w) {
        Remap r{};
        r.component_size_minus_one.Assign(comp_size - 1);
        r.num_src_components_minus_one.Assign(num_src - 1);
        r.num_dst_components_minus_one.Assign(num_dst - 1);
        r.dst_x.Assign(x);
        r.dst_y.Assign(y);
        r.dst_z.Assign(z);
        r.dst_w.Assign(w);
        return r;
    };

    using RemapKind = Tegra::DMA::RemapKind;
    auto check_remap = [&](const Remap& r, u32 expected_bpp, RemapKind expected_kind) {
        const auto res = Tegra::Engines::MaxwellDMA::ClassifyAcceleratedRemap(r);
        REQUIRE(res.has_value());
        CHECK(res->bytes_per_pixel == expected_bpp);
        CHECK(res->kind == expected_kind);
    };

    // 1x4, 2x2, 4x1 all yield 4-byte identity copies (ignoring unused trailing swizzles).
    check_remap(
        make_remap(4, 1, 1, Swizzle::SRC_X, Swizzle::NO_WRITE, Swizzle::NO_WRITE, Swizzle::NO_WRITE),
        4U, RemapKind::Identity);
    check_remap(
        make_remap(2, 2, 2, Swizzle::SRC_X, Swizzle::SRC_Y, Swizzle::CONST_A, Swizzle::CONST_B), 4U,
        RemapKind::Identity);
    check_remap(make_remap(1, 4, 4, Swizzle::SRC_X, Swizzle::SRC_Y, Swizzle::SRC_Z, Swizzle::SRC_W),
                4U, RemapKind::Identity);
    check_remap(make_remap(4, 4, 4, Swizzle::SRC_X, Swizzle::SRC_Y, Swizzle::SRC_Z, Swizzle::SRC_W),
                16U, RemapKind::Identity);

    // 4x1B byte rotations: D24S8 -> S8D24 (0x03302103) and S8D24 -> D24S8.
    check_remap(make_remap(1, 4, 4, Swizzle::SRC_W, Swizzle::SRC_X, Swizzle::SRC_Y, Swizzle::SRC_Z),
                4U, RemapKind::RotateRight1);
    check_remap(make_remap(1, 4, 4, Swizzle::SRC_Y, Swizzle::SRC_Z, Swizzle::SRC_W, Swizzle::SRC_X),
                4U, RemapKind::RotateLeft1);

    // Other swizzles, component count mismatch, constant fill, and 3-byte elements decline.
    CHECK_FALSE(Tegra::Engines::MaxwellDMA::ClassifyAcceleratedRemap(
                    make_remap(1, 4, 4, Swizzle::SRC_Z, Swizzle::SRC_Y, Swizzle::SRC_X,
                               Swizzle::SRC_W))
                    .has_value());
    CHECK_FALSE(Tegra::Engines::MaxwellDMA::ClassifyAcceleratedRemap(
                    make_remap(4, 1, 1, Swizzle::CONST_A, Swizzle::NO_WRITE, Swizzle::NO_WRITE,
                               Swizzle::NO_WRITE))
                    .has_value());
    CHECK_FALSE(Tegra::Engines::MaxwellDMA::ClassifyAcceleratedRemap(
                    make_remap(1, 3, 4, Swizzle::SRC_X, Swizzle::SRC_Y, Swizzle::SRC_Z,
                               Swizzle::CONST_A))
                    .has_value());
    CHECK_FALSE(Tegra::Engines::MaxwellDMA::ClassifyAcceleratedRemap(
                    make_remap(3, 1, 1, Swizzle::SRC_X, Swizzle::NO_WRITE, Swizzle::NO_WRITE,
                               Swizzle::NO_WRITE))
                    .has_value());
}

TEST_CASE("DMA image copy layout handles identity remap with byte-unit pitch and bounds checks",
          "[video_core][d24s8_download]") {
    using VideoCore::Surface::PixelFormat;

    // Exact Metroid Prime 4 NS2E Scan Visor D24S8 crop: 288x241 at (606,301) from 1504x843, pitch 1152 B.
    Tegra::DMA::ImageOperand remap_img{};
    remap_img.bytes_per_pixel = 4;
    remap_img.params.width = 1504;
    remap_img.params.height = 843;
    remap_img.params.depth = 1;
    remap_img.params.origin.x.Assign(606);
    remap_img.params.origin.y.Assign(301);

    Tegra::DMA::ImageCopy remap_copy{.length_x = 288, .length_y = 241};
    Tegra::DMA::BufferOperand remap_buf{
        .pitch = 1152, .width = 288, .height = 241, .address = 0x210d769000ULL};

    const VideoCommon::Extent3D level{1504, 843, 1};
    REQUIRE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, remap_img,
                                             remap_copy, remap_buf));
    const auto copy = VideoCommon::MakeDmaBufferImageCopy(
        PixelFormat::D24_UNORM_S8_UINT, 0, 0, remap_copy, remap_buf, remap_img);
    CHECK(copy.buffer_row_length == 288);
    CHECK(copy.buffer_image_height == 241);
    CHECK(copy.buffer_size == 1152U * 241U);
    CHECK(copy.image_offset.x == 606);
    CHECK(copy.image_offset.y == 301);
    CHECK(copy.image_extent.width == 288);
    CHECK(copy.image_extent.height == 241);
    CHECK(Vulkan::IsD24S8DmaLayout(u64{remap_img.bytes_per_pixel} * remap_copy.length_x,
                                   remap_buf.pitch,
                                   u64{remap_img.bytes_per_pixel} * remap_img.params.origin.x.Value()));

    // Legacy non-remap (bytes_per_pixel = 1) produces identical BufferImageCopy.
    Tegra::DMA::ImageOperand raw_img = remap_img;
    raw_img.bytes_per_pixel = 1;
    raw_img.params.width = 1504 * 4;
    raw_img.params.origin.x.Assign(606 * 4);
    Tegra::DMA::ImageCopy raw_copy{.length_x = 288 * 4, .length_y = 241};
    const auto raw = VideoCommon::MakeDmaBufferImageCopy(
        PixelFormat::D24_UNORM_S8_UINT, 0, 0, raw_copy, remap_buf, raw_img);
    CHECK(raw.buffer_row_length == copy.buffer_row_length);
    CHECK(raw.image_offset.x == copy.image_offset.x);
    CHECK(raw.image_extent.width == copy.image_extent.width);

    // Padded pitch in bytes converts to padded texels without multiplying by operand_bpp.
    auto padded_buf = remap_buf;
    padded_buf.pitch = 1280;
    REQUIRE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, remap_img,
                                             remap_copy, padded_buf));
    const auto padded = VideoCommon::MakeDmaBufferImageCopy(
        PixelFormat::D24_UNORM_S8_UINT, 0, 0, remap_copy, padded_buf, remap_img);
    CHECK(padded.buffer_row_length == 320);
    CHECK(padded.image_extent.width == 288);

    // Reject out-of-bounds, unaligned pitch, undersized pitch, and compressed remap copies.
    auto oob_copy = remap_copy;
    oob_copy.length_x = 900;
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, remap_img,
                                                 oob_copy, remap_buf));
    auto bad_pitch = remap_buf;
    bad_pitch.pitch = 1150;
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, remap_img,
                                                 remap_copy, bad_pitch));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::BC7_UNORM, level, remap_img,
                                                 remap_copy, remap_buf));

    // RotateRight1 only accepts D24_UNORM_S8_UINT; RotateLeft1 only accepts S8_UINT_D24_UNORM.
    auto rot_r = remap_img;
    rot_r.remap = Tegra::DMA::RemapKind::RotateRight1;
    CHECK(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, rot_r,
                                           remap_copy, remap_buf));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::S8_UINT_D24_UNORM, level, rot_r,
                                                 remap_copy, remap_buf));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::A8B8G8R8_UNORM, level, rot_r,
                                                 remap_copy, remap_buf));

    auto rot_l = remap_img;
    rot_l.remap = Tegra::DMA::RemapKind::RotateLeft1;
    CHECK(VideoCommon::IsDmaImageCopyValid(PixelFormat::S8_UINT_D24_UNORM, level, rot_l,
                                           remap_copy, remap_buf));
    CHECK_FALSE(VideoCommon::IsDmaImageCopyValid(PixelFormat::D24_UNORM_S8_UINT, level, rot_l,
                                                 remap_copy, remap_buf));
}

TEST_CASE("MaxwellDMA WritesOfLaunch accounts for remap element size on block-linear to pitch",
          "[video_core][d24s8_download]") {
    using Launch = Tegra::Engines::MaxwellDMA::LaunchDMA;
    using Remap = Tegra::Engines::MaxwellDMA::RemapConst;

    std::array<u32, Tegra::Engines::MaxwellDMA::RegisterCount> regs{};
    auto write_reg = [&](size_t byte_offset, const auto& value) {
        std::memcpy(&regs[byte_offset / sizeof(u32)], &value, sizeof(value));
    };

    Launch launch{};
    launch.multi_line_enable.Assign(1);
    launch.src_memory_layout.Assign(Launch::MemoryLayout::BLOCKLINEAR);
    launch.dst_memory_layout.Assign(Launch::MemoryLayout::PITCH);
    launch.remap_enable.Assign(1);
    write_reg(0x300, launch);

    Remap remap{};
    remap.component_size_minus_one.Assign(3);
    remap.num_src_components_minus_one.Assign(0);
    remap.num_dst_components_minus_one.Assign(0);
    write_reg(0x700, remap);

    const u32 out_hi = 0x21U;
    const u32 out_lo = 0x0d769000U;
    write_reg(0x408, out_hi);
    write_reg(0x40C, out_lo);
    const s32 pitch = 512;
    write_reg(0x414, pitch);
    const u32 length = 288;
    write_reg(0x418, length);
    const u32 lines = 241;
    write_reg(0x41C, lines);

    const auto writes = Tegra::Engines::MaxwellDMA::WritesOfLaunch(regs);
    CHECK(writes.destination.address == 0x210d769000ULL);
    CHECK(writes.destination.size == u64{288} * 4 * 241);
}
