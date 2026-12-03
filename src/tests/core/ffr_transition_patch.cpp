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

constexpr u64 GuestPage = 0x1000;
constexpr u32 Captured[4] = {LoadWord, SkipWord, FreeWord, NextWord};

/// The transition epilogue as Final Fantasy Resonance 1.0.1 has it, in a module of the requested
/// .text size, with the epilogue inside .text and room in its last page.
struct World {
    u64 text_size;
    std::vector<u8> image;

    explicit World(u64 text) : text_size(text), image(text + 2 * GuestPage, 0) {
        std::memcpy(image.data() + SiteOffset, Captured, sizeof(Captured));
    }

    u64 TextEnd() const {
        return text_size;
    }
    u64 ExecutableEnd() const {
        return Common::AlignUp(text_size, GuestPage);
    }
    u64 NextSegment() const {
        return ExecutableEnd() + GuestPage;
    }
    Result Apply() {
        return Loader::FfrTransitionPatch::Apply(image, 0, text_size, ExecutableEnd(), NextSegment());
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

/// The address the stub reaches: the direct branch's target, or adrp+add.
u64 StubTarget(const World& world, const Result& patch) {
    if (!patch.long_stub) {
        return static_cast<u64>(BranchTarget(patch.stub + 4, world.Word(patch.stub + 4)));
    }
    const u32 adrp = world.Word(patch.stub + 4);
    s64 pages = static_cast<s64>((((adrp >> 5) & 0x7FFFF) << 2) | ((adrp >> 29) & 3));
    if ((pages & (s64{1} << 20)) != 0) {
        pages -= s64{1} << 21;
    }
    const u64 page = ((patch.stub + 4) & ~u64{0xFFF}) + static_cast<u64>(pages * 0x1000);
    return page + ((world.Word(patch.stub + 8) >> 10) & 0xFFF);
}
} // namespace

TEST_CASE("FFR transition fix patches the analysed epilogue", "[core][loader]") {
    // A .text whose final page leaves room for the four-word stub, with the free out of direct
    // branch reach so the stub has to go through adrp+br.
    World world(0x8700040);
    const Result patch = world.Apply();
    REQUIRE(patch.applied);
    REQUIRE(patch.words_match);
    REQUIRE(patch.long_stub);
    REQUIRE(patch.stub == Common::AlignUp(world.TextEnd(), 4));
    REQUIRE(patch.stub + LongStubSize <= world.ExecutableEnd());

    // The call site reaches the stub and keeps its other three instructions.
    const u32 call = world.Word(SiteOffset + 8);
    REQUIRE((call & 0xFC000000U) == 0x94000000U);
    REQUIRE(BranchTarget(SiteOffset + 8, call) == static_cast<s64>(patch.stub));
    REQUIRE(world.Word(SiteOffset) == LoadWord);
    REQUIRE(world.Word(SiteOffset + 4) == SkipWord);
    REQUIRE(world.Word(SiteOffset + 12) == NextWord);

    // The stub clears the moved-out slot and reaches the free.
    REQUIRE(world.Word(patch.stub) == ClearWord);
    REQUIRE((world.Word(patch.stub + 4) & 0x9F00001FU) == 0x90000010U);  // adrp x16
    REQUIRE((world.Word(patch.stub + 8) & 0xFFC003FFU) == 0x91000210U); // add x16, x16, #imm
    REQUIRE(world.Word(patch.stub + 12) == BranchWord);
    REQUIRE(StubTarget(world, patch) == FreeOffset);
}

TEST_CASE("FFR transition fix shortens its stub when the free is in reach", "[core][loader]") {
    // A .text large enough to hold the epilogue but close enough for a direct branch, with room in
    // its final page.
    World world(0x2000040);
    const Result patch = world.Apply();
    REQUIRE(patch.applied);
    REQUIRE_FALSE(patch.long_stub);
    REQUIRE(patch.stub + ShortStubSize <= world.ExecutableEnd());
    REQUIRE(world.Word(patch.stub) == ClearWord);
    const u32 branch = world.Word(patch.stub + 4);
    REQUIRE((branch & 0xFC000000U) == 0x14000000U);
    REQUIRE(BranchTarget(patch.stub + 4, branch) == static_cast<s64>(FreeOffset));
}

TEST_CASE("FFR transition fix leaves another build alone", "[core][loader]") {
    // A different free call means a different build.
    World other(0x2000040);
    const u32 moved = 0x97A9A5C0;
    std::memcpy(other.image.data() + SiteOffset + 8, &moved, sizeof(moved));
    REQUIRE_FALSE(other.Apply().applied);

    // Non-zero padding.
    World dirty(0x2000040);
    dirty.image[Common::AlignUp(dirty.TextEnd(), 4) + 2] = 0x5A;
    REQUIRE_FALSE(dirty.Apply().applied);

    // A page-aligned .text has no padding inside the page the kernel maps executable.
    World aligned(0x2000000);
    REQUIRE_FALSE(aligned.Apply().applied);

    // Two words of padding, with the free out of direct branch reach.
    World short_room(0x8700040);
    const u64 cave = Common::AlignUp(short_room.TextEnd(), 4);
    for (u64 at = cave + ShortStubSize; at < short_room.ExecutableEnd(); ++at) {
        REQUIRE(short_room.image[at] == 0);
    }
    short_room.image[cave + ShortStubSize] = 1;
    REQUIRE_FALSE(short_room.Apply().applied);

    // Room for the stub, but the call site cannot reach it.
    World far(0xA000040);
    REQUIRE_FALSE(far.Apply().applied);

    // The epilogue must be inside .text, not past its end.
    World tiny(0x164DA00);
    REQUIRE_FALSE(tiny.Apply().applied);
}
