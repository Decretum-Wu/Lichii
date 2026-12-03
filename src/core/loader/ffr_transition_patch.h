// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstring>
#include <span>

#include "common/common_types.h"

namespace Loader::FfrTransitionPatch {

/// Final Fantasy Resonance's transition routine moves an item's owned pointer into [x29,#-64]
/// (main+0x164D6EC), walks it as a table pointer in the same item (main+0x164D8E8), and frees it in
/// the item's epilogue (main+0x164DA08). That pointer is the transition record array the loop itself
/// indexes through [x21,#0x158], so the free takes the array away from the records the remaining
/// items walk: the first word the game's allocator links into the freed block is record 0's table
/// pointer, and the next item reads that zero as a table and faults on [0 + field] - the
/// area-transition crash (#1222).
///
///   main+0x164DA00: ldur x0, [x29, #-64]      unchanged
///   main+0x164DA04: cbz  x0, <next item>      unchanged
///   main+0x164DA08: bl   <free>          -->  b    <next item>
///   main+0x164DA0C: b    <next item>          unchanged
///
/// The free is dropped rather than made conditional: the array stays allocated for the items that
/// still index it, and the epilogue's own continuation runs exactly as before. Nothing else in the
/// routine is touched, the pointer stays in x0 and the slot, and no new code is placed anywhere.
inline constexpr u32 SiteOffset = 0x164DA00; // ldur x0, [x29, #-64]
inline constexpr u32 LoadWord = 0xF85C03A0;  // ldur x0, [x29, #-64]
inline constexpr u32 SkipWord = 0xB4FFE160;  // cbz  x0, <next item>
inline constexpr u32 FreeWord = 0x97A9A5BC;  // bl   <free>
inline constexpr u32 NextWord = 0x17FFFF09;  // b    <next item>
inline constexpr u32 FreeOffset = 0xB70F8;   // the free trampoline the call reaches
inline constexpr u32 NextOffset = 0x164D630; // the loop's next item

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

/// What Apply found. `words_match` says whether the site held the analysed instructions, so a skip
/// can be told apart from a build this patch was not written for.
struct Result {
    u64 site{};
    bool words_match{};
    bool applied{};
};

/// Drops the epilogue's free of the moved-out pointer. `image` starts at the module and `text_location`
/// and `text_size` describe its .text segment. The site's four words, both branch targets and the
/// site's position inside .text are checked before anything is written.
inline Result Apply(std::span<u8> image, u64 text_location, u64 text_size) {
    Result result{};
    const u64 site = SiteOffset;
    if (text_location > image.size() || site + 16 > image.size() || text_size < 16) {
        return result;
    }
    const auto word = [image](u64 offset) {
        u32 value = 0;
        std::memcpy(&value, image.data() + offset, sizeof(value));
        return value;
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
    if (site < text_location || site + 16 > text_location + text_size) {
        return result;
    }
    const s64 delta = static_cast<s64>(NextOffset) - static_cast<s64>(site + 8);
    if (!FitsBranch(delta)) {
        return result;
    }
    const u32 branch = 0x14000000U | ((static_cast<u32>(delta) / 4U) & 0x03FFFFFFU);
    std::memcpy(image.data() + site + 8, &branch, sizeof(branch));
    result.site = site;
    result.applied = true;
    return result;
}

} // namespace Loader::FfrTransitionPatch
