// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "common/alignment.h"
#include "core/loader/ffr_transition_patch.h"

namespace {
using namespace Loader::FfrTransitionPatch;

constexpr u64 ImageSize = 0x9800000;

/// The transition epilogue as Final Fantasy Resonance 1.0.1 has it, from the captured module.
struct World {
    std::vector<u8> image = std::vector<u8>(ImageSize, 0);
    u64 text_location{0};
    u64 text_size{0x9000000};
    u64 next_segment{0x9001000};

    World() {
        const std::array<u32, 4> words{LoadWord, SkipWord, FreeWord, NextWord};
        std::memcpy(image.data() + SiteOffset, words.data(), sizeof(words));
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

TEST_CASE("FFR transition fix patches the analysed epilogue", "[core][loader]") {
    World world;
    const Result patch = Apply(world.image, world.text_location, world.text_size, world.next_segment);
    REQUIRE(patch.applied);
    REQUIRE(patch.stub == Common::AlignUp(world.text_location + world.text_size, 4));

    // The call site reaches the stub and keeps its four-instruction shape.
    const u32 call = world.Word(SiteOffset + 8);
    REQUIRE((call & 0xFC000000U) == 0x94000000U);
    REQUIRE(BranchTarget(SiteOffset + 8, call) == static_cast<s64>(patch.stub));
    REQUIRE(world.Word(SiteOffset) == LoadWord);
    REQUIRE(world.Word(SiteOffset + 4) == SkipWord);
    REQUIRE(world.Word(SiteOffset + 12) == NextWord);

    // The stub clears the moved-out slot, then branches to the free through x16.
    REQUIRE(world.Word(patch.stub) == ClearWord);
    const u32 adrp = world.Word(patch.stub + 4);
    REQUIRE((adrp & 0x9F00001FU) == 0x90000010U); // adrp x16
    const u32 add = world.Word(patch.stub + 8);
    REQUIRE((add & 0xFFC003FFU) == 0x91000210U); // add x16, x16, #imm
    REQUIRE(((add >> 10) & 0xFFFU) == (FreeOffset & 0xFFFU));
    REQUIRE(world.Word(patch.stub + 12) == BranchWord);
}

TEST_CASE("FFR transition fix shortens its stub when the free is in reach", "[core][loader]") {
    // A small .text leaves the free within a direct branch, so the stub needs only two words.
    World world;
    world.text_size = 0x1001000;
    world.next_segment = world.text_size + 0x1000;
    const Result patch = Apply(world.image, world.text_location, world.text_size, world.next_segment);
    REQUIRE(patch.applied);
    REQUIRE_FALSE(patch.long_stub);
    REQUIRE(world.Word(patch.stub) == ClearWord);
    const u32 branch = world.Word(patch.stub + 4);
    REQUIRE((branch & 0xFC000000U) == 0x14000000U);
    REQUIRE(BranchTarget(patch.stub + 4, branch) == static_cast<s64>(FreeOffset));
}

TEST_CASE("FFR transition fix leaves another build alone", "[core][loader]") {
    // A different free call means a different build, and the padding check covers a different layout.
    World other;
    const u32 moved = 0x97A9A5C0;
    std::memcpy(other.image.data() + SiteOffset + 8, &moved, sizeof(moved));
    REQUIRE_FALSE(Apply(other.image, other.text_location, other.text_size, other.next_segment).applied);

    World dirty;
    dirty.image[Common::AlignUp(dirty.text_location + dirty.text_size, 4) + 2] = 0x5A;
    REQUIRE_FALSE(Apply(dirty.image, dirty.text_location, dirty.text_size, dirty.next_segment).applied);

    World tight;
    tight.next_segment = Common::AlignUp(tight.text_location + tight.text_size, 4) + 4;
    REQUIRE_FALSE(Apply(tight.image, tight.text_location, tight.text_size, tight.next_segment).applied);

    World far;
    far.text_size = 0x20000000;
    REQUIRE_FALSE(Apply(far.image, far.text_location, far.text_size, far.next_segment).applied);
}
