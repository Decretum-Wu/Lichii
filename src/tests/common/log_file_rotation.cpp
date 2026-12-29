// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/file_lock.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "tests/common/temp_dir.h"

namespace fs = std::filesystem;

namespace {

std::string ReadText(const fs::path& path) {
    std::ifstream in{path, std::ios::binary};
    std::string text{std::istreambuf_iterator<char>{in}, {}};
    std::erase(text, '\r');
    return text;
}

size_t Count(const std::string& text, std::string_view what) {
    size_t count = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) {
        ++count;
    }
    return count;
}

} // Anonymous namespace

// One process per test case: the log backend is made once per process.
TEST_CASE("A later game's lines reach the log after an earlier game filled it",
          "[common][logging]") {
    const Tests::TempDir dir{"lichii-log-rotation-test"};
    Common::FS::SetEdenPath(Common::FS::EdenPath::LogDir, dir.Path());
    const bool censor = Settings::values.censor_username.GetValue();
    Settings::values.censor_username.SetValue(false);
    SCOPE_EXIT {
        Settings::values.censor_username.SetValue(censor);
    };
    {
        std::ofstream{dir / "eden_log.txt.old.txt", std::ios::binary}
            << "previous process marker\n";
    }
    Common::Log::Initialize();
    Common::Log::Start();

    const auto log = Common::Log::FilePath();
    const auto old_log = dir / "eden_log.txt.old.txt";
    REQUIRE(log == dir / "eden_log.txt");
    REQUIRE(ReadText(old_log) == "previous process marker\n");

    // The active log slot stays reserved by its lock file, on every platform, so another Lichii
    // starting while the log rolls takes the next slot instead.
    const auto check_slot_locked = [&log] {
        auto lock_path = log;
        lock_path += ".lock";
        Common::FS::FileLock probe{lock_path};
        CHECK_FALSE(probe.Held());
        CHECK(probe.Busy());
    };
    check_slot_locked();

    LOG_INFO(Log, "Lichii Version: test build");
    LOG_INFO(Log, "first game marker");
    Common::Log::Flush();

    // Nothing has run a game yet and the log is far from full: keep the previous process's copy.
    CHECK_FALSE(Common::Log::RotateSession(false));
    CHECK(ReadText(old_log) == "previous process marker\n");
    CHECK(ReadText(log).find("first game marker") != std::string::npos);

    // An earlier long game fills the 100 MiB cap and stops the file for the rest of the process.
    const std::string big(4 * 1024 * 1024, 'x');
    for (int i = 0; i < 26; ++i) {
        LOG_INFO(Log, "{}", big);
    }
    LOG_INFO(Log, "after cap marker");
    Common::Log::Flush();
    const std::string capped = ReadText(log);
    CHECK(capped.find("first game marker") != std::string::npos);
    CHECK(capped.find("after cap marker") == std::string::npos);
    CHECK(fs::file_size(log) >= 100ULL * 1024 * 1024);

    // A full log rolls even before the first game of this process, giving the new game a fresh log.
    CHECK(Common::Log::RotateSession(false));
    check_slot_locked();
    REQUIRE(fs::exists(old_log));
    CHECK(fs::file_size(old_log) >= 100ULL * 1024 * 1024);
    CHECK(ReadText(old_log).find("first game marker") != std::string::npos);
    CHECK(ReadText(old_log).find("previous process marker") == std::string::npos);
    CHECK(ReadText(log).find("first game marker") == std::string::npos);

    LOG_INFO(Log, "game two marker");
    Common::Log::Flush();
    CHECK(ReadText(log).find("game two marker") != std::string::npos);
    CHECK(ReadText(old_log).find("game two marker") == std::string::npos);

    // A game that booted rolls the log for the next game, and the pair keeps the last two sessions.
    LOG_INFO(Log, "game two end marker");
    CHECK(Common::Log::RotateSession(true));
    CHECK(ReadText(old_log).find("game two marker") != std::string::npos);
    CHECK(ReadText(old_log).find("game two end marker") != std::string::npos);
    CHECK(ReadText(log).find("game two marker") == std::string::npos);
    LOG_INFO(Log, "game three marker");
    Common::Log::Flush();
    CHECK(ReadText(log).find("game three marker") != std::string::npos);
    CHECK(ReadText(old_log).find("game three marker") == std::string::npos);
    CHECK_FALSE(Common::Log::RotateSession(false));
    CHECK(ReadText(log).find("game three marker") != std::string::npos);

    // A crash message still reaches the current log after a roll, with no rotation lock.
    Common::Log::FmtCrashMessage(__FILE__, __LINE__, __func__, "crash marker {}", 42);
    Common::Log::Flush();
    CHECK(ReadText(log).find("crash marker 42") != std::string::npos);

    // Lines logged from other threads while the log rolls are not lost: each lands in one of the
    // two logs, whole.
    constexpr int Lines = 3000;
    std::atomic<int> logged{0};
    std::thread writer([&logged] {
        for (int i = 0; i < Lines; ++i) {
            LOG_INFO(Log, "rotation race marker {}", i);
            logged.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::microseconds{50});
        }
    });
    while (logged.load(std::memory_order_relaxed) < 20) {
        std::this_thread::yield();
    }
    CHECK(Common::Log::RotateSession(true));
    writer.join();
    Common::Log::Flush();

    const std::string after = ReadText(log) + ReadText(old_log);
    CHECK(Count(after, "rotation race marker ") == Lines);
    CHECK(after.find("rotation race marker 0\n") != std::string::npos);
    CHECK(after.find("rotation race marker 2999\n") != std::string::npos);

    // While a roll waits for a writer to finish, the log path stays named and crash lines are
    // kept instead of dropped between the old and fresh sessions.
    std::atomic<bool> stop_path_check{false};
    std::atomic<bool> path_changed{false};
    std::thread path_observer([&] {
        while (!stop_path_check.load(std::memory_order_relaxed)) {
            if (Common::Log::FilePath() != log)
                path_changed.store(true, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });
    constexpr int RaceLines = 2000;
    std::atomic<int> race_logged{0};
    std::thread race_writer([&] {
        for (int i = 0; i < RaceLines; ++i) {
            LOG_INFO(Log, "roll wait marker {}", i);
            race_logged.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::microseconds{50});
        }
    });
    while (race_logged.load(std::memory_order_relaxed) < 20) {
        std::this_thread::yield();
    }
    std::atomic<bool> rotate_ok{true};
    std::atomic<bool> rotate_done{false};
    std::thread rotator([&] {
        rotate_ok.store(Common::Log::RotateSession(true), std::memory_order_relaxed);
        rotate_done.store(true, std::memory_order_release);
    });
    constexpr int CrashMarkers = 8;
    for (int i = 0; i < CrashMarkers; ++i) {
        Common::Log::FmtCrashMessage(__FILE__, __LINE__, __func__, "roll crash marker {}", i);
    }
    race_writer.join();
    rotator.join();
    stop_path_check.store(true, std::memory_order_relaxed);
    path_observer.join();
    Common::Log::Flush();

    CHECK(rotate_ok.load());
    CHECK_FALSE(path_changed.load());
    CHECK(Common::Log::FilePath() == log);
    const std::string crash_race = ReadText(log) + ReadText(old_log);
    for (int i = 0; i < CrashMarkers; ++i) {
        INFO("crash marker " << i);
        CHECK(crash_race.find("roll crash marker " + std::to_string(i)) != std::string::npos);
    }

    // If the previous copy cannot be replaced (a file another program holds, or a directory),
    // the old log is kept and appended to rather than truncated, and no fresh header is requested.
    std::error_code error;
    fs::remove(old_log, error);
    REQUIRE_FALSE(error);
    REQUIRE(fs::create_directories(old_log / "busy"));
    LOG_INFO(Log, "fallback before marker");
    CHECK_FALSE(Common::Log::RotateSession(true));
    LOG_INFO(Log, "fallback after marker");
    Common::Log::Flush();
    const std::string appended = ReadText(log);
    CHECK(appended.find("fallback before marker") != std::string::npos);
    CHECK(appended.find("fallback after marker") != std::string::npos);
    CHECK(fs::is_directory(old_log));

#ifndef _WIN32
    // A rotation whose fresh file cannot be opened reports failure and leaves a disabled session,
    // so a later roll retries instead of treating the silent log as healthy.
    std::error_code cleanup_error;
    fs::remove(log, cleanup_error);
    REQUIRE_FALSE(cleanup_error);
    REQUIRE(fs::create_directories(log));
    CHECK_FALSE(Common::Log::RotateSession(true));
    CHECK(Common::Log::FilePath() == log);
    LOG_INFO(Log, "while open failed marker");
    Common::Log::Flush();
    REQUIRE(fs::remove_all(log) == 1);
    REQUIRE(fs::remove_all(old_log) == 2);
    {
        std::ofstream{old_log, std::ios::binary} << "kept previous\n";
    }
    // The active path is absent on retry: opening the fresh file succeeds and the previous
    // copy stays untouched, so the caller still re-logs the session header.
    CHECK(Common::Log::RotateSession(false));
    LOG_INFO(Log, "after open retry marker");
    Common::Log::Flush();
    CHECK(ReadText(log).find("after open retry marker") != std::string::npos);
    CHECK(ReadText(old_log) == "kept previous\n");
#endif
}
