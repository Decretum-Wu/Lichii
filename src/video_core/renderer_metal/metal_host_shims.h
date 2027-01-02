// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"
#include "common/settings.h"

// Stand-ins for the fork's phone budgets while the port is brought up.
namespace VideoCommon::HostBudget {
inline constexpr u64 Reserve = u64{768} << 20;
inline constexpr bool Active() { return false; }
inline constexpr u64 Available(u64) { return 0; }
} // namespace VideoCommon::HostBudget

namespace VideoCommon::Nx2Perf {
enum class Opt { FenceFlush };
inline constexpr bool On(Opt) { return false; }
/// The frame period the game asks for: nx2 doesn't publish it, the pacer measures the frames.
inline std::atomic<long long> g_guest_frame_interval_ns{0};
inline std::atomic<long long> g_host_refresh_ns{0};
} // namespace VideoCommon::Nx2Perf

namespace VideoCore::Nx2Debug {
inline bool DelayedFences() {
    return Settings::IsGPUFenceBehaviorBalanced() || Settings::IsGPUFenceBehaviorAccurate();
}
} // namespace VideoCore::Nx2Debug

namespace Common::PlatformEvents {
inline u32 MemoryPressureGeneration() { return 0; }
inline u64 AvailableProcessMemory() { return 0; }
template <typename F>
int AddBackgroundListener(F&&) { return 0; }
inline void RemoveBackgroundListener(int) {}
template <typename F>
void SetGraphicsMemoryReport(F&&) {}
} // namespace Common::PlatformEvents
