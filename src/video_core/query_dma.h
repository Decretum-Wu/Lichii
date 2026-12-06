// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>

#include <fmt/ranges.h>

#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace VideoCommon::QueryDma {

/// EDEN_NX2_QUERY_DMA_TRACE=1: logs MME DMA reads of reports whose host query results are not
/// in guest memory yet. Below High GPU accuracy, counter reports are written when a later fence
/// pops, so such a read returns an older count.
inline bool TraceEnabled() {
    static const bool enabled = std::getenv("EDEN_NX2_QUERY_DMA_TRACE") != nullptr;
    return enabled;
}

/// Whether [source, source + size) holds reports still waiting for host query results. Runs
/// where the rasterizer's caches are owned (the back of a split GPU thread).
inline bool HasPendingQueries(const Tegra::MemoryManager& memory,
                              VideoCore::RasterizerInterface& rasterizer, GPUVAddr source,
                              size_t size) {
    constexpr GPUVAddr page_size = 0x1000;
    const GPUVAddr end = source + size;
    for (GPUVAddr begin = source; begin < end;) {
        const GPUVAddr page_end = (std::min)((begin & ~(page_size - 1)) + page_size, end);
        if (const auto device = memory.GpuToCpuAddress(begin);
            device && rasterizer.HasPendingQueries(*device, page_end - begin)) {
            return true;
        }
        begin = page_end;
    }
    return false;
}

/// Whether the query cache holds reports that can still land in [source, source + size): a read
/// sees them only once FlushPending wrote them out. Any thread (RasterizerInterface::HoldsQueries).
inline bool HoldsReports(const Tegra::MemoryManager& memory,
                         VideoCore::RasterizerInterface& rasterizer, GPUVAddr source, size_t size) {
    constexpr GPUVAddr page_size = 0x1000;
    const GPUVAddr end = source + size;
    for (GPUVAddr begin = source; begin < end;) {
        const GPUVAddr page_end = (std::min)((begin & ~(page_size - 1)) + page_size, end);
        if (const auto device = memory.GpuToCpuAddress(begin);
            device && rasterizer.HoldsQueries(*device, page_end - begin)) {
            return true;
        }
        begin = page_end;
    }
    return false;
}

/// Writes the reports in [source, source + size) to guest memory, waiting for pending host
/// results. Runs where the rasterizer's caches are owned.
inline void FlushPending(const Tegra::MemoryManager& memory,
                         VideoCore::RasterizerInterface& rasterizer, GPUVAddr source, size_t size) {
    constexpr GPUVAddr page_size = 0x1000;
    const GPUVAddr end = source + size;
    for (GPUVAddr begin = source; begin < end;) {
        const GPUVAddr page_end = (std::min)((begin & ~(page_size - 1)) + page_size, end);
        if (const auto device = memory.GpuToCpuAddress(begin)) {
            rasterizer.FlushQueryResults(*device, page_end - begin);
        }
        begin = page_end;
    }
}

/// Logs a read of pending reports with the words it reads, and the same words once the next
/// fence has popped and the results have landed.
inline void Trace(const Tegra::MemoryManager& memory, VideoCore::RasterizerInterface& rasterizer,
                  u32 macro, u32 method, GPUVAddr source, size_t size) {
    static constexpr u64 max_reads = 4000;
    static std::atomic<u64> reads{};
    const u64 read = reads.fetch_add(1, std::memory_order_relaxed) + 1;
    if (read > max_reads) {
        if (read % 10000 == 0) {
            LOG_INFO(HW_GPU, "Query DMA read of pending reports ({} so far)", read);
        }
        return;
    }
    std::array<u32, 4> words{};
    const size_t bytes = (std::min)(size, sizeof(words));
    memory.ReadBlockUnsafe(source, words.data(), bytes);
    LOG_INFO(HW_GPU,
             "Query DMA read #{} of pending reports: macro={:#x} method={:#x} gpu={:#x} "
             "bytes={:#x} words={:08x}",
             read, macro, method, source, size, fmt::join(words, ","));
    rasterizer.SyncOperation([&memory, source, bytes, read] {
        std::array<u32, 4> landed{};
        memory.ReadBlockUnsafe(source, landed.data(), bytes);
        LOG_INFO(HW_GPU, "Query DMA read #{} landed words={:08x}", read, fmt::join(landed, ","));
    });
}

/// EDEN_NX2_QUERY_DMA_CHECK=1: every MME DMA read on the back that covered a report still in the
/// query cache compares the words the macro got with the same words once the next fence landed.
/// Every 10 s: reads checked, reads that differ, and those that read zero and landed non-zero.
inline bool CheckEnabled() {
    static const bool enabled = std::getenv("EDEN_NX2_QUERY_DMA_CHECK") != nullptr;
    return enabled;
}

struct CheckState {
    std::atomic<u64> checked{};
    std::atomic<u64> differ{};
    std::atomic<u64> zero_then_set{};
    std::atomic<u64> logged{};
    std::atomic<s64> next_report{};
};

inline CheckState& GetCheckState() {
    static CheckState state;
    return state;
}

inline void CheckReport() {
    auto& state = GetCheckState();
    const s64 now = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    s64 next = state.next_report.load(std::memory_order_relaxed);
    if (now < next ||
        !state.next_report.compare_exchange_strong(next, now + 10, std::memory_order_relaxed)) {
        return;
    }
    LOG_INFO(HW_GPU,
             "Query DMA check in 10 s: {} reads of cached reports, {} landed different, {} read "
             "zero and landed non-zero",
             state.checked.exchange(0, std::memory_order_relaxed),
             state.differ.exchange(0, std::memory_order_relaxed),
             state.zero_then_set.exchange(0, std::memory_order_relaxed));
}

inline void Check(const Tegra::MemoryManager& memory, VideoCore::RasterizerInterface& rasterizer,
                  u32 macro, GPUVAddr source, size_t size) {
    std::array<u32, 6> words{};
    const size_t bytes = (std::min)(size, sizeof(words));
    memory.ReadBlockUnsafe(source, words.data(), bytes);
    GetCheckState().checked.fetch_add(1, std::memory_order_relaxed);
    rasterizer.SyncOperation([&memory, source, bytes, words, macro] {
        std::array<u32, 6> landed{};
        memory.ReadBlockUnsafe(source, landed.data(), bytes);
        auto& state = GetCheckState();
        // Words 0-1 and 4-5 hold the two counts a conditional compares; 2-3 are a timestamp.
        const auto values_differ = [&] {
            return landed[0] != words[0] || landed[1] != words[1] || landed[4] != words[4] ||
                   landed[5] != words[5];
        };
        if (values_differ()) {
            state.differ.fetch_add(1, std::memory_order_relaxed);
            const bool read_zero = words[0] == 0 && words[1] == 0;
            const bool landed_set = landed[0] != 0 || landed[1] != 0;
            if (read_zero && landed_set) {
                state.zero_then_set.fetch_add(1, std::memory_order_relaxed);
            }
            if (state.logged.fetch_add(1, std::memory_order_relaxed) < 64) {
                LOG_INFO(HW_GPU,
                         "Query DMA check: macro={:#x} gpu={:#x} read={:08x} landed={:08x}", macro,
                         source, fmt::join(words, ","), fmt::join(landed, ","));
            }
        }
        CheckReport();
    });
    CheckReport();
}

} // namespace VideoCommon::QueryDma
