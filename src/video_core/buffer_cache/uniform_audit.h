// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "common/cityhash.h"
#include "common/common_types.h"
#include "common/logging.h"

namespace VideoCommon {

/// EDEN_NX2_UNIFORM_AUDIT=1 (diagnostic, #3285): after every small uniform bind that goes over
/// a stream allocation, reads back the bytes the host GPU will read and compares them with the
/// bytes the shader must see (guest memory, or the inline snapshot on GPURender). At the next
/// tick it checks that the allocations of the previous ticks whose GPU work is not done still
/// hold those bytes. Changes nothing it audits.
[[nodiscard]] inline bool UniformAuditEnabled() noexcept {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_UNIFORM_AUDIT");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

class UniformAudit {
public:
    enum class Path : u8 {
        Keep,   ///< RebindKeptUniform
        Reuse,  ///< BindSmallUniformReusing rebound the slot's allocation
        Fresh,  ///< BindSmallUniformReusing allocated and copied
        Direct, ///< ... in a direct burst (no compare)
        Count,
    };

    explicit UniformAudit(const char* side_) : side{side_} {}

    /// `bound`: the bytes the host GPU reads (nullptr when not a stream allocation).
    void Check(Path path, size_t stage, u32 slot, u64 addr, u32 size, const u8* bound,
               const u8* expected, u64 tick) {
        auto& c = counts[static_cast<size_t>(path)];
        ++c.binds;
        if (bound == nullptr) {
            ++c.unchecked;
            return;
        }
        if (std::memcmp(bound, expected, size) != 0) {
            ++c.differ;
            if (logged_differ++ < 32) {
                u32 first = 0;
                while (first < size && bound[first] == expected[first]) {
                    ++first;
                }
                const u32 word = first & ~3u;
                u32 bound_word{}, expected_word{};
                std::memcpy(&bound_word, bound + word, (std::min)(4u, size - word));
                std::memcpy(&expected_word, expected + word, (std::min)(4u, size - word));
                LOG_ERROR(HW_GPU,
                          "Uniform audit ({}): {} bind stage {} slot {} at {:#x}+{:#x} tick {}: "
                          "bound bytes differ from memory at +{:#x} ({:#010x}, memory {:#010x})",
                          side, PathName(path), stage, slot, addr, size, tick, word, bound_word,
                          expected_word);
            }
        }
        entries.push_back(Entry{
            .ptr = bound,
            .hash = Common::CityHash64(reinterpret_cast<const char*>(bound), size),
            .tick = tick,
            .addr = addr,
            .size = size,
            .stage = static_cast<u8>(stage),
            .slot = static_cast<u8>(slot),
            .path = path,
        });
    }

    /// A keep bound a stream copy of a range the buffer cache holds GPU-written data for: the
    /// classic path would bind the buffer instead.
    void NoteKeptOverGpuWrite(size_t stage, u32 slot, u64 addr, u32 size, u64 tick) {
        ++kept_over_gpu_writes;
        if (logged_gpu++ < 32) {
            LOG_ERROR(HW_GPU,
                      "Uniform audit ({}): keep bind stage {} slot {} at {:#x}+{:#x} tick {} over a "
                      "GPU-modified range",
                      side, stage, slot, addr, size, tick);
        }
    }

    /// Before a bind in `tick`: the allocations bound in earlier ticks must still hold their bytes
    /// while `is_free(their tick)` is false (the ring may hand their space out only after).
    template <class IsFree>
    void Recheck(u64 tick, IsFree&& is_free) {
        if (tick == last_tick) {
            return;
        }
        last_tick = tick;
        size_t kept = 0;
        for (const Entry& e : entries) {
            if (e.tick >= tick) {
                entries[kept++] = e;
                continue;
            }
            auto& c = counts[static_cast<size_t>(e.path)];
            if (is_free(e.tick)) {
                ++c.late_unchecked;
                continue;
            }
            ++c.late_checked;
            if (Common::CityHash64(reinterpret_cast<const char*>(e.ptr), e.size) != e.hash) {
                ++c.overwritten;
                if (logged_overwritten++ < 32) {
                    LOG_ERROR(HW_GPU,
                              "Uniform audit ({}): {} bind stage {} slot {} at {:#x}+{:#x} from "
                              "tick {} was overwritten before tick {} finished (now {})",
                              side, PathName(e.path), e.stage, e.slot, e.addr, e.size, e.tick,
                              e.tick, tick);
                }
            }
        }
        entries.resize(kept);
        Report();
    }

private:
    struct Entry {
        const u8* ptr;
        u64 hash;
        u64 tick;
        u64 addr;
        u32 size;
        u8 stage;
        u8 slot;
        Path path;
    };
    struct Counts {
        u64 binds{};
        u64 unchecked{};
        u64 differ{};
        u64 late_checked{};
        u64 late_unchecked{};
        u64 overwritten{};
    };

    static const char* PathName(Path path) {
        static constexpr std::array<const char*, static_cast<size_t>(Path::Count)> names{
            "keep", "reuse", "fresh", "direct"};
        return names[static_cast<size_t>(path)];
    }

    void Report() {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_report < std::chrono::seconds{10}) {
            return;
        }
        last_report = now;
        LOG_INFO(HW_GPU, "Uniform audit ({}): {} keeps over GPU-modified ranges", side,
                 kept_over_gpu_writes);
        for (size_t i = 0; i < counts.size(); ++i) {
            const Counts& c = counts[i];
            LOG_INFO(HW_GPU,
                     "Uniform audit ({}) {}: {} binds, {} differ from memory, {} unchecked; "
                     "{} rechecked later, {} overwritten in flight, {} done before the recheck",
                     side, PathName(static_cast<Path>(i)), c.binds, c.differ, c.unchecked,
                     c.late_checked, c.overwritten, c.late_unchecked);
        }
    }

    const char* side;
    std::array<Counts, static_cast<size_t>(Path::Count)> counts{};
    std::vector<Entry> entries;
    u64 last_tick{~u64{0}};
    u32 logged_differ{};
    u32 logged_overwritten{};
    u32 logged_gpu{};
    u64 kept_over_gpu_writes{};
    std::chrono::steady_clock::time_point last_report{};
};

} // namespace VideoCommon
