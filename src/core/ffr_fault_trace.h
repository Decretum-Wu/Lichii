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

inline constexpr std::size_t ReadCount = 128;
inline constexpr u32 MaxDumps = 4;

struct State {
    std::mutex mutex;
    std::atomic<u64> base{};
    std::array<Read, ReadCount> reads{};
    std::size_t count{};
    u32 dumps{};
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

/// Copies the ring in order and spends one dump, or returns nothing when the budget is spent.
inline std::vector<Read> ClaimDump() {
    std::scoped_lock lock{Get().mutex};
    if (Get().dumps >= MaxDumps) {
        return {};
    }
    ++Get().dumps;
    const std::size_t first = Get().count - std::min(Get().count, ReadCount);
    std::vector<Read> reads;
    reads.reserve(Get().count - first);
    for (std::size_t i = first; i < Get().count; ++i) {
        reads.push_back(Get().reads[i % ReadCount]);
    }
    return reads;
}

inline void Dump(const char* why, Core::Memory::Memory& memory, u64 lr, u64 sp) {
    const auto reads = ClaimDump();
    if (reads.empty()) {
        return;
    }
    const u64 base = Base();
    LOG_ERROR(Core_ARM, "FFR fault trace ({}): {} reads, main={:#x}, lr={:#x}, sp={:#x}", why,
              reads.size(), base, lr, sp);
    for (const auto& read : reads) {
        LOG_ERROR(Core_ARM, "FFR load: main+{:#x} read{} @ {:#x} -> {:#x} core={} tls={:#x} page={}",
                  read.site - base, read.width, read.address, read.value, read.core, read.tls,
                  PageName(read.page));
    }
    LOG_ERROR(Core_ARM, "{}", Window(memory, base));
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
