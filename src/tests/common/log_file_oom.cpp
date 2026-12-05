// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <new>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "tests/common/temp_dir.h"

namespace {
thread_local bool refuse_allocations{};
thread_local unsigned refused{};
} // namespace

void* operator new(std::size_t size) {
    if (refuse_allocations) {
        ++refused;
        throw std::bad_alloc{};
    }
    if (void* memory = std::malloc(size == 0 ? 1 : size)) {
        return memory;
    }
    throw std::bad_alloc{};
}

void operator delete(void* memory) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}

TEST_CASE("File logging drops an entry when formatting cannot allocate", "[common][logging]") {
    const Tests::TempDir dir{"lichii-log-oom-test"};
    Common::FS::SetEdenPath(Common::FS::EdenPath::LogDir, dir.Path());
    Common::Log::Initialize();
    const std::string dropped = "dropped-oom-marker-" + std::string(128, 'x');
    {
        refuse_allocations = true;
        SCOPE_EXIT {
            refuse_allocations = false;
        };
        LOG_INFO(Log, "{}", dropped);
    }
    REQUIRE(refused > 0);
    LOG_INFO(Log, "retained-after-oom-marker");
    Common::Log::Flush();

    std::ifstream file{Common::Log::FilePath(), std::ios::binary};
    REQUIRE(file.is_open());
    const std::string contents{std::istreambuf_iterator<char>{file}, {}};
    CHECK(contents.find(dropped) == std::string::npos);
    CHECK(contents.find("retained-after-oom-marker") != std::string::npos);
}
