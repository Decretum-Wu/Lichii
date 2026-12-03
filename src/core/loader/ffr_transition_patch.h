// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <span>

#include "common/alignment.h"
#include "common/common_types.h"

namespace Loader::FfrTransitionPatch {

/// Final Fantasy Resonance's transition routine moves an item's owned pointer into [x29,#-64]
/// (main+0x164D6EC), walks it as a table pointer in the same item (main+0x164D8E8), and frees it in
/// the item's epilogue (main+0x164DA08) without clearing the slot. A later item that reaches the
/// epilogue without a move-out then walks or frees that stale pointer, which is the area-transition
/// crash (#1222). The patch clears the slot before the free, so a later item falls back to its inline
/// buffer exactly as an item with nothing to free does.
///
///   main+0x164DA00: ldur x0, [x29, #-64]      unchanged
///   main+0x164DA04: cbz  x0, <next item>      unchanged
///   main+0x164DA08: bl   <free>          -->  bl   <stub>
///   main+0x164DA0C: b    <next item>          unchanged
///   stub (zero padding inside the last page of .text, before the next segment):
///                   stur xzr, [x29, #-64]
///                   b    <free>                     two words, when the free is in branch reach
///                    or
///                   adrp x16, <page of free>
///                   add  x16, x16, <offset of free>
///                   br   x16                        four words, always in reach of the free
///
/// The bl sets the link register to the instruction after it and the stub only branches, so the free
/// returns to the epilogue's `b <next item>` exactly as it did before the patch. x0 (the pointer the
/// free takes by value), sp, x29, the flags and the return address are untouched; the stub uses x16,
/// a caller-saved scratch register.
inline constexpr u32 SiteOffset = 0x164DA00;  // ldur x0, [x29, #-64]
inline constexpr u32 LoadWord = 0xF85C03A0;   // ldur x0, [x29, #-64]
inline constexpr u32 SkipWord = 0xB4FFE160;   // cbz  x0, <next item>
inline constexpr u32 FreeWord = 0x97A9A5BC;   // bl   <free>
inline constexpr u32 NextWord = 0x17FFFF09;   // b    <next item>
inline constexpr u32 FreeOffset = 0xB70F8;    // the free trampoline the call reaches
inline constexpr u32 NextOffset = 0x164D630;  // the loop's next item
inline constexpr u32 ClearWord = 0xF81C03BF;  // stur xzr, [x29, #-64]
inline constexpr u32 BranchWord = 0xD61F0200; // br   x16
inline constexpr u32 LongStubSize = 4 * sizeof(u32);
inline constexpr u32 ShortStubSize = 2 * sizeof(u32);

/// The signed byte offset a b/bl reaches, relative to its own address.
inline s64 BranchOffset(u32 instruction) {
    s64 offset = static_cast<s64>(instruction & 0x03FFFFFFU);
    if ((offset & (s64{1} << 25)) != 0) {
        offset -= s64{1} << 26;
    }
    return offset * 4;
}

inline bool FitsBranch(s64 delta) {
    const s64 instructions = delta / 4;
    return instructions >= -(s64{1} << 25) && instructions < (s64{1} << 25);
}

/// adrp x16, <the page holding target>, from `pc`; the caller adds the page offset with `add`.
inline u32 AdrpPageWord(u64 pc, u64 target) {
    const s64 page_delta =
        static_cast<s64>(target & ~u64{0xFFF}) - static_cast<s64>(pc & ~u64{0xFFF});
    const s64 pages = page_delta / 0x1000;
    const u32 immlo = static_cast<u32>(pages) & 3U;
    const u32 immhi = (static_cast<u32>(pages) >> 2) & 0x7FFFFU;
    return 0x90000010U | (immlo << 29) | (immhi << 5); // adrp x16
}

/// What Apply found. `cave` is the padding after .text whether or not it was used, and
/// `words_match` says whether the site held the analysed instructions, so a skip can be told apart
/// from a different build.
struct Result {
    u64 site{};
    u64 stub{};
    u64 cave{};
    bool words_match{};
    bool applied{};
    bool long_stub{};
};

/// Clears the moved-out slot before the free. `image` starts at the module; `text_location`,
/// `text_size` and `text_executable_end` describe the loader's .text segment (its size rounded to the
/// page the kernel maps RX), and `next_segment` is the offset of the segment after it. The site's four
/// words, the padding and every branch are checked before anything is written, so a version whose
/// code or layout differs is left untouched.
inline Result Apply(std::span<u8> image, u64 text_location, u64 text_size, u64 text_executable_end,
                    u64 next_segment) {
    Result result{};
    const u64 site = SiteOffset;
    result.cave = Common::AlignUp(text_location + text_size, sizeof(u32));
    if (text_location > image.size() || site + 16 > image.size() || text_size < 16 ||
        text_location > text_executable_end) {
        return result;
    }
    const u64 text_end = text_location + text_size;
    // The epilogue and the free the stub reaches have to be inside .text for the patch to mean
    // anything.
    if (site < text_location || site + 16 > text_end || FreeOffset < text_location ||
        FreeOffset + 4 > text_end) {
        return result;
    }
    const auto word = [image](u64 offset) {
        u32 value = 0;
        std::memcpy(&value, image.data() + offset, sizeof(value));
        return value;
    };
    const auto write = [image](u64 offset, u32 value) {
        std::memcpy(image.data() + offset, &value, sizeof(value));
    };
    if (word(site) != LoadWord || word(site + 4) != SkipWord || word(site + 8) != FreeWord ||
        word(site + 12) != NextWord) {
        return result;
    }
    result.words_match = true;
    const s64 free_target = static_cast<s64>(site + 8) + BranchOffset(word(site + 8));
    const s64 next_target = static_cast<s64>(site + 12) + BranchOffset(word(site + 12));
    if (free_target != FreeOffset || next_target != NextOffset) {
        return result;
    }

    // The padding after .text is mapped with it, but only up to the page the kernel maps executable.
    const u64 stub = result.cave;
    const u64 cave_end = (std::min)({next_segment, u64{image.size()}, text_executable_end});
    if (stub < text_end || stub > cave_end) {
        return result;
    }
    const u64 room = cave_end - stub;
    const auto zero_from = [&image](u64 from, u64 size) {
        for (u64 at = from; at < from + size; ++at) {
            if (image[at] != 0) {
                return false;
            }
        }
        return true;
    };
    // The site's bl must reach the stub; the stub reaches the free directly when it can, and through
    // adrp+br otherwise.
    const s64 call_delta = static_cast<s64>(stub) - static_cast<s64>(site + 8);
    if (!FitsBranch(call_delta)) {
        return result;
    }
    const s64 free_delta = static_cast<s64>(FreeOffset) - static_cast<s64>(stub + 4);
    const bool short_fits = room >= ShortStubSize && zero_from(stub, ShortStubSize) &&
                            FitsBranch(free_delta);
    const bool long_fits = room >= LongStubSize && zero_from(stub, LongStubSize);
    if (short_fits) {
        write(stub, ClearWord);
        write(stub + 4, 0x14000000U | ((static_cast<u32>(free_delta) / 4U) & 0x03FFFFFFU));
        result.long_stub = false;
    } else if (long_fits) {
        write(stub, ClearWord);
        write(stub + 4, AdrpPageWord(stub + 4, FreeOffset));
        write(stub + 8, 0x91000210U | ((FreeOffset & 0xFFF) << 10)); // add x16, x16, #offset
        write(stub + 12, BranchWord);
        result.long_stub = true;
    } else {
        return result;
    }
    write(site + 8, 0x94000000U | ((static_cast<u32>(call_delta) / 4U) & 0x03FFFFFFU));
    result.site = site;
    result.stub = stub;
    result.applied = true;
    return result;
}

} // namespace Loader::FfrTransitionPatch
