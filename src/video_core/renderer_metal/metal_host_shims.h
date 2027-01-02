// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

// Stand-ins for the fork's phone budgets while the port is brought up.
namespace VideoCommon::HostBudget {
inline constexpr u64 Reserve = u64{768} << 20;
inline constexpr bool Active() { return false; }
inline constexpr u64 Available(u64) { return 0; }
} // namespace VideoCommon::HostBudget

namespace Common::PlatformEvents {
inline u32 MemoryPressureGeneration() { return 0; }
inline u64 AvailableProcessMemory() { return 0; }
template <typename F>
int AddBackgroundListener(F&&) { return 0; }
inline void RemoveBackgroundListener(int) {}
template <typename F>
void SetGraphicsMemoryReport(F&&) {}
} // namespace Common::PlatformEvents
