// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "core/game_build/game_build.h"

using namespace Core::GameBuild;

namespace {

bool Reaches(const Manager& manager, u64 title, Phase phase) {
    for (int i = 0; i < 200; ++i) {
        if (manager.GetState(title).phase == phase) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    return false;
}

} // Anonymous namespace

TEST_CASE("Game build stand-in: builds, pauses, goes on and is removed", "[game_build]") {
    const auto manager = MakeStandIn(1.0);
    REQUIRE(manager->Supported());
    REQUIRE(manager->GetState(1).phase == Phase::Idle);
    manager->Start(1, nullptr, true);
    REQUIRE(Reaches(*manager, 1, Phase::Building));
    manager->Pause(1);
    const State paused = manager->GetState(1);
    REQUIRE(paused.phase == Phase::Paused);
    REQUIRE(paused.paused_by_user);
    manager->Start(1, nullptr, true);
    REQUIRE(manager->GetState(1).code.done == paused.code.done);
    REQUIRE_FALSE(manager->GetState(1).paused_by_user);
    REQUIRE(Reaches(*manager, 1, Phase::Idle));
    REQUIRE(manager->GetState(1).build.complete);
    REQUIRE(manager->List().size() == 1);
    manager->Start(1, nullptr, true);
    REQUIRE(Reaches(*manager, 1, Phase::Building));
    const State update = manager->GetState(1);
    REQUIRE(update.reason == Reason::GameUpdate);
    REQUIRE(update.code.KeptFraction() > 0.9f);
    REQUIRE(update.code.done == update.code.kept_size + update.code.made_size);
    REQUIRE(Reaches(*manager, 1, Phase::Idle));
    manager->Remove(1);
    REQUIRE_FALSE(manager->GetState(1).build.exists);
}

TEST_CASE("Game build stand-in: one game at a time", "[game_build]") {
    const auto manager = MakeStandIn(5.0);
    manager->Start(1, nullptr, false);
    REQUIRE(Reaches(*manager, 1, Phase::Building));
    manager->Start(2, nullptr, false);
    REQUIRE(manager->GetState(2).phase == Phase::Waiting);
    manager->Cancel(1);
    REQUIRE(Reaches(*manager, 2, Phase::Building));
}

TEST_CASE("Game build stand-in: a start that counts once leaves the saved choice", "[game_build]") {
    const auto manager = MakeStandIn(1.0);
    manager->SetStart(1, StartWith::Emulation);
    manager->SetStartOnce(1, StartWith::Build);
    REQUIRE(manager->GetStart(1) == StartWith::Emulation);
    REQUIRE(manager->TakeStart(1) == StartWith::Build);
    REQUIRE(manager->TakeStart(1) == StartWith::Emulation);
}
