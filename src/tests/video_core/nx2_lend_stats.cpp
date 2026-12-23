// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>

#include "video_core/nx2_lend_stats.h"

using namespace VideoCommon::Nx2LendStats;

namespace {
const char* const FileA = "vk_rasterizer.cpp";
const char* const FileB = "gpu_split.cpp";
const char* const FnA = "FlushQueryResults";
const char* const FnB = "WaitRender";
} // namespace

TEST_CASE("Lend stats: waits are kept per site and kind", "[video_core][nx2_lend_stats]") {
    WaitTable table;
    table.Note(FileA, FnA, 10, WaitKind::Lend, 1000, false);
    table.Note(FileA, FnA, 10, WaitKind::Lend, 3000, true);
    table.Note(FileA, FnA, 11, WaitKind::Lend, 10, false); // another line is another row
    table.Note(FileB, FnB, 20, WaitKind::Join, 500, true);
    table.Note(FileB, "GuardPools", 30, WaitKind::Guard, 7, false);

    WaitTable::Deltas deltas;
    const std::size_t taken = table.Take(deltas);
    REQUIRE(taken == 4);
    WaitTable::SortByTime(deltas, taken);
    CHECK(deltas[0].row->function.load() == FnA);
    CHECK(deltas[0].row->line.load() == 10);
    CHECK(deltas[0].count == 2);
    CHECK(deltas[0].called_atomic_wait == 1);
    CHECK(deltas[0].ns == 4000);
    CHECK(deltas[0].longest_ns == 3000);
    // The log line uses these wait totals and the tick count. It has no wall-clock seconds.
    CHECK(deltas[1].row->function.load() == FnB);
    CHECK(deltas[1].ns == 500);
    CHECK(deltas[1].called_atomic_wait == 1);
    CHECK(deltas[2].row->line.load() == 11);
    CHECK(deltas[3].row->kind.load() == static_cast<u8>(WaitKind::Guard));
    CHECK(deltas[3].count == 1);
    for (std::size_t i = 0; i < taken; ++i) {
        CHECK_FALSE(table.IsRest(deltas[i].row));
    }
}

TEST_CASE("Lend stats: a line reports only what came since the last one",
          "[video_core][nx2_lend_stats]") {
    WaitTable table;
    WaitTable::Deltas deltas;
    CHECK(table.Take(deltas) == 0);
    table.Note(FileA, FnA, 1, WaitKind::Lend, 100, true);
    REQUIRE(table.Take(deltas) == 1);
    CHECK(deltas[0].count == 1);
    CHECK(table.Take(deltas) == 0);
    table.Note(FileA, FnA, 1, WaitKind::Lend, 40, false);
    table.Note(FileA, FnA, 1, WaitKind::Lend, 60, false);
    REQUIRE(table.Take(deltas) == 1);
    CHECK(deltas[0].count == 2);
    CHECK(deltas[0].called_atomic_wait == 0);
    CHECK(deltas[0].ns == 100);
    CHECK(deltas[0].longest_ns == 60);
    CHECK(deltas[0].row->count.load() == 3);
    CHECK(deltas[0].row->ns.load() == 200);
}

TEST_CASE("Lend stats: sites beyond the table are counted together",
          "[video_core][nx2_lend_stats]") {
    WaitTable table;
    for (u32 i = 0; i < MaxWaitRows + 8; ++i) {
        table.Note(FileA, FnA, i, WaitKind::Lend, 10 + i, false);
    }
    WaitTable::Deltas deltas;
    const std::size_t taken = table.Take(deltas);
    REQUIRE(taken == MaxWaitRows + 1);
    WaitTable::SortByTime(deltas, taken);
    std::size_t rest_rows = 0;
    u64 count = 0;
    for (std::size_t i = 0; i < taken; ++i) {
        count += deltas[i].count;
        if (table.IsRest(deltas[i].row)) {
            ++rest_rows;
            CHECK(deltas[i].count == 8);
        }
    }
    CHECK(rest_rows == 1);
    CHECK(count == MaxWaitRows + 8);
    for (std::size_t i = 1; i < taken; ++i) {
        CHECK(deltas[i - 1].ns >= deltas[i].ns);
    }
}

TEST_CASE("Lend stats: reset clears every row", "[video_core][nx2_lend_stats]") {
    WaitTable table;
    table.Note(FileA, FnA, 1, WaitKind::Lend, 50, true);
    table.Reset();
    WaitTable::Deltas deltas;
    CHECK(table.Take(deltas) == 0);
    table.Note(FileB, FnB, 2, WaitKind::Join, 9, false);
    REQUIRE(table.Take(deltas) == 1);
    CHECK(deltas[0].row->function.load() == FnB);
    CHECK(deltas[0].ns == 9);
}

TEST_CASE("Lend stats: the same source coordinate can have two wait kinds",
          "[video_core][nx2_lend_stats]") {
    WaitTable table;
    table.Note(FileA, FnA, 10, WaitKind::Join, 100, false);
    table.Note(FileA, FnA, 10, WaitKind::Guard, 200, true);
    WaitTable::Deltas deltas;
    const auto taken = table.Take(deltas);
    REQUIRE(taken == 2);
    WaitTable::SortByTime(deltas, taken);
    CHECK(deltas[0].row->kind.load() == static_cast<u8>(WaitKind::Guard));
    CHECK(deltas[1].row->kind.load() == static_cast<u8>(WaitKind::Join));
}

TEST_CASE("Lend stats: a row with any changed field is reported", "[video_core][nx2_lend_stats]") {
    WaitTable table;
    table.Note(FileA, FnA, 1, WaitKind::Lend, 50, false);
    WaitTable::Deltas deltas;
    REQUIRE(table.Take(deltas) == 1);
    auto& row = const_cast<WaitRow&>(*deltas[0].row);

    row.called_atomic_wait.fetch_add(1, std::memory_order_relaxed);
    REQUIRE(table.Take(deltas) == 1);
    CHECK(deltas[0].count == 0);
    CHECK(deltas[0].called_atomic_wait == 1);

    row.ns.fetch_add(25, std::memory_order_relaxed);
    REQUIRE(table.Take(deltas) == 1);
    CHECK(deltas[0].count == 0);
    CHECK(deltas[0].ns == 25);

    row.longest_ns.store(25, std::memory_order_relaxed);
    REQUIRE(table.Take(deltas) == 1);
    CHECK(deltas[0].count == 0);
    CHECK(deltas[0].longest_ns == 25);
    CHECK(table.Take(deltas) == 0);
}

TEST_CASE("Lend stats: a snapshot carries wait totals and no wall-clock duration",
          "[video_core][nx2_lend_stats]") {
    WaitTable table;
    table.Note(FileA, FnA, 1, WaitKind::Lend, 1500, true);
    WaitTable::Deltas deltas;
    REQUIRE(table.Take(deltas) == 1);
    CHECK(deltas[0].count == 1);
    CHECK(deltas[0].called_atomic_wait == 1);
    CHECK(deltas[0].ns == 1500);
    CHECK(deltas[0].longest_ns == 1500);
}
