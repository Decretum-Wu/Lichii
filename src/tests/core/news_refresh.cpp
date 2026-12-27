// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/net/net.h"
#include "common/scope_exit.h"
#include "core/hle/service/bcat/news/builtin_news.h"
#include "core/hle/service/bcat/news/news_storage.h"
#include "tests/common/restore_eden_path.h"
#include "tests/common/temp_dir.h"

using namespace std::chrono_literals;

namespace {

std::atomic<int> requests{};
std::atomic<bool> running{};
std::atomic<bool> hold_request{};

void WaitFor(const auto& condition) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!condition() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(condition());
}

} // namespace

// This program has no network: these take the place of the ones in common/net/net.cpp.
namespace Common::Net {

std::optional<std::string> GetReleasesBody(std::stop_token stop) {
    ++requests;
    running = true;
    while (hold_request && !stop.stop_requested()) {
        std::this_thread::sleep_for(1ms);
    }
    // The work a request still does after it was told to stop.
    std::this_thread::sleep_for(20ms);
    running = false;
    return "releases";
}

std::vector<Release> Release::ListFromJson(const std::string_view&, const std::string&,
                                           const std::string&) {
    std::vector<Release> releases(3);
    for (std::size_t i = 0; i < releases.size(); ++i) {
        releases[i].title = releases[i].body = "Release";
        releases[i].id = i + 1;
    }
    return releases;
}

} // namespace Common::Net

TEST_CASE("The news refresh ends with the session and starts again in the next", "[core][news]") {
    using namespace Service::News;

    const Tests::TempDir directory{"news-refresh-test"};
    const auto cache = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir);
    Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir, directory.Path());
    SCOPE_EXIT {
        StopBuiltinNewsRefresh();
        Tests::RestoreEdenPath(Common::FS::EdenPath::CacheDir, cache);
    };
    // Pictures on disk are not downloaded.
    const auto news = directory.Path() / "news";
    std::filesystem::create_directories(news / "images");
    for (const auto* name :
         {"eden_logo_small.jpg", "eden_logo_large.jpg", "images/1_small.jpg", "images/1_large.jpg",
          "images/2_small.jpg", "images/2_large.jpg", "images/3_small.jpg", "images/3_large.jpg"}) {
        std::ofstream{news / name} << "picture";
    }

    StopBuiltinNewsRefresh();

    hold_request = true;
    EnsureBuiltinNewsLoaded();
    WaitFor([] { return running.load(); });
    EnsureBuiltinNewsLoaded();
    StopBuiltinNewsRefresh();
    CHECK_FALSE(running);
    CHECK(requests == 1);
    CHECK(NewsStorage::Instance().ListAll().empty());

    hold_request = false;
    EnsureBuiltinNewsLoaded();
    WaitFor([] { return NewsStorage::Instance().ListAll().size() == 3; });
    StopBuiltinNewsRefresh();
    CHECK(requests == 2);

    EnsureBuiltinNewsLoaded();
    StopBuiltinNewsRefresh();
    CHECK(requests == 2);
}
