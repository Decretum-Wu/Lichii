// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "core/loader/ffr_transition_patch.h"

namespace {
using namespace Loader::FfrTransitionPatch;

constexpr u32 Captured[4] = {LoadWord, SkipWord, FreeWord, NextWord};

/// The transition epilogue as Final Fantasy Resonance 1.0.1 has it, inside a .text of the given size.
struct World {
    u64 text_size;
    std::vector<u8> image;

    explicit World(u64 text, u64 image_size = 0)
        : text_size(text), image(image_size != 0 ? image_size : text, 0) {
        std::memcpy(image.data() + SiteOffset, Captured, sizeof(Captured));
    }

    Result Apply() {
        return Loader::FfrTransitionPatch::Apply(image, 0, text_size);
    }
    u32 Word(u64 offset) const {
        u32 value = 0;
        std::memcpy(&value, image.data() + offset, sizeof(value));
        return value;
    }
};

s64 BranchTarget(u64 pc, u32 instruction) {
    return static_cast<s64>(pc) + BranchOffset(instruction);
}
} // namespace

TEST_CASE("FFR transition fix drops the epilogue's free", "[core][loader]") {
    World world(0x2000000);
    const Result patch = world.Apply();
    REQUIRE(patch.applied);
    REQUIRE(patch.words_match);
    REQUIRE(patch.site == SiteOffset);

    // The call becomes a branch to the loop's next item, and the rest of the epilogue is untouched.
    const u32 site = world.Word(SiteOffset + 8);
    REQUIRE((site & 0xFC000000U) == 0x14000000U);
    REQUIRE(BranchTarget(SiteOffset + 8, site) == static_cast<s64>(NextOffset));
    REQUIRE(world.Word(SiteOffset) == LoadWord);
    REQUIRE(world.Word(SiteOffset + 4) == SkipWord);
    REQUIRE(world.Word(SiteOffset + 12) == NextWord);
}

TEST_CASE("FFR transition fix leaves another build alone", "[core][loader]") {
    // A different free call means a different build.
    World other(0x2000000);
    const u32 moved = 0x97A9A5C0;
    std::memcpy(other.image.data() + SiteOffset + 8, &moved, sizeof(moved));
    REQUIRE_FALSE(other.Apply().applied);
    REQUIRE_FALSE(other.Apply().words_match);

    // A different loop target would mean the epilogue is not the analysed one.
    World other_next(0x2000000);
    const u32 moved_next = 0x17FFFF0B;
    std::memcpy(other_next.image.data() + SiteOffset + 12, &moved_next, sizeof(moved_next));
    REQUIRE_FALSE(other_next.Apply().applied);

    // The epilogue has to be inside .text.
    World tiny(0x164DA0C, 0x164DA20);
    REQUIRE_FALSE(tiny.Apply().applied);
}

TEST_CASE("FFR transition fix writes nothing when it skips", "[core][loader]") {
    World world(0x2000000);
    const u32 moved = 0x97A9A5C0;
    std::memcpy(world.image.data() + SiteOffset + 8, &moved, sizeof(moved));
    const std::vector<u8> before = world.image;
    REQUIRE_FALSE(world.Apply().applied);
    REQUIRE(world.image == before);
}
