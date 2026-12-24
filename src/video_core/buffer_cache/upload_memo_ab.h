// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstdlib>

#include "common/common_types.h"
#include "common/logging.h"

/// Test branch only, never for nx2: compares build 753's clean upload memo with lichii#3825's.
namespace VideoCommon::UploadMemoAb {

/// EDEN_NX2_UPLOAD_MEMO_753=1 skips uploads as build 753 does.
[[nodiscard]] inline bool Old() {
    static const bool old = [] {
        const char* const value = std::getenv("EDEN_NX2_UPLOAD_MEMO_753");
        const bool set = value != nullptr && value[0] == '1';
        LOG_INFO(HW_GPU, "Upload memo test: {}",
                 set ? "build 753 (EDEN_NX2_UPLOAD_MEMO_753=1)" : "lichii#3825");
        return set;
    }();
    return old;
}

struct Stats {
    u64 queries{};
    u64 hits{};
    /// Uploads build 753's memo skips though the CPU wrote the range since. lichii#3825's mode counts
    /// and uploads them all; 753's mode skips them and counts those Sample() picks.
    u64 stale{};
    DAddr last_addr{};
    u32 last_size{};
    std::chrono::steady_clock::time_point next{};
};
inline Stats g_stats;

inline void NoteStale(DAddr addr, u32 size) {
    ++g_stats.stale;
    g_stats.last_addr = addr;
    g_stats.last_size = size;
}

/// About 1 in 16 queries, not at a fixed interval.
[[nodiscard]] inline bool Sample() {
    return ((g_stats.queries * 0x9E3779B97F4A7C15ULL) >> 60) == 0;
}

/// Totals every two seconds, checked every 4096 queries.
inline void Report() {
    if ((++g_stats.queries & 0xfff) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < g_stats.next) {
        return;
    }
    g_stats.next = now + std::chrono::seconds{2};
    LOG_INFO(HW_GPU,
             "Upload memo test: mode={} queries={} hits={} stale={} last_stale={:#x}+{:#x}",
             Old() ? "753" : "3825", g_stats.queries, g_stats.hits, g_stats.stale,
             g_stats.last_addr, g_stats.last_size);
}

} // namespace VideoCommon::UploadMemoAb
