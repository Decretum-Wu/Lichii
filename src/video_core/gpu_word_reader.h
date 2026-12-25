// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstring>
#include <optional>

#include "common/common_types.h"
#include "video_core/gpu_split.h"
#include "video_core/memory_manager.h"

namespace VideoCommon {

/// Reads words of GPU memory that every dispatch reads again, as MemoryManager::Read does. It
/// keeps the host pointers of the pages it read, which are good while no mapping changes.
class GpuWordReader {
public:
    /// Starts a run of reads, all on one thread.
    void Begin(const Tegra::MemoryManager& gpu_memory) {
        const u64 current = gpu_memory.HostPointerSerial();
        if (memory != &gpu_memory || memory_id != gpu_memory.GetID() || serial != current) {
            pages.fill({});
            memory = &gpu_memory;
            memory_id = gpu_memory.GetID();
            serial = current;
        }
        // MemoryManager::Read waits for a payload write that GPURender has yet to run.
        direct = !GpuSplit::Get().HasPendingPayload();
    }

    [[nodiscard]] bool IsMapped(GPUVAddr address) {
        return HostPage(address) != nullptr || memory->IsFullyMappedRange(address, 1);
    }

    /// Nothing when part of the word is unmapped.
    [[nodiscard]] std::optional<u64> Read(GPUVAddr address) {
        const u64 offset = address & (PageSize - 1);
        if (direct && offset <= PageSize - sizeof(u64)) {
            if (const u8* const host = HostPage(address)) {
                u64 value;
                std::memcpy(&value, host + offset, sizeof(value));
                return value;
            }
        }
        if (!memory->IsFullyMappedRange(address, sizeof(u64))) {
            return std::nullopt;
        }
        return memory->Read<u64>(address);
    }

private:
    static constexpr u64 PageSize = 0x1000;
    static constexpr u32 PageCountBits = 7;

    struct Page {
        u64 number{~u64{}};
        const u8* host{};
    };

    const u8* HostPage(GPUVAddr address) {
        const u64 number = address / PageSize;
        Page& page = pages[(number * 0x9e3779b97f4a7c15ULL) >> (64 - PageCountBits)];
        if (page.number == number) {
            return page.host;
        }
        const GPUVAddr begin = number * PageSize;
        const u8* const host =
            memory->IsFullyMappedRange(begin, PageSize) ? memory->GetPointer(begin) : nullptr;
        if (host != nullptr) {
            page = {number, host};
        }
        return host;
    }

    const Tegra::MemoryManager* memory{};
    size_t memory_id{};
    u64 serial{};
    bool direct{};
    std::array<Page, 1U << PageCountBits> pages{};
};

} // namespace VideoCommon
