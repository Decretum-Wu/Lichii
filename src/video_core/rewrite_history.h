// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <unordered_map>

#include "common/common_types.h"

namespace VideoCommon {

/// The last two frames the GPU wrote something in: tells an output the title rewrites every few
/// frames from memory it wrote once, or used for something else before.
class RewriteFrames {
public:
    /// Longest gap between two writes of a recurring output. Titles rotate per-frame outputs
    /// through two or three copies, and ping-pong some of them on top.
    static constexpr u64 MAX_GAP = 8;

    /// @return True when this is the first write of the frame.
    bool Note(u64 frame) noexcept {
        if (last == frame + 1) {
            return false;
        }
        previous = last;
        last = frame + 1;
        return true;
    }

    /// Whether it was written in two frames at most MAX_GAP apart, the last one at most MAX_GAP
    /// before `frame`.
    [[nodiscard]] bool Recurring(u64 frame) const noexcept {
        return previous != 0 && last - previous <= MAX_GAP && !Expired(frame);
    }

    [[nodiscard]] bool Expired(u64 frame) const noexcept {
        return frame + 1 > last + MAX_GAP;
    }

private:
    u64 last = 0;     ///< frame + 1, or 0
    u64 previous = 0; ///< frame + 1 of the frame before `last` it was written in, or 0
};

/// Which buffer ranges the GPU rewrites every few frames, by the address each write starts at.
class RewrittenRanges {
public:
    void Note(DAddr addr, u32 size, u64 frame) {
        Range& range = ranges[addr];
        if (range.frames.Note(frame)) {
            range.previous_size = range.last_size;
            range.last_size = size;
        } else {
            range.last_size = (std::max)(range.last_size, size);
        }
    }

    /// Whether recurring writes cover every byte of the range.
    [[nodiscard]] bool Cover(DAddr addr, u64 size, u64 frame) const {
        const DAddr end = addr + size;
        while (addr < end) {
            const auto it = ranges.find(addr);
            if (it == ranges.end() || !it->second.frames.Recurring(frame)) {
                return false;
            }
            const u32 covered = (std::min)(it->second.last_size, it->second.previous_size);
            if (covered == 0) {
                return false;
            }
            addr += covered;
        }
        return true;
    }

    /// Drops the ranges that no longer count.
    void Trim(u64 frame) {
        std::erase_if(ranges, [frame](const auto& entry) {
            return entry.second.frames.Expired(frame);
        });
    }

private:
    struct Range {
        RewriteFrames frames;
        u32 last_size = 0;
        u32 previous_size = 0;
    };

    std::unordered_map<DAddr, Range> ranges;
};

} // namespace VideoCommon
