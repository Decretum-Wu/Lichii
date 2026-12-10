// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/game_settings.h"

using Core::GameSettings::ApplyTitleOverrides;
using Core::GameSettings::TitleID;

TEST_CASE("Mario Kart World flushes GPU-written memory on CPU reads whatever its config says",
          "[game_settings]") {
    const bool prev_reactive = Settings::values.use_reactive_flushing.GetValue();
    const bool prev_force = Settings::values.force_reactive_flushing;
    SCOPE_EXIT {
        Settings::values.use_reactive_flushing.SetValue(prev_reactive);
        Settings::values.force_reactive_flushing = prev_force;
    };
    // A game config from the old MKW preset (#3320).
    Settings::values.use_reactive_flushing.SetValue(false);

    ApplyTitleOverrides(static_cast<std::uint64_t>(TitleID::MarioKartWorld));
    REQUIRE(Settings::ReactiveFlushing());
    REQUIRE_FALSE(Settings::values.use_reactive_flushing.GetValue());

    ApplyTitleOverrides(static_cast<std::uint64_t>(TitleID::DonkeyKongBananza));
    REQUIRE_FALSE(Settings::ReactiveFlushing());
}
