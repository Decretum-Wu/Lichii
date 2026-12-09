// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/slot_vector.h"
#include "video_core/texture_cache/image_base.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/util.h"
#include "video_core/textures/texture.h"

namespace {

using VideoCommon::ImageBase;
using VideoCommon::ImageId;
using VideoCommon::ImageInfo;
using VideoCommon::ImageType;
using VideoCommon::IsReinterpretAlias;
using VideoCore::Surface::PixelFormat;

ImageInfo Info(PixelFormat format, u32 width, u32 height) {
    ImageInfo info;
    info.format = format;
    info.type = ImageType::e2D;
    info.size = {width, height, 1};
    info.block = {0, 4, 0};
    info.resources.levels = 1;
    info.resources.layers = 1;
    info.rescaleable = true;
    return info;
}

} // namespace

TEST_CASE("RGBA32 a quarter as wide aliases RGBA8 byte for byte", "[video_core][texture_cache]") {
    // Yo-kai Watch: a 2048x2048 RGBA8 screen also used as 512x2048 RGBA32.
    const ImageInfo rgba8 = Info(PixelFormat::A8B8G8R8_UNORM, 2048, 2048);
    for (const PixelFormat format : {PixelFormat::R32G32B32A32_FLOAT,
                                     PixelFormat::R32G32B32A32_UINT}) {
        const ImageInfo rgba32 = Info(format, 512, 2048);
        CHECK(IsReinterpretAlias(rgba8, rgba32));
        CHECK(IsReinterpretAlias(rgba32, rgba8));
    }
    CHECK(IsReinterpretAlias(Info(PixelFormat::R8_UNORM, 1024, 64),
                             Info(PixelFormat::A8B8G8R8_UNORM, 256, 64)));
}

TEST_CASE("Images with other bytes or layouts are not reinterpret aliases",
          "[video_core][texture_cache]") {
    const ImageInfo rgba8 = Info(PixelFormat::A8B8G8R8_UNORM, 2048, 2048);
    CHECK_FALSE(IsReinterpretAlias(rgba8, Info(PixelFormat::R32G32B32A32_FLOAT, 512, 1024)));
    CHECK_FALSE(IsReinterpretAlias(rgba8, Info(PixelFormat::R32G32B32A32_FLOAT, 256, 2048)));
    CHECK_FALSE(IsReinterpretAlias(rgba8, rgba8));
    CHECK_FALSE(IsReinterpretAlias(rgba8, Info(PixelFormat::R32G32_FLOAT, 1024, 2048)));
    // OpenGL copies SNORM through normalized values, which changes byte 0x80.
    CHECK_FALSE(IsReinterpretAlias(Info(PixelFormat::A8B8G8R8_SNORM, 2048, 2048),
                                   Info(PixelFormat::R32G32B32A32_FLOAT, 512, 2048)));
    CHECK_FALSE(IsReinterpretAlias(Info(PixelFormat::R8_UNORM, 8192, 2048),
                                   Info(PixelFormat::R32G32B32A32_FLOAT, 512, 2048)));

    ImageInfo other_block = Info(PixelFormat::R32G32B32A32_FLOAT, 512, 2048);
    other_block.block.height = 3;
    CHECK_FALSE(IsReinterpretAlias(rgba8, other_block));

    ImageInfo mipmapped = Info(PixelFormat::R32G32B32A32_FLOAT, 512, 2048);
    mipmapped.resources.levels = 2;
    CHECK_FALSE(IsReinterpretAlias(rgba8, mipmapped));
}

TEST_CASE("A reinterpret alias copies whole images in the destination's texels",
          "[video_core][texture_cache]") {
    Common::SlotVector<ImageBase> images;
    const ImageId rgba8 =
        images.insert(Info(PixelFormat::A8B8G8R8_UNORM, 2048, 2048), 0x408d00000, 0x10000000);
    const ImageId rgba32 =
        images.insert(Info(PixelFormat::R32G32B32A32_FLOAT, 512, 2048), 0x408d00000, 0x10000000);
    REQUIRE(AddImageAlias(images[rgba8], images[rgba32], rgba8, rgba32));

    const auto& into_rgba8 = images[rgba8].aliased_images;
    REQUIRE(into_rgba8.size() == 1);
    CHECK(into_rgba8[0].id == rgba32);
    REQUIRE(into_rgba8[0].copies.size() == 1);
    CHECK(into_rgba8[0].copies[0].extent.width == 2048);
    CHECK(into_rgba8[0].copies[0].extent.height == 2048);

    const auto& into_rgba32 = images[rgba32].aliased_images;
    REQUIRE(into_rgba32.size() == 1);
    CHECK(into_rgba32[0].id == rgba8);
    REQUIRE(into_rgba32[0].copies.size() == 1);
    CHECK(into_rgba32[0].copies[0].extent.width == 512);
    CHECK(into_rgba32[0].copies[0].extent.height == 2048);

    // A reinterpreted copy between scaled images would move the bytes it packs.
    CHECK_FALSE(images[rgba8].info.rescaleable);
    CHECK_FALSE(images[rgba32].info.rescaleable);
}

TEST_CASE("A packed texture header samples the texel's bits", "[video_core][texture_cache]") {
    using Tegra::Texture::ComponentType;
    using Tegra::Texture::TextureFormat;
    const auto tic = [](TextureFormat format, ComponentType type, bool packed) {
        Tegra::Texture::TICEntry entry{};
        entry.format.Assign(format);
        entry.r_type.Assign(type);
        entry.g_type.Assign(type);
        entry.b_type.Assign(type);
        entry.a_type.Assign(type);
        entry.packed.Assign(packed ? 1 : 0);
        return entry;
    };
    using VideoCommon::PixelFormatFromTIC;
    // Yo-kai Watch reads its RGBA8 sprite target packed, one 32-bit word a texel.
    CHECK(PixelFormatFromTIC(tic(TextureFormat::A8B8G8R8, ComponentType::UNORM, false)) ==
          PixelFormat::A8B8G8R8_UNORM);
    CHECK(PixelFormatFromTIC(tic(TextureFormat::A8B8G8R8, ComponentType::UNORM, true)) ==
          PixelFormat::R32_FLOAT);
    CHECK(PixelFormatFromTIC(tic(TextureFormat::R16G16B16A16, ComponentType::FLOAT, true)) ==
          PixelFormat::R32G32_FLOAT);
    CHECK(PixelFormatFromTIC(tic(TextureFormat::R32G32B32A32, ComponentType::UINT, true)) ==
          PixelFormat::R32G32B32A32_FLOAT);
    // No float view holds 1- or 2-byte texels' bits, and depth stays depth.
    CHECK(PixelFormatFromTIC(tic(TextureFormat::R8, ComponentType::UNORM, true)) ==
          PixelFormat::R8_UNORM);
    CHECK(PixelFormatFromTIC(tic(TextureFormat::Z32, ComponentType::FLOAT, true)) ==
          PixelFormat::D32_FLOAT);
}
