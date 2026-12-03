// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/logging.h"
#include "core/ffr_fault_trace.h"

namespace Core::FfrWriteWatch {

/// EDEN_NX2_FFR_WRITE_WATCH (#1222): a page of transition records is put on the debug path so a store
/// to a record's table slot traps, and the writer lands in a lock-free ring instead of a log line.
/// EDEN_NX2_FFR_WRITE_TRACE (#1222): every scalar store inside the transition window is recorded, so a
/// writer that stays inside the routine shows up without a watchpoint.
inline bool WatchEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_FFR_WRITE_WATCH");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

inline bool TraceEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_FFR_WRITE_TRACE");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

inline constexpr std::size_t CoreCount = 8;
inline constexpr std::size_t PageQueueSize = 64;
inline constexpr std::size_t MaxArmedPages = 64;
inline constexpr std::size_t HitCount = 256;
inline constexpr std::size_t WriteCount = 256;

/// One store to a watched page, as the write path saw it. Filled without any kernel or scheduler lock.
struct Hit {
    u64 address{};
    u64 value{};
    u64 site{};
    u64 lr{};
    u64 tls{};
    u32 core{};
};

/// One scalar store inside the transition window, from the JIT's own instruction location.
struct WriteEvent {
    u64 site{};
    u64 address{};
    u64 value{};
    u64 lr{};
    u64 tls{};
    u32 core{};
    u8 width{};
};

struct State {
    std::mutex arm_mutex;
    std::array<std::atomic<u32>, CoreCount> page_head{};
    std::array<std::atomic<u32>, CoreCount> page_tail{};
    std::array<std::array<u64, PageQueueSize>, CoreCount> pages{};
    std::array<std::atomic<u64>, MaxArmedPages> armed{};
    std::atomic<u32> armed_count{};
    std::atomic<bool> dump_requested{};
    std::atomic<u32> hit_index{};
    std::atomic<u32> hit_flushed{};
    std::array<Hit, HitCount> hits{};
    std::atomic<u32> write_index{};
    std::atomic<u32> write_flushed{};
    std::array<WriteEvent, WriteCount> writes{};
    std::atomic<u64> dropped{};
    std::atomic<u64> ignored{};
};

inline State& Get() {
    static State state;
    return state;
}

/// Called from one core's JIT thread only; drained by that same core before it runs the guest again.
inline void QueuePage(u32 core, u64 page) {
    if (core >= CoreCount) {
        return;
    }
    auto& state = Get();
    const u32 head = state.page_head[core].load(std::memory_order_relaxed);
    const u32 tail = state.page_tail[core].load(std::memory_order_relaxed);
    if (head - tail >= PageQueueSize) {
        state.dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    state.pages[core][head % PageQueueSize] = page;
    state.page_head[core].store(head + 1, std::memory_order_release);
}

/// Pops one queued page. Returns false when the queue is empty.
inline bool PopPage(u32 core, u64& page) {
    if (core >= CoreCount) {
        return false;
    }
    auto& state = Get();
    const u32 head = state.page_head[core].load(std::memory_order_acquire);
    const u32 tail = state.page_tail[core].load(std::memory_order_relaxed);
    if (head == tail) {
        return false;
    }
    page = state.pages[core][tail % PageQueueSize];
    state.page_tail[core].store(tail + 1, std::memory_order_release);
    return true;
}

inline bool IsArmed(u64 page) {
    auto& state = Get();
    const u32 count = state.armed_count.load(std::memory_order_acquire);
    for (u32 i = 0; i < count; ++i) {
        if (state.armed[i].load(std::memory_order_relaxed) == page) {
            return true;
        }
    }
    return false;
}

inline void MarkArmed(u64 page) {
    auto& state = Get();
    const u32 index = state.armed_count.load(std::memory_order_relaxed);
    if (index >= MaxArmedPages) {
        state.dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    state.armed[index].store(page, std::memory_order_relaxed);
    state.armed_count.store(index + 1, std::memory_order_release);
}

/// A watched page holds transition records, so any store to it is a candidate for the writer.
inline bool IsWatched(u64 address) {
    const u32 count = Get().armed_count.load(std::memory_order_acquire);
    if (count == 0) {
        return false;
    }
    const u64 page = address >> 12;
    for (u32 i = 0; i < count; ++i) {
        if (Get().armed[i].load(std::memory_order_relaxed) == page) {
            return true;
        }
    }
    return false;
}

/// Called from the guest's write path. Only a store that zeroes a record the window's loads have
/// seen is kept, so the log stays small enough for the game to run at speed; no logging happens here.
inline void RecordHit(const Hit& hit) {
    auto& state = Get();
    if (hit.value != 0 || !Core::FfrFaultTrace::IsTrackedRecord(hit.address)) {
        state.ignored.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u32 index = state.hit_index.fetch_add(1, std::memory_order_acq_rel);
    if (index - state.hit_flushed.load(std::memory_order_relaxed) >= HitCount) {
        state.dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    state.hits[index % HitCount] = hit;
    state.dump_requested.store(true, std::memory_order_release);
}

/// Called from the JIT's own callback for a store inside the transition window.
inline void RecordWrite(const WriteEvent& write) {
    auto& state = Get();
    const u32 index = state.write_index.fetch_add(1, std::memory_order_acq_rel);
    if (index - state.write_flushed.load(std::memory_order_relaxed) >= WriteCount) {
        state.dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    state.writes[index % WriteCount] = write;
}

/// Logs whatever the rings hold. Runs on the guest thread at a safe exit, never inside the write path.
inline void Flush(const char* why) {
    auto& state = Get();
    const u32 hits = state.hit_index.load(std::memory_order_acquire);
    u32 flushed = state.hit_flushed.load(std::memory_order_relaxed);
    if (flushed != hits) {
        LOG_ERROR(Core_ARM, "FFR watch ({}): {} writes to a watched page", why, hits - flushed);
    }
    for (; flushed != hits; ++flushed) {
        const auto& hit = state.hits[flushed % HitCount];
        LOG_ERROR(Core_ARM,
                  "FFR watch write: @ {:#x} <- {:#x} core={} tls={:#x} site={:#x} lr={:#x}", hit.address,
                  hit.value, hit.core, hit.tls, hit.site, hit.lr);
    }
    state.hit_flushed.store(hits, std::memory_order_release);

    const u32 writes = state.write_index.load(std::memory_order_acquire);
    u32 flushed_writes = state.write_flushed.load(std::memory_order_relaxed);
    if (flushed_writes != writes) {
        LOG_ERROR(Core_ARM, "FFR trace ({}): {} stores in the transition window", why,
                  writes - flushed_writes);
    }
    for (; flushed_writes != writes; ++flushed_writes) {
        const auto& write = state.writes[flushed_writes % WriteCount];
        LOG_ERROR(Core_ARM,
                  "FFR store: site={:#x} write{} @ {:#x} <- {:#x} core={} tls={:#x} lr={:#x}",
                  write.site, write.width, write.address, write.value, write.core, write.tls, write.lr);
    }
    state.write_flushed.store(writes, std::memory_order_release);
}

/// True once a watched page was written; the caller dumps the read ring then and clears it.
inline bool TakeDumpRequest() {
    return Get().dump_requested.exchange(false, std::memory_order_acq_rel);
}

inline std::string Summary() {
    auto& state = Get();
    return fmt::format("FFR watch: armed={} hits={} stores={} ignored={} dropped={}",
                       state.armed_count.load(std::memory_order_relaxed),
                       state.hit_index.load(std::memory_order_relaxed),
                       state.write_index.load(std::memory_order_relaxed),
                       state.ignored.load(std::memory_order_relaxed),
                       state.dropped.load(std::memory_order_relaxed));
}

/// Exercises the queues and rings without a guest, so a diagnostic build can prove the machinery moves
/// entries and never blocks. Returns an empty string on success, or what failed.
inline std::string SelfTest() {
    auto& state = Get();
    for (u32 core = 0; core < CoreCount; ++core) {
        state.page_head[core].store(0, std::memory_order_relaxed);
        state.page_tail[core].store(0, std::memory_order_relaxed);
        for (u32 i = 0; i < PageQueueSize + 8; ++i) {
            QueuePage(core, 0x1000 + i);
        }
        u32 popped = 0;
        u64 page = 0;
        while (PopPage(core, page)) {
            if (!IsArmed(page)) {
                MarkArmed(page);
            }
            ++popped;
        }
        if (popped != PageQueueSize) {
            return fmt::format("core {} popped {} pages, expected {}", core, popped, PageQueueSize);
        }
    }
    if (!IsWatched((0x1000 + 1) << 12)) {
        return "armed page not watched";
    }
    if (IsWatched(0x90000000)) {
        return "unarmed page watched";
    }
    const u64 watched_record = 0x500000;
    Core::FfrFaultTrace::TrackRecord(watched_record, 0x1000);
    for (u32 i = 0; i < HitCount + 16; ++i) {
        RecordHit({.address = watched_record, .value = i == 0 ? u64{1} : u64{0}, .site = 0x10, .lr = 0x20,
                   .tls = 0x30, .core = 0});
    }
    if (state.hit_index.load() != HitCount + 15) {
        return fmt::format("hit ring kept {} entries, expected {}", state.hit_index.load(),
                           HitCount + 15);
    }
    if (state.ignored.load() == 0) {
        return "an unrelated hit was not filtered";
    }
    for (u32 i = 0; i < WriteCount + 16; ++i) {
        RecordWrite({.site = 0x10, .address = 0x1000, .value = 0, .lr = 0x20, .tls = 0x30, .core = 0,
                     .width = 64});
    }
    if (!TakeDumpRequest()) {
        return "dump request not raised";
    }
    if (state.dropped.load() < 32) {
        return "overflow was not counted";
    }
    // Leave the state as a normal run would start it, so a selftest run still traces.
    state.hit_flushed.store(state.hit_index.load(std::memory_order_relaxed), std::memory_order_relaxed);
    state.write_flushed.store(state.write_index.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
    state.dump_requested.store(false, std::memory_order_relaxed);
    state.armed_count.store(0, std::memory_order_relaxed);
    state.dropped.store(0, std::memory_order_relaxed);
    state.ignored.store(0, std::memory_order_relaxed);
    return {};
}

} // namespace Core::FfrWriteWatch
