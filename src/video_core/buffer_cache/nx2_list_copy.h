// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <optional>

#include "common/common_types.h"
#include "video_core/buffer_cache/command_arena.h"

namespace VideoCommon {

class Nx2ListCopySequence {
public:
    static bool IsToken(u64 value) {
        return (value & Tag) != 0;
    }

    u64 Next() {
        return Tag | clock.Close();
    }

    std::optional<u64> TickOf(u64 token) const {
        return clock.TickOf(token & ~Tag);
    }

    void Complete(u64 token, u64 tick) {
        clock.Map(token & ~Tag, tick);
        played.store(token, std::memory_order_release);
        played.notify_all();
    }

    void Wait(u64 token) const {
        for (u64 last = played.load(std::memory_order_acquire); last < token;
             last = played.load(std::memory_order_acquire)) {
            played.wait(last, std::memory_order_acquire);
        }
    }

private:
    static constexpr u64 Tag = u64{1} << 63;
    ArenaClock clock;
    std::atomic<u64> played{};
};

struct Nx2ListCopyRange {
    u64 writes{};
    u64 completion{};
    u32 begin{};
    u32 end{};

    bool Covers(u64 current_writes, u64 offset, u64 size) const {
        return completion != 0 && writes == current_writes && begin <= offset &&
               offset + size <= end;
    }
};

} // namespace VideoCommon
