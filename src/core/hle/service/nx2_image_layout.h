// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <optional>
#include <span>

#include "common/alignment.h"
#include "common/common_types.h"
#include "video_core/framebuffer_config.h"

namespace Service {

// Pixel format IDs in InterModuleUserImagePreference word 6.
enum class Nx2NativeImageFormat : u32 {
    Rgba8 = 1,
    Rgb10A2 = 4,
    Rgba16Float = 5,
};

// The colour space of a presented native image. FP16 is linear scRGB by its format. RGB10A2 holds
// PQ BT.2020 only while the game was told the display is HDR: Fire Emblem: Fortune's Weave
// presents SDR in RGB10A2.
inline Tegra::ColorSpace Nx2NativeImageColorSpace(Nx2NativeImageFormat format, bool told_hdr) {
    switch (format) {
    case Nx2NativeImageFormat::Rgba16Float:
        return Tegra::ColorSpace::RGB709_Linear;
    case Nx2NativeImageFormat::Rgb10A2:
        return told_hdr ? Tegra::ColorSpace::RGB2020_PQ : Tegra::ColorSpace::RGB709;
    default:
        return Tegra::ColorSpace::RGB709;
    }
}

struct Nx2ImageLayout {
    u32 width;
    u32 height;
    u64 pitch;
    u32 block_height_log2;
    u64 size;
    u64 alignment;
};

// The GameChat camera pools (nn::chat::gsv 1211/1291) send the one image preference the gsv sizer
// treats as RGBA: words 0, 3 and 5 clear and word 1 set (0x1'00000000 as the first u64). It carries
// no pitch or block fields, only dimensions. Run over the console's sizer, the width pads to 16
// pixels, the height to 128 rows, an image is four bytes a pixel (at least 4 KiB) and images are
// spaced by 8 KiB multiples, all 4 KiB aligned. A 960x540 camera image is 960x640x4 = 0x258000
// bytes, the size a title's three-image pool asks gsv 1291 for.
struct Nx2ChatImageLayout {
    u32 width;
    u32 height;
    u64 size;
    u64 stride;
    u64 alignment;
};

inline std::optional<Nx2ChatImageLayout> Nx2CalculateChatImageLayout(const u32* preference) {
    if (preference[0] != 0 || preference[1] != 1 || preference[3] != 0 || preference[5] != 0) {
        return std::nullopt;
    }
    Nx2ChatImageLayout layout{};
    layout.width = (preference[2] & 0xFFF0) + 0x10;
    layout.height = ((preference[2] >> 16) & 0xFF80) + 0x80;
    const u64 pixels = u64{layout.width} * layout.height;
    if ((pixels >> 30) != 0) {
        return std::nullopt;
    }
    layout.size = std::max<u64>(pixels * 4, 0x1000);
    layout.stride = Common::AlignUp(layout.size, u64{0x2000});
    layout.alignment = 0x1000;
    return layout;
}

inline Nx2ImageLayout Nx2CalculateImageLayout(const u32* preference) {
    Nx2ImageLayout layout{};
    layout.width = (preference[2] & 0xFFFF) + 1;
    layout.height = (preference[2] >> 16) + 1;
    const u64 pitch_gobs = preference[5];
    const u32 block_height_log2 = preference[4];
    const u32 bytes_per_pixel =
        static_cast<Nx2NativeImageFormat>(preference[6]) == Nx2NativeImageFormat::Rgba16Float ? 8 : 4;
    if (block_height_log2 <= 8 && pitch_gobs >= (u64{layout.width} * bytes_per_pixel + 63) / 64 &&
        pitch_gobs <= 4096) {
        layout.pitch = pitch_gobs * 64;
        layout.block_height_log2 = block_height_log2;
    } else {
        layout.pitch = Common::AlignUp(u64{layout.width} * bytes_per_pixel, 64);
        layout.block_height_log2 = 7;
    }
    const u64 block_rows = u64{1} << layout.block_height_log2;
    layout.size = layout.pitch * Common::AlignUp(u64{layout.height}, block_rows);
    layout.alignment = std::max<u64>(64 * block_rows, 0x1000);
    return layout;
}

inline Nx2ImageLayout Nx2CalculateNativeImageRequirements(std::span<const u32, 16> preference,
                                                         u32 count) {
    auto layout = Nx2CalculateImageLayout(preference.data());
    if (count != 1 || preference[0] != 0 || preference[1] != 2 || preference[3] != 0 ||
        preference[4] < 3 || preference[4] > 8 ||
        (preference[6] != 1 && preference[6] != 4) ||
        (preference[7] != 1 && preference[7] != 2) ||
        layout.pitch != u64{preference[5]} * 64 ||
        std::any_of(preference.begin() + 8, preference.end(), [](u32 value) { return value != 0; })) {
        return layout;
    }
    // Both observed block-format variants allow page-aligned image base offsets, in RGBA8 and in
    // RGB10A2 (Star Fox's HDR window places its first image at offset 0x1000 of its pool).
    layout.alignment = 0x1000;
    return layout;
}

}
