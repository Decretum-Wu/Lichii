// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <stop_token>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/file_sys/fssrv/fssrv_sf_path.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_multi_commit_manager.h"
#include "core/hle/service/filesystem/save_writes.h"
#include "tests/core/system_test_context.h"

using namespace std::chrono_literals;
using Service::FileSystem::SaveWrites;

namespace {
/// A folder whose files could or couldn't all be written.
class SaveFolder final : public FileSys::VectorVfsDirectory {
public:
    std::shared_ptr<const std::atomic_bool> WatchWritebackErrors() override {
        return failed;
    }
    std::shared_ptr<std::atomic_bool> failed = std::make_shared<std::atomic_bool>();
};
} // namespace

TEST_CASE("A game is ended only once its save is whole", "[core][save_writes]") {
    SCOPE_EXIT {
        SaveWrites::Reopen();
    };
    std::optional<SaveWrites> save{std::in_place};
    SaveWrites other;
    REQUIRE(save->Begin());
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

TEST_CASE("No other save is started once the time for one ran out", "[core][save_writes]") {
    SCOPE_EXIT {
        SaveWrites::Reopen();
    };
    SaveWrites save;
    SaveWrites other;
    REQUIRE(save.Begin());
    CHECK_FALSE(SaveWrites::CloseWhenDone(20ms, {}));
    CHECK(save.Begin());
    CHECK_FALSE(other.Begin());
}

TEST_CASE("Waiting for a save ends when the game is stopped", "[core][save_writes]") {
    SaveWrites save;
    REQUIRE(save.Begin());
    std::stop_source stop;
    stop.request_stop();
    CHECK_FALSE(SaveWrites::CloseWhenDone(60s, stop.get_token()));
    save.Done();
    CHECK_FALSE(SaveWrites::CloseWhenDone(60s, stop.get_token()));
    SaveWrites other;
    CHECK(other.Begin());
}

TEST_CASE("A save whose commit fails is not whole", "[core][save_writes]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    SCOPE_EXIT {
        SaveWrites::Reopen();
    };
    const auto folder = std::make_shared<SaveFolder>();
    const auto save = std::make_shared<Service::FileSystem::IFileSystem>(
        system, folder, Service::FileSystem::SizeGetter{}, true);
    Service::FileSystem::IMultiCommitManager together{system};
    REQUIRE(together.Add(save).IsSuccess());
    FileSys::Sf::Path path{};
    std::strcpy(path.str, "/save.bin");
    static_cast<void>(save->DeleteFile(path)); // Begins a change, whether the file is there or not

    *folder->failed = true;
    CHECK(save->Commit().IsError());
    static_cast<void>(together.Commit());
    CHECK_FALSE(SaveWrites::CloseWhenDone(20ms, {}));

    SaveWrites::Reopen();
    *folder->failed = false;
    SECTION("Committed on its own") {
        CHECK(save->Commit().IsSuccess());
    }
    SECTION("Committed with others") {
        CHECK(together.Commit().IsSuccess());
    }
    CHECK(SaveWrites::CloseWhenDone(20ms, {}));
}
