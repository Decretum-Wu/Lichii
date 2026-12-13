// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <vector>

#include "core/guest_memory.h"
#include "video_core/textures/decoders.h"
#include "video_core/texture_cache/util.h"

namespace {

using VideoCommon::BufferImageCopy;
using VideoCommon::DownloadBand;
using VideoCommon::ImageInfo;
using VideoCommon::ImageType;
using VideoCommon::MakeDownloadBand;
using VideoCommon::SwizzleDownloadBand;
using VideoCore::Surface::PixelFormat;

constexpr DAddr ImageAddr = 0x8000'0000;

ImageInfo LinearInfo(u32 width, u32 height, u32 pitch) {
    ImageInfo info{};
    info.type = ImageType::Linear;
    info.format = PixelFormat::A8B8G8R8_UNORM;
    info.size = {width, height, 1};
    info.pitch = pitch;
    info.resources = {.levels = 1, .layers = 1};
    return info;
}

ImageInfo TiledInfo(u32 width, u32 height) {
    ImageInfo info{};
    info.type = ImageType::e2D;
    info.format = PixelFormat::A8B8G8R8_UNORM;
    info.size = {width, height, 1};
    info.resources = {.levels = 1, .layers = 1};
    return info;
}

TEST_CASE("A pitch-linear band covers the rows the read touches",
          "[video_core][texture_cache][download]") {
    const ImageInfo info = LinearInfo(64, 8, 256);
    // Rows 2 and 3: bytes [512, 1024).
    const auto band = MakeDownloadBand(info, ImageAddr, ImageAddr + 512, ImageAddr + 1024);
    REQUIRE(band.has_value());
    CHECK(band->copy.image_offset.y == 2);
    CHECK(band->copy.image_extent.height == 2);
    CHECK(band->copy.buffer_row_length == 64);
    CHECK(band->copy.buffer_offset == 0);
    CHECK(band->copy.buffer_size == 512);
    CHECK(band->guest_begin == ImageAddr + 512);
    CHECK(band->guest_end == ImageAddr + 1024);
}

TEST_CASE("A tiled band is whole GOB groups", "[video_core][texture_cache][download]") {
    // 64 texels of 4 bytes is 4 GOBs of 64 bytes: a group of 8 rows is 4 * 512 = 2048 bytes.
    const ImageInfo info = TiledInfo(64, 64);
    const auto band = MakeDownloadBand(info, ImageAddr, ImageAddr + 8, ImageAddr + 12);
    REQUIRE(band.has_value());
    CHECK(band->copy.image_offset.y == 0);
    CHECK(band->copy.image_extent.height == 8);
    CHECK(band->copy.buffer_row_length == 64);
    CHECK(band->copy.buffer_size == 8 * 64 * 4);
    CHECK(band->guest_begin == ImageAddr);
    CHECK(band->guest_end == ImageAddr + 2048);
    // A read starting in the second group stays in it.
    const auto second = MakeDownloadBand(info, ImageAddr, ImageAddr + 2048, ImageAddr + 2052);
    REQUIRE(second.has_value());
    CHECK(second->copy.image_offset.y == 8);
    CHECK(second->copy.image_extent.height == 8);
    CHECK(second->guest_begin == ImageAddr + 2048);
    CHECK(second->guest_end == ImageAddr + 4096);
}

TEST_CASE("Whole, outside and uncuttable ranges have no band",
          "[video_core][texture_cache][download]") {
    const ImageInfo info = TiledInfo(64, 64);
    const u64 size = VideoCommon::CalculateGuestSizeInBytes(info);
    // The whole image: the caller downloads it whole.
    CHECK_FALSE(MakeDownloadBand(info, ImageAddr, ImageAddr, ImageAddr + size));
    // Past the image, and nothing to read.
    CHECK_FALSE(MakeDownloadBand(info, ImageAddr, ImageAddr + size + 512, ImageAddr + size + 1024));
    CHECK_FALSE(MakeDownloadBand(info, ImageAddr, ImageAddr + 512, ImageAddr + 512));
    // Mips, layers and depth slices follow level 0 in the allocation: no band.
    ImageInfo mips = info;
    mips.resources.levels = 2;
    CHECK_FALSE(MakeDownloadBand(mips, ImageAddr, ImageAddr + 8, ImageAddr + 12));
    ImageInfo layers = info;
    layers.resources.layers = 2;
    CHECK_FALSE(MakeDownloadBand(layers, ImageAddr, ImageAddr + 8, ImageAddr + 12));
    ImageInfo volume = info;
    volume.size.depth = 2;
    CHECK_FALSE(MakeDownloadBand(volume, ImageAddr, ImageAddr + 8, ImageAddr + 12));
    // A pitch the guest did not give has no rows to cut.
    ImageInfo wide = LinearInfo(64, 8, 0);
    CHECK_FALSE(MakeDownloadBand(wide, ImageAddr, ImageAddr + 8, ImageAddr + 12));
}

TEST_CASE("A compressed image has no band", "[video_core][texture_cache][download]") {
    // A band is a range of texel rows; a BC image's rows are block rows and its texel extent is
    // not what its layout strides, so it keeps whole-image downloads.
    ImageInfo info = TiledInfo(64, 64);
    info.format = PixelFormat::BC1_RGBA_UNORM;
    CHECK_FALSE(MakeDownloadBand(info, ImageAddr, ImageAddr + 8, ImageAddr + 12));
    ImageInfo linear = info;
    linear.type = ImageType::Linear;
    linear.pitch = 512;
    CHECK_FALSE(MakeDownloadBand(linear, ImageAddr, ImageAddr + 8, ImageAddr + 12));
}

TEST_CASE("A band must own every byte in its guest span", "[video_core][texture_cache][download]") {
    auto info = TiledInfo(64, 64);
    info.block.depth = 1;
    CHECK_FALSE(MakeDownloadBand(info, ImageAddr, ImageAddr + 4096, ImageAddr + 4100));
    CHECK_FALSE(MakeDownloadBand(LinearInfo(60, 8, 256), ImageAddr, ImageAddr, ImageAddr + 4));
    CHECK_FALSE(MakeDownloadBand(TiledInfo(60, 64), ImageAddr, ImageAddr, ImageAddr + 4));
    CHECK_FALSE(MakeDownloadBand(TiledInfo(64, 11), ImageAddr, ImageAddr + 2048, ImageAddr + 2052));
}

TEST_CASE("A copied safe read-write preserves the whole destination before reading",
          "[video_core][texture_cache][download]") {
    struct Memory {
        enum { HAS_FLUSH_INVALIDATION = true };
        u8* GetSpan(u64, size_t) { return nullptr; }
        void FlushRegion(u64, size_t) { flushed = true; }
        void ReadBlock(u64, void*, size_t) { read_after_flush = flushed; }
        void WriteBlock(u64, const void*, size_t) { written = true; }
        void InvalidateRegion(u64, size_t) {}
        bool flushed{};
        bool read_after_flush{};
        bool written{};
    } memory;
    {
        Core::Memory::GuestMemoryScoped<Memory, u8, Core::Memory::SafeReadWrite> dest{
            memory, ImageAddr, 4};
        CHECK(memory.read_after_flush);
    }
    CHECK(memory.written);
    memory.flushed = false;
    Core::Memory::GuestMemory<Memory, u8, Core::Memory::SafeRead> source{memory, ImageAddr, 4};
    CHECK_FALSE(memory.flushed);
}

TEST_CASE("A band swizzle writes its rows and leaves the rest",
          "[video_core][texture_cache][download]") {
    const ImageInfo info = TiledInfo(64, 32);
    const u32 bpp = 4;
    const size_t level_bytes = VideoCommon::CalculateGuestSizeInBytes(info);
    const auto band = MakeDownloadBand(info, ImageAddr, ImageAddr + 2048, ImageAddr + 2052);
    REQUIRE(band.has_value());

    // The image's texels, row-major, as the GPU copy leaves them in staging.
    std::vector<u8> texels(64 * 32 * bpp);
    for (u32 row = 0; row < 32; ++row) {
        for (u32 column = 0; column < 64; ++column) {
            for (u32 byte = 0; byte < bpp; ++byte) {
                texels[row * 64 * bpp + column * bpp + byte] = static_cast<u8>(row);
            }
        }
    }
    // The whole image, then the band into a buffer that starts as noise.
    std::vector<u8> whole(level_bytes);
    Tegra::Texture::SwizzleTexture(whole, texels, bpp, 64, 32, 1, 0, 0, 1, false);
    std::vector<u8> banded(level_bytes, 0xEE);
    const std::span<const u8> band_rows{texels.data() + 8 * 64 * bpp, 8 * 64 * bpp};
    SwizzleDownloadBand(banded, band_rows, info, band->copy);

    const size_t band_begin = band->guest_begin - ImageAddr;
    const size_t band_end = band->guest_end - ImageAddr;
    CHECK(std::equal(banded.begin() + band_begin, banded.begin() + band_end,
                     whole.begin() + band_begin));
    CHECK(std::all_of(banded.begin(), banded.begin() + band_begin,
                      [](u8 byte) { return byte == 0xEE; }));
    CHECK(std::all_of(banded.begin() + band_end, banded.end(),
                      [](u8 byte) { return byte == 0xEE; }));
}

} // Anonymous namespace
