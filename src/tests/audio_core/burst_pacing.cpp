// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "audio_core/adsp/apps/audio_renderer/audio_renderer.h"

TEST_CASE("Metroid Prime 4 editions space burst refills for fresh renderer lists", "[audio_core]") {
    using AudioCore::ADSP::AudioRenderer::PaceRendererBursts;
    constexpr u64 MetroidPrime4Switch1 = 0x010019A01E2F2000ULL;
    constexpr u64 MetroidPrime4Switch2 = 0x040019A01E2F2001ULL;
    constexpr u64 MarioKartWorld = 0x0400C3F00006E000ULL;

    CHECK(PaceRendererBursts(MetroidPrime4Switch1, 0));
    CHECK(PaceRendererBursts(MetroidPrime4Switch2, 0));
    CHECK_FALSE(PaceRendererBursts(MarioKartWorld, 0));
    CHECK_FALSE(PaceRendererBursts(MetroidPrime4Switch1, 1));
    CHECK_FALSE(PaceRendererBursts(MetroidPrime4Switch2, 1));
}
