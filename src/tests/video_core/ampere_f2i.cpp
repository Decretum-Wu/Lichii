// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"

TEST_CASE("Ampere F2I round up preserves conversion mode", "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};

    for (const bool is_signed : {false, true}) {
        const Instruction convert{{0x00067305, 0x00000009,
                                   is_signed ? 0x0021b100U : 0x0020b000U, 0}};
        const auto lowered = LowerToMaxwell(std::array{convert, exit});
        REQUIRE(static_cast<bool>(lowered));
        const auto instruction = std::ranges::find_if(lowered.instructions, [](u64 word) {
            return (word & 0xfff0000000000000ULL) == 0x5cb0000000000000ULL;
        });
        REQUIRE(instruction != lowered.instructions.end());
        REQUIRE((*instruction & 0xff) == 6);
        REQUIRE(((*instruction >> 8) & 3) == 2);
        REQUIRE(((*instruction >> 10) & 3) == 2);
        REQUIRE(((*instruction >> 12) & 1) == static_cast<u64>(is_signed));
        REQUIRE(((*instruction >> 39) & 3) == 2);
        REQUIRE(((*instruction >> 44) & 1) == static_cast<u64>(is_signed));
    }

    const Instruction unsupported{{0x00067305, 0x00000009, 0x0020b001, 0}};
    REQUIRE_FALSE(static_cast<bool>(LowerToMaxwell(std::array{unsupported, exit})));
}

TEST_CASE("Ampere F2I signed byte retains signed truncation and FTZ", "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction convert{{0x00097305, 0x00000005, 0x0021e100, 0}};
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};
    const auto lowered = LowerToMaxwell(std::array{convert, exit});
    REQUIRE(static_cast<bool>(lowered));
    const auto conversion = std::ranges::find_if(lowered.instructions, [](u64 word) {
        return (word >> 48) == 0x5cb0;
    });
    REQUIRE(conversion != lowered.instructions.end());
    const u64 f2i = *conversion;
    REQUIRE((f2i & 0xff) == 9);
    REQUIRE(((f2i >> 8) & 3) == 2);
    REQUIRE(((f2i >> 10) & 3) == 2);
    REQUIRE(((f2i >> 12) & 1) == 1);
    REQUIRE(((f2i >> 39) & 3) == 3);
    REQUIRE(((f2i >> 44) & 1) == 1);

}

TEST_CASE("Ampere F2I applies abs and neg to constant-buffer sources", "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};
    // nvdisasm prints bit 62 as |c[..]| and bit 63 as -c[..] (U16 and truncating word forms).
    for (const u32 mode : {0x00212800U, 0x0021f100U}) {
        for (const u32 modifiers : {0U, 1U, 2U, 3U}) {
            const Instruction f2i{{0x00157b05, 0x00400400 | (modifiers << 30), mode, 0x0001e400}};
            const auto lowered = LowerToMaxwell(std::array{f2i, exit});
            INFO(lowered.error);
            REQUIRE(static_cast<bool>(lowered));
            const auto has = [&](u64 instruction) {
                return std::ranges::find(lowered.instructions, instruction) !=
                       lowered.instructions.end();
            };
            CHECK(has(0x0400000000070000ULL | 252 | (252ULL << 8) | (0x7fffffffULL << 20)) ==
                  ((modifiers & 1) != 0));
            CHECK(has(0x0400000000070000ULL | 252 | (252ULL << 8) | (0x80000000ULL << 20) |
                      (2ULL << 53)) == ((modifiers & 2) != 0));
        }
    }
}

TEST_CASE("Ampere F2I narrows a half source to a sixteen-bit result", "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    // Metroid Prime 4: Beyond - Nintendo Switch 2 Edition (#3367), instruction 0x3f0:
    // F2I.U16.F16.RZ R31, R23.H0. The half is widened to 32 bits, its NaNs are cleared, and
    // the 16-bit destination needs neither the 2^32 clamp nor the saturation mask a 32-bit one
    // keeps.
    const Instruction convert{{0x001f7305, 0x00000017, 0x0010e800, 0x000fe200}};
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};
    const auto lowered = LowerToMaxwell(std::array{convert, exit});
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const std::array<u64, 5> expected{
        0x5ca8000000070000ULL | 252 | (2ULL << 8) | (1ULL << 10) | (23ULL << 20),
        0x5800000000070000ULL | 250 | (252ULL << 8) | (252ULL << 20) | (7ULL << 39) | (7ULL << 48),
        0x5c40000000070000ULL | 250 | (252ULL << 8) | (250ULL << 20) | (7ULL << 48),
        0x5cb0000000070000ULL | 31 | (1ULL << 8) | (2ULL << 10) | (250ULL << 20) | (3ULL << 39),
        0xe30000000007000fULL,
    };
    REQUIRE(lowered.instructions.size() == expected.size());
    CHECK(std::equal(expected.begin(), expected.end(), lowered.instructions.begin()));
}

TEST_CASE("Ampere F2I keeps half-source widths and extensions it cannot place rejected",
          "[video_core][ampere]") {
    using Shader::Ampere::Instruction;
    using Shader::Ampere::LowerToMaxwell;
    const Instruction exit{{0x0000794d, 0, 0x03800000, 0}};
    // An 8-bit destination, a 64-bit one, and round-to-nearest keep the mode unsupported.
    for (const u32 mode : {0x0010e000U, 0x0010f800U, 0x00102800U}) {
        const Instruction convert{{0x001f7305, 0x00000017, mode, 0x000fe200}};
        CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{convert, exit})));
    }
    // A second destination has no room in the 16-bit form's sequence.
    const Instruction extended{{0x011f7305, 0x00000017, 0x0010e800, 0x000fe200}};
    CHECK_FALSE(static_cast<bool>(LowerToMaxwell(std::array{extended, exit})));
}
