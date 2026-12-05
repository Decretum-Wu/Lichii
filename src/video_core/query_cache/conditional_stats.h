// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <mutex>
#include <string_view>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/logging.h"

// EDEN_NX2_CONDITIONAL_STATS=1: once a second with any dynamic render enable, how each
// conditional rendering decision was taken (the host path, or the CPU's verdict by mode), and the
// first CPU skips with the words they read. EDEN_NX2_CONDITIONAL_ALWAYS=1: every draw renders.
namespace VideoCommon::ConditionalStats {

inline constexpr std::array<std::string_view, 10> HostPaths{
    "extension-unavailable", "uncached",          "guest-synchronized", "driver-bypass",
    "initial-zero",          "current-zero",      "accuracy-bypass",    "query-cache-bypass",
    "resolve-compare",       "resolve-zero",
};
inline constexpr std::size_t NumModes = 5;

inline bool Enabled() {
    static const bool enabled = std::getenv("EDEN_NX2_CONDITIONAL_STATS") != nullptr;
    return enabled;
}

inline bool Always() {
    static const bool always = std::getenv("EDEN_NX2_CONDITIONAL_ALWAYS") != nullptr;
    return always;
}

struct State {
    std::array<std::atomic<u64>, HostPaths.size()> host{};
    /// [mode][execute]
    std::array<std::array<std::atomic<u64>, 2>, NumModes> cpu{};
    std::atomic<u64> cpu_other{};
    std::atomic<u64> always{};
    std::atomic<u64> skips_logged{};
    std::mutex flush_mutex;
    std::chrono::steady_clock::time_point next_flush{};
};

inline State& Get() {
    static State state;
    return state;
}

inline void Flush() {
    auto& state = Get();
    const auto now = std::chrono::steady_clock::now();
    std::unique_lock lock{state.flush_mutex, std::try_to_lock};
    if (!lock.owns_lock() || now < state.next_flush) {
        return;
    }
    state.next_flush = now + std::chrono::seconds{1};
    std::string host;
    u64 dynamic = 0;
    for (std::size_t i = 0; i < HostPaths.size(); ++i) {
        const u64 count = state.host[i].exchange(0, std::memory_order_relaxed);
        dynamic += count;
        if (count != 0) {
            host += fmt::format(" {}={}", HostPaths[i], count);
        }
    }
    std::string cpu;
    for (std::size_t mode = 0; mode < NumModes; ++mode) {
        const u64 skip = state.cpu[mode][0].exchange(0, std::memory_order_relaxed);
        const u64 draw = state.cpu[mode][1].exchange(0, std::memory_order_relaxed);
        if (mode >= 2) {
            dynamic += skip + draw;
        }
        if (skip != 0 || draw != 0) {
            cpu += fmt::format(" mode{}={}/{}", mode, draw, skip);
        }
    }
    const u64 other = state.cpu_other.exchange(0, std::memory_order_relaxed);
    const u64 always = state.always.exchange(0, std::memory_order_relaxed);
    if (dynamic == 0 && always == 0) {
        return;
    }
    LOG_INFO(HW_GPU, "Conditional render 1 s: host{} | cpu render/skip{}{} | always={}",
             host.empty() ? " none" : host, cpu.empty() ? " none" : cpu,
             other != 0 ? fmt::format(" override={}", other) : std::string{}, always);
}

inline void NoteHost(std::string_view path) {
    auto& state = Get();
    for (std::size_t i = 0; i < HostPaths.size(); ++i) {
        if (HostPaths[i] == path) {
            state.host[i].fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    Flush();
}

inline void NoteAlways() {
    Get().always.fetch_add(1, std::memory_order_relaxed);
    Flush();
}

/// override_used: the render enable override let the mode decide.
inline void NoteCpu(bool override_used, u32 mode, bool execute, u64 address, bool operands_read,
                    const u32* words) {
    auto& state = Get();
    if (!override_used || mode >= NumModes) {
        state.cpu_other.fetch_add(1, std::memory_order_relaxed);
    } else {
        state.cpu[mode][execute ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
        if (!execute && operands_read &&
            state.skips_logged.fetch_add(1, std::memory_order_relaxed) < 64) {
            LOG_INFO(HW_GPU,
                     "Conditional render CPU skip: gpu={:#x} mode={} words={:#x} {:#x} {:#x} "
                     "{:#x} {:#x} {:#x}",
                     address, mode, words[0], words[1], words[2], words[3], words[4], words[5]);
        }
    }
    Flush();
}

} // namespace VideoCommon::ConditionalStats
