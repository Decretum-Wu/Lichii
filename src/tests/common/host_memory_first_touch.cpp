// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/host_memory.h"

#ifdef _WIN32

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include "common/memory_detect.h"
#include "common/scope_exit.h"
#include "tests/common/host_memory_test_access.h"

namespace {
using Access = Common::HostMemoryTestAccess;
constexpr auto ReadWrite = Common::MemoryPermission::ReadWrite;
constexpr size_t Backing = 0x100000;
constexpr size_t Virtual = 0x400000;
constexpr size_t Granule = 0x10000;

MEMORY_BASIC_INFORMATION Query(const void* address) {
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(address, &info, sizeof(info)) == sizeof(info));
    return info;
}

/// A file that is gone once it is closed.
HANDLE TemporaryFile() {
    std::array<wchar_t, MAX_PATH> name{};
    const std::wstring folder = std::filesystem::temp_directory_path().native();
    REQUIRE(GetTempFileNameW(folder.c_str(), L"lft", 0, name.data()) != 0);
    const HANDLE file =
        CreateFileW(name.data(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    REQUIRE(file != INVALID_HANDLE_VALUE);
    return file;
}

double Seconds(std::chrono::steady_clock::duration time) {
    return std::chrono::duration<double>(time).count();
}
} // namespace

TEST_CASE("A first touch through the game's view commits its 64 KiB and keeps write traps",
          "[host_memory_first_touch]") {
    Common::HostMemory memory{Backing, Virtual};
    u8* const backing = memory.BackingBasePointer();
    REQUIRE(backing != nullptr);
    if (memory.VirtualBasePointer() == nullptr) {
        SKIP("no fastmem arena");
    }
    memory.HandOut(0, Backing);
    memory.Map(0x80000, 0x20000, 0x40000, ReadWrite, false);
    u8* const view = memory.VirtualBasePointer() + 0x80000;
    CHECK(Query(view).State == MEM_RESERVE);
    CHECK(memory.CommittedBytes() == 0);

    CHECK(static_cast<const volatile u8*>(view)[0x1234] == 0);
    CHECK(memory.CommittedBytes() == Granule);
    view[0x1234] = 0x5a;
    CHECK(backing[0x21234] == 0x5a);
    CHECK(Query(backing + 0x30000).State == MEM_RESERVE);

    // Protecting pages commits them, and a touch next to them leaves the protection alone.
    memory.Protect(0x90000, 0x1000, Common::MemoryPermission::Read);
    CHECK(Query(view + 0x10000).Protect == PAGE_READONLY);
    view[0x11000] = 1;
    CHECK(Query(view + 0x10000).Protect == PAGE_READONLY);
    CHECK(memory.CommittedBytes() == 2 * Granule);

    // A handler that lost the race with the protection commits the same pages once more.
    REQUIRE(VirtualAlloc(backing + 0x30000, Granule, MEM_COMMIT, PAGE_READWRITE) != nullptr);
    CHECK(Query(view + 0x10000).Protect == PAGE_READONLY);

    // A range over touched and untouched pages is protected as a whole.
    memory.Protect(0x80000, 0x40000, Common::MemoryPermission::Read);
    for (size_t at = 0; at < 0x40000; at += 0x1000) {
        CHECK(Query(view + at).Protect == PAGE_READONLY);
    }
    CHECK(memory.CommittedBytes() == 4 * Granule);
}

TEST_CASE("Unmapping a part of a view keeps the untouched rest usable",
          "[host_memory_first_touch]") {
    Common::HostMemory memory{Backing, Virtual};
    u8* const backing = memory.BackingBasePointer();
    REQUIRE(backing != nullptr);
    if (memory.VirtualBasePointer() == nullptr) {
        SKIP("no fastmem arena");
    }
    memory.Map(0x100000, 0, 0x80000, ReadWrite, false);
    u8* const view = memory.VirtualBasePointer() + 0x100000;
    memory.Protect(0x100000, 0x1000, Common::MemoryPermission::Read);
    memory.Unmap(0x130000, 0x10000, false);
    CHECK(memory.CommittedBytes() == Granule);
    CHECK(Query(view).Protect == PAGE_READONLY);
    CHECK(Query(view + 0x30000).Type != MEM_MAPPED);
    view[0x20000] = 1;
    view[0x50000] = 2;
    CHECK(backing[0x20000] == 1);
    CHECK(backing[0x50000] == 2);
    CHECK(memory.CommittedBytes() == 3 * Granule);
}

TEST_CASE("Clearing memory nothing has used commits none of it", "[host_memory_first_touch]") {
    Common::HostMemory memory{Backing, Virtual};
    u8* const backing = memory.BackingBasePointer();
    REQUIRE(backing != nullptr);
    if (memory.VirtualBasePointer() == nullptr) {
        SKIP("no fastmem arena");
    }
    memory.HandOut(0, Backing);
    backing[0x10000] = 0x5a;
    // Freed and handed out again: only the used part holds anything.
    memory.MarkDirty(0, Backing);
    memory.ClearBackingRegion(0, Backing, 0);
    CHECK(memory.CommittedBytes() == Granule);
    CHECK(backing[0x10000] == 0);
}

TEST_CASE("Files are read into and written from memory nothing has used",
          "[host_memory_first_touch]") {
    Common::HostMemory memory{Backing, Virtual};
    u8* const backing = memory.BackingBasePointer();
    REQUIRE(backing != nullptr);
    if (memory.VirtualBasePointer() == nullptr) {
        SKIP("no fastmem arena");
    }
    const HANDLE file = TemporaryFile();
    SCOPE_EXIT {
        CloseHandle(file);
    };
    constexpr DWORD Size = 0x20000;
    DWORD done = 0;
    // Why the services commit first: Windows fails the call, and no handler sees it.
    CHECK_FALSE(WriteFile(file, backing, Size, &done, nullptr));
    CHECK(done == 0);
    CHECK(memory.CommittedBytes() == 0);

    REQUIRE(memory.CommitHostRange(backing, Size));
    CHECK(WriteFile(file, backing, Size, &done, nullptr));
    CHECK(done == Size);
    REQUIRE(SetFilePointer(file, 0, nullptr, FILE_BEGIN) == 0);
    REQUIRE(memory.CommitHostRange(backing + 0x80000, Size));
    CHECK(ReadFile(file, backing + 0x80000, Size, &done, nullptr));
    CHECK(done == Size);
    CHECK(memory.CommittedBytes() == 2 * Size);

    // Other memory is none of its business.
    const std::array<u8, 16> other{};
    CHECK(memory.CommitHostRange(other.data(), other.size()));
}

TEST_CASE("A game goes on with the reserve when Windows refuses a first touch",
          "[host_memory_first_touch]") {
    Common::HostMemory memory{Backing, Virtual};
    u8* const backing = memory.BackingBasePointer();
    REQUIRE(backing != nullptr);
    if (memory.VirtualBasePointer() == nullptr) {
        SKIP("no fastmem arena");
    }
    memory.Map(0, 0, Backing, ReadWrite, false);
    Common::HostMemory::HoldCommitReserve();
    SCOPE_EXIT {
        Access::RefuseTouches(false);
        Common::HostMemory::DropCommitReserve();
        Common::HostMemory::HoldCommitReserve(); // Forgets the refusal
        Common::HostMemory::DropCommitReserve();
    };
    std::atomic<u64> reported{0};
    std::jthread watch{[&](std::stop_token stop) {
        reported = Common::HostMemory::WaitForRefusedTouch(stop).value_or(0);
    }};
    const u64 refused = Common::HostMemory::RefusedCommits();
    backing[0] = 1;
    CHECK(Common::HostMemory::RefusedCommits() == refused);
    CHECK(reported == 0);

    Access::RefuseTouches(true);
    memory.VirtualBasePointer()[0x10000] = 2;
    backing[0x20000] = 3;
    memory.Protect(0x30000, 0x1000, Common::MemoryPermission::Read);
    REQUIRE(memory.CommitHostRange(backing + 0x40000, 1));
    watch.join();
    CHECK(backing[0x10000] == 2);
    CHECK(backing[0x20000] == 3);
    CHECK(Query(memory.VirtualBasePointer() + 0x30000).Protect == PAGE_READONLY);
    CHECK(memory.CommittedBytes() == 5 * Granule);
    // The player is told once, with what was asked for.
    CHECK(Common::HostMemory::RefusedCommits() == refused + 1);
    CHECK(reported == Granule);
}

TEST_CASE("Waiting for a refusal ends when it is told to", "[host_memory_first_touch]") {
    Common::HostMemory::HoldCommitReserve();
    Common::HostMemory::DropCommitReserve();
    std::optional<u64> result{1};
    {
        std::jthread watch{[&](std::stop_token stop) {
            result = Common::HostMemory::WaitForRefusedTouch(stop);
        }};
    }
    CHECK_FALSE(result.has_value());
}

TEST_CASE("Threads that touch the same and different pages at once all see their writes",
          "[host_memory_first_touch]") {
    constexpr size_t Size = size_t{64} << 20;
    constexpr size_t Threads = 8;
    for (int round = 0; round < 4; ++round) {
        Common::HostMemory memory{Size, Size * 2};
        u8* const backing = memory.BackingBasePointer();
        REQUIRE(backing != nullptr);
        if (memory.VirtualBasePointer() == nullptr) {
            SKIP("no fastmem arena");
        }
        memory.Map(0, 0, Size, ReadWrite, false);
        {
            std::vector<std::jthread> threads;
            for (size_t thread = 0; thread < Threads; ++thread) {
                threads.emplace_back([&, thread] {
                    u8* const base = thread % 2 == 0 ? backing : memory.VirtualBasePointer();
                    for (size_t at = 0; at < Size; at += Granule) {
                        base[at + thread] = static_cast<u8>(thread + 1);
                    }
                });
            }
        }
        size_t wrong = 0;
        for (size_t at = 0; at < Size; at += Granule) {
            for (size_t thread = 0; thread < Threads; ++thread) {
                wrong += backing[at + thread] != thread + 1;
            }
        }
        CHECK(wrong == 0);
        CHECK(memory.CommittedBytes() == Size);
    }
}

TEST_CASE("A game-sized block takes only the commit of what is used",
          "[host_memory_first_touch]") {
    constexpr size_t Block = size_t{9} << 30;
    constexpr size_t Used = size_t{1} << 30;
    Common::HostMemory memory{Block, Block * 2};
    REQUIRE(memory.BackingBasePointer() != nullptr);
    if (memory.VirtualBasePointer() == nullptr) {
        SKIP("no fastmem arena");
    }
    memory.HandOut(0, Block);
    memory.Map(0, 0, Block, ReadWrite, false);
    CHECK(memory.CommittedBytes() == 0);

    const auto touch = [&](size_t begin, size_t threads) {
        u8* const view = memory.VirtualBasePointer() + begin;
        const auto start = std::chrono::steady_clock::now();
        {
            std::vector<std::jthread> workers;
            for (size_t worker = 0; worker < threads; ++worker) {
                workers.emplace_back([=] {
                    for (size_t at = worker * Granule; at < Used / 2; at += threads * Granule) {
                        view[at] = 1;
                    }
                });
            }
        }
        return Seconds(std::chrono::steady_clock::now() - start);
    };
    constexpr double Touches = double(Used / 2 / Granule);
    const double alone = touch(0, 1);
    const double together = touch(Used / 2, 8);
    CHECK(memory.CommittedBytes() == Used);

    // What the same pages cost when they are committed in one go, as before.
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(memory.CommitBacking(Used, Used / 2));
    for (size_t at = Used; at < Used + Used / 2; at += Granule) {
        memory.VirtualBasePointer()[at] = 1;
    }
    const double whole = Seconds(std::chrono::steady_clock::now() - start);
    WARN("block " << (Block >> 20) << " MiB, used " << (Used >> 20) << " MiB, saved "
                  << ((Block - Used) >> 20) << " MiB; first touch " << alone / Touches * 1e6
                  << " us with 1 thread, " << together / Touches * 1e6
                  << " us per touch overall with 8 threads; committed ahead "
                  << whole / Touches * 1e6 << " us");
}

#else

TEST_CASE("Outside Windows guest memory needs no commit before use", "[host_memory_first_touch]") {
    Common::HostMemory memory{0x100000, 0x400000};
    REQUIRE(memory.BackingBasePointer() != nullptr);
    memory.HandOut(0, 0x100000);
    CHECK(memory.CommitHostRange(memory.BackingBasePointer(), 0x100000));
    CHECK(memory.CommittedBytes() == 0);
    std::stop_source stop;
    stop.request_stop();
    CHECK_FALSE(Common::HostMemory::WaitForRefusedTouch(stop.get_token()).has_value());
}

#endif
