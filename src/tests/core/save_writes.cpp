// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <optional>
#include <stop_token>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/hle/service/filesystem/save_writes.h"

using namespace std::chrono_literals;
using Service::FileSystem::SaveWrites;

TEST_CASE("A game is ended only once its save is whole", "[core][save_writes]") {
    SCOPE_EXIT {
        SaveWrites::Reopen();
    };
    std::optional<SaveWrites> save{std::in_place};
    SaveWrites other;
    REQUIRE(save->Begin());
    CHECK_FALSE(SaveWrites::CloseWhenDone(20ms, {}));
    // The save in progress goes on, and so may one the game changes with it.
    CHECK(save->Begin());
    CHECK(other.Begin());
    other.Done();

    bool closed = false;
    std::jthread watch{[&] { closed = SaveWrites::CloseWhenDone(60s, {}); }};
    std::this_thread::sleep_for(20ms);
    SECTION("It is committed") {
        save->Done();
    }
    SECTION("It is unmounted without a commit") {
        save.reset();
    }
    watch.join();
    CHECK(closed);
    // From here on nothing of a save may change.
    CHECK_FALSE(other.Begin());
    SaveWrites::Reopen();
    CHECK(other.Begin());
}

TEST_CASE("Waiting for a save ends when the game is stopped", "[core][save_writes]") {
    SaveWrites save;
    REQUIRE(save.Begin());
    std::stop_source stop;
    stop.request_stop();
    CHECK_FALSE(SaveWrites::CloseWhenDone(60s, stop.get_token()));
    CHECK(save.Begin());
}
