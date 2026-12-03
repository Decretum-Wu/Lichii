// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "common/logging.h"
#include "common/page_table.h"
#include "core/memory.h"

namespace Core::FfrFaultTrace {

/// EDEN_NX2_FFR_FAULT_TRACE (#1222): one scalar read of Final Fantasy Resonance's transition code
/// (main+0x164D800..0x164DA30), captured from the JIT's exact instruction PC and value.
struct Read {
    u64 tls{};
    u64 site{};
    u64 address{};
    u64 value{};
    u64 core{};
    u8 width{};
    u8 page{};
};

/// EDEN_NX2_FFR_FAULT_TRACE (#1222): one transition record's table pointer, as the window's
/// record loads (main+0x164D8E8, 0x164D920, 0x164D938, 0x164D974) saw it over the whole run.
struct TrackedRecord {
    u64 record{};
    u64 first{};
    u64 last{};
    u32 reads{};
    bool used{};
};

/// EDEN_NX2_FFR_FAULT_TRACE (#1222): the transition frame's registers, taken at the reads that
/// sit just before the two calls the panic comes from, so a call's arguments survive into the dump.
struct Snapshot {
    u64 site{};
    u64 x0{};
    u64 x1{};
    u64 x2{};
    u64 x3{};
    u64 x4{};
    u64 x5{};
    u64 x20{};
    u64 x21{};
    u64 x24{};
    u64 x27{};
    u64 x28{};
    u64 x29{};
    u64 sp{};
    u32 hits{};
};

inline constexpr std::size_t ReadCount = 128;
inline constexpr std::size_t RecordCount = 4096;
inline constexpr std::size_t SnapshotCount = 4;
inline constexpr u32 MaxDumps = 4;
inline constexpr u32 MaxRecordDumps = 4;

struct State {
    std::mutex mutex;
    std::atomic<u64> base{};
    std::array<Read, ReadCount> reads{};
    std::size_t count{};
    u32 dumps{};
    std::array<TrackedRecord, RecordCount> records{};
    u64 tracked{};
    u64 null_first{};
    u64 cleared{};
    u64 overflow{};
    u32 record_dumps{};
    std::array<Snapshot, SnapshotCount> snapshots{};
    u32 snapshot_count{};
    std::atomic<u64> free_target{};
    std::atomic<u64> free_calls{};
};

inline State& Get() {
    static State state;
    return state;
}

inline void Arm(u64 base) {
    Get().base.store(base, std::memory_order_relaxed);
}

inline u64 Base() {
    return Get().base.load(std::memory_order_relaxed);
}

inline bool Armed() {
    return Base() != 0;
}

inline const char* PageName(u8 page) {
    switch (static_cast<Common::PageType>(page)) {
    case Common::PageType::Unmapped: return "unmapped";
    case Common::PageType::Memory: return "memory";
    case Common::PageType::DebugMemory: return "debug";
    case Common::PageType::RasterizerCachedMemory: return "gpu";
    }
    return "?";
}

/// Records a read, and returns true when it reached an unmapped address and should dump the ring.
inline bool Record(Read read, bool unmapped) {
    std::scoped_lock lock{Get().mutex};
    Get().reads[Get().count++ % ReadCount] = read;
    return unmapped;
}

inline std::string Window(Core::Memory::Memory& memory, u64 base) {
    std::string text = fmt::format("FFR fault trace: main={:#x}", base);
    for (u64 offset = 0x164D800; offset < 0x164DA30; offset += 16 * sizeof(u32)) {
        std::string words;
        for (u64 at = offset; at < std::min<u64>(offset + 16 * sizeof(u32), 0x164DA30);
             at += sizeof(u32)) {
            const auto* ptr = memory.GetPointerSilent(base + at);
            u32 instruction = 0;
            if (ptr == nullptr) {
                words += " ????????";
                continue;
            }
            std::memcpy(&instruction, ptr, sizeof(instruction));
            words += fmt::format(" {:08x}", instruction);
        }
        text += fmt::format("\nFFR text: main+{:#x}:{}", offset, words);
    }
    return text;
}

/// A guest code window with its words, so a callee's own check can be read from the log.
inline std::string TextRange(Core::Memory::Memory& memory, u64 base, u64 offset, u64 size) {
    std::string text;
    const u64 end = offset + size;
    for (u64 start = offset; start < end; start += 16 * sizeof(u32)) {
        std::string words;
        for (u64 at = start; at < std::min<u64>(start + 16 * sizeof(u32), end);
             at += sizeof(u32)) {
            const auto* ptr = memory.GetPointerSilent(base + at);
            u32 instruction = 0;
            if (ptr == nullptr) {
                words += " ????????";
                continue;
            }
            std::memcpy(&instruction, ptr, sizeof(instruction));
            words += fmt::format(" {:08x}", instruction);
        }
        text += fmt::format("\nFFR code: main+{:#x}:{}", start, words);
    }
    return text;
}

/// A guest code window at an absolute address, for code in a module whose base isn't main's.
inline std::string CodeAt(Core::Memory::Memory& memory, u64 address, u64 size) {
    std::string text;
    const u64 end = address + size;
    for (u64 start = address; start < end; start += 16 * sizeof(u32)) {
        std::string words;
        for (u64 at = start; at < std::min<u64>(start + 16 * sizeof(u32), end);
             at += sizeof(u32)) {
            const auto* ptr = memory.GetPointerSilent(at);
            u32 instruction = 0;
            if (ptr == nullptr) {
                words += " ????????";
                continue;
            }
            std::memcpy(&instruction, ptr, sizeof(instruction));
            words += fmt::format(" {:08x}", instruction);
        }
        text += fmt::format("\nFFR free code: {:#x}:{}", start, words);
    }
    return text;
}

/// Keeps the last registers seen at each traced call site.
inline void Capture(const Snapshot& snapshot) {
    std::scoped_lock lock{Get().mutex};
    for (u32 i = 0; i < Get().snapshot_count; ++i) {
        if (Get().snapshots[i].site != snapshot.site) {
            continue;
        }
        const u32 hits = Get().snapshots[i].hits;
        Get().snapshots[i] = snapshot;
        Get().snapshots[i].hits = hits + 1;
        return;
    }
    if (Get().snapshot_count < SnapshotCount) {
        Get().snapshots[Get().snapshot_count++] = snapshot;
        Get().snapshots[Get().snapshot_count - 1].hits = 1;
    }
}

/// Tracks a record's table pointer. Returns true when a record that once held a table now reads
/// zero, which is the moment its owner cleared or freed it; null_first also comes back for the
/// report so a record that was never constructed can be told apart.
inline bool TrackRecord(u64 record, u64 table) {
    std::scoped_lock lock{Get().mutex};
    const std::size_t start = (record >> 4) % RecordCount;
    for (std::size_t i = 0; i < RecordCount; ++i) {
        auto& entry = Get().records[(start + i) % RecordCount];
        if (!entry.used) {
            entry.used = true;
            entry.record = record;
            entry.first = entry.last = table;
            entry.reads = 1;
            ++Get().tracked;
            if (table == 0) {
                ++Get().null_first;
            }
            return false;
        }
        if (entry.record != record) {
            continue;
        }
        ++entry.reads;
        const bool lost = entry.last != 0 && table == 0;
        entry.last = table;
        if (lost) {
            ++Get().cleared;
        }
        return lost;
    }
    ++Get().overflow;
    return false;
}

/// True when the window's record loads have seen this address. Used to keep the write watch's
/// logging to the slots a record read actually touches.
inline bool IsTrackedRecord(u64 record) {
    std::scoped_lock lock{Get().mutex};
    const std::size_t start = (record >> 4) % RecordCount;
    for (std::size_t i = 0; i < RecordCount; ++i) {
        const auto& entry = Get().records[(start + i) % RecordCount];
        if (!entry.used || entry.record == record) {
            return entry.used;
        }
    }
    return false;
}

/// The run-long record summary printed with every dump.
inline std::string RecordSummary() {
    std::scoped_lock lock{Get().mutex};
    std::string text = fmt::format(
        "FFR records: tracked={} never_set={} cleared={} overflow={}", Get().tracked,
        Get().null_first, Get().cleared, Get().overflow);
    std::size_t shown = 0;
    for (const auto& entry : Get().records) {
        if (!entry.used || (entry.first != 0 && entry.last == 0) || shown >= 12) {
            continue;
        }
        text += fmt::format("\nFFR record: {} first={:#x} last={:#x} reads={}", entry.record,
                            entry.first, entry.last, entry.reads);
        ++shown;
    }
    return text;
}

/// The registers the transition frame had at each traced call site.
inline std::string SnapshotSummary() {
    std::scoped_lock lock{Get().mutex};
    std::string text;
    const u64 base = Base();
    for (u32 i = 0; i < Get().snapshot_count; ++i) {
        const auto& s = Get().snapshots[i];
        text += fmt::format(
            "\nFFR call: main+{:#x} x0={:#x} x1={:#x} x2={:#x} x3={:#x} x4={:#x} x5={:#x} "
            "x20={:#x} x21={:#x} x24={:#x} x27={:#x} x28={:#x} x29={:#x} sp={:#x} hits={}",
            s.site >= base ? s.site - base : s.site, s.x0, s.x1, s.x2, s.x3, s.x4, s.x5, s.x20,
            s.x21, s.x24, s.x27, s.x28, s.x29, s.sp, s.hits);
    }
    return text;
}

/// The free trampoline the transition's destroy call reaches (main+0xB70F8) dispatches through a
/// vtable slot to the game's allocator. Keeping the last target lets the dump carry the allocator's
/// own free code next to the store that overwrote the record.
inline void RecordFreeTarget(u64 target) {
    Get().free_target.store(target, std::memory_order_relaxed);
    Get().free_calls.fetch_add(1, std::memory_order_relaxed);
}

inline std::string FreeTargetSummary() {
    const u64 target = Get().free_target.load(std::memory_order_relaxed);
    const u64 calls = Get().free_calls.load(std::memory_order_relaxed);
    const u64 base = Base();
    if (target == 0) {
        return fmt::format("\nFFR free target: none after {} trampoline calls", calls);
    }
    if (target >= base && target - base < 0x10000000) {
        return fmt::format("\nFFR free target: main+{:#x} after {} trampoline calls",
                           target - base, calls);
    }
    return fmt::format("\nFFR free target: {:#x} outside main after {} trampoline calls", target,
                       calls);
}

/// Copies the ring in order and spends one dump, or returns nothing when the budget is spent.
inline std::vector<Read> ClaimDump(bool record_event = false) {
    std::scoped_lock lock{Get().mutex};
    u32& used = record_event ? Get().record_dumps : Get().dumps;
    if (used >= (record_event ? MaxRecordDumps : MaxDumps)) {
        return {};
    }
    ++used;
    const std::size_t first = Get().count - std::min(Get().count, ReadCount);
    std::vector<Read> reads;
    reads.reserve(Get().count - first);
    for (std::size_t i = first; i < Get().count; ++i) {
        reads.push_back(Get().reads[i % ReadCount]);
    }
    return reads;
}

inline void Dump(const char* why, Core::Memory::Memory& memory, u64 lr, u64 sp,
                  bool record_event = false) {
    const auto reads = ClaimDump(record_event);
    if (reads.empty()) {
        return;
    }
    const u64 base = Base();
    LOG_ERROR(Core_ARM, "FFR fault trace ({}): {} reads, main={:#x}, lr={:#x}, sp={:#x}", why,
              reads.size(), base, lr, sp);
    LOG_ERROR(Core_ARM, "{}", RecordSummary());
    for (const auto& read : reads) {
        LOG_ERROR(Core_ARM, "FFR load: main+{:#x} read{} @ {:#x} -> {:#x} core={} tls={:#x} page={}",
                  read.site - base, read.width, read.address, read.value, read.core, read.tls,
                  PageName(read.page));
    }
    LOG_ERROR(Core_ARM, "{}{}", Window(memory, base), SnapshotSummary());
    // The two callees the panic comes from and the caller of the transition routine, so the check
    // that failed is in the log next to the arguments it saw.
    LOG_ERROR(Core_ARM, "{}", TextRange(memory, base, 0xbca4f0, 0x300));
    LOG_ERROR(Core_ARM, "{}", TextRange(memory, base, 0x5d500, 0x400));
    LOG_ERROR(Core_ARM, "{}", TextRange(memory, base, 0xb70f8, 0x300));
    LOG_ERROR(Core_ARM, "{}", TextRange(memory, base, 0x1643f00, 0x800));
    // The transition routine's prologue and its single return, where the temporary in [x29,#-64]
    // and the walk's bounds are built, and the gather itself above.
    LOG_ERROR(Core_ARM, "{}", TextRange(memory, base, 0x164d620, 0x1e0));
    // The allocator the destroy call dispatches to, so the store that overwrites the record's first
    // word can be read where it happens.
    LOG_ERROR(Core_ARM, "{}", FreeTargetSummary());
    const u64 free_target = Get().free_target.load(std::memory_order_relaxed);
    if (free_target != 0) {
        LOG_ERROR(Core_ARM, "{}", CodeAt(memory, free_target, 0x300));
    }
    // The pointer slots the transition code read from, so a float matrix or a stale object shows.
    u64 dumped[4]{};
    std::size_t dumped_count = 0;
    for (auto it = reads.rbegin(); it != reads.rend() && dumped_count < 4; ++it) {
        if (it->page == static_cast<u8>(Common::PageType::Unmapped)) {
            continue;
        }
        const u64 slot = it->address & ~u64{63};
        bool seen = false;
        for (std::size_t i = 0; i < dumped_count; ++i) {
            seen |= slot == dumped[i];
        }
        if (seen) {
            continue;
        }
        dumped[dumped_count++] = slot;
        std::string bytes;
        for (u64 at = slot; at < slot + 64; at += 8) {
            const auto* ptr = memory.GetPointerSilent(at);
            u64 word = 0;
            if (ptr == nullptr) {
                bytes += " ????????";
                continue;
            }
            std::memcpy(&word, ptr, sizeof(word));
            bytes += fmt::format(" {:016x}", word);
        }
        LOG_ERROR(Core_ARM, "FFR source: main+{:#x} around {:#x}:{}",
                  (it->site & ~u64{1}) - base, slot, bytes);
    }
}

} // namespace Core::FfrFaultTrace
