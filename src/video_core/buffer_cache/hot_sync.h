// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"

namespace VideoCommon {

/// Moves when newly submitted commands start to run and when a GPU wait (semaphore or syncpoint
/// acquire) completes: the points after which a game may expect the GPU to see its CPU writes.
/// A CPU write between two of them races the GPU on the console too, so a hot page compared with
/// its uploaded bytes once since the last move needs no second comparison (HotIntraFrameCheck).
inline std::atomic<u64> g_hot_sync_generation{1};

inline void NoteHotSyncPoint() {
    g_hot_sync_generation.fetch_add(1, std::memory_order_acq_rel);
}

[[nodiscard]] inline u64 HotSyncGeneration() {
    return g_hot_sync_generation.load(std::memory_order_acquire);
}

} // namespace VideoCommon
