// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <span>
#include <utility>

#include "common/common_types.h"
#include "shader_recompiler/shader_info.h"

namespace VideoCommon::Nx2ComputeWrites {

static constexpr size_t MaxWrittenSsbos = 64;
static constexpr size_t MaxNullPointerSlots = 8;
static constexpr size_t TableSets = 256;
static constexpr size_t TableWays = 2;

struct WrittenSsboSlot {
    u8 cbuf_index{};
    bool is_bindless_cbuf{};
    u16 cbuf_offset{};
    u32 indirect_offset{~0U};
    Shader::StorageWriteExtent write_extent{};
};

struct NullPointerSlot {
    u8 cbuf_index{};
    u16 cbuf_offset{};
};

struct Schema {
    u64 address_space{};
    u64 code_addr{};
    u64 generation{};
    bool placeable{};
    u8 count{};
    u8 null_count{};
    std::array<WrittenSsboSlot, MaxWrittenSsbos> slots{};
    std::array<NullPointerSlot, MaxNullPointerSlots> null_slots{};
};

struct Slot {
    std::atomic<u32> seq{0};
    Schema data{};
};

struct Table {
    std::atomic<u64> generation{1};
    std::array<std::array<Slot, TableWays>, TableSets> sets{};
};

[[nodiscard]] inline Table& GetTable() {
    static Table table;
    return table;
}

[[nodiscard]] inline u64 Generation() noexcept {
    return GetTable().generation.load(std::memory_order_acquire);
}

inline void InvalidateAll() noexcept {
    GetTable().generation.fetch_add(1, std::memory_order_release);
}

[[nodiscard]] inline size_t SetIndex(u64 address_space, u64 code_addr) noexcept {
    const u64 h = (code_addr ^ (address_space * 0x9E3779B97F4A7C15ULL)) * 0xBF58476D1CE4E5B9ULL;
    return static_cast<size_t>((h >> 32) & (TableSets - 1));
}

inline void StoreSchema(const Schema& schema) noexcept {
    auto& set = GetTable().sets[SetIndex(schema.address_space, schema.code_addr)];
    size_t target = 0;
    for (size_t w = 0; w < TableWays; ++w) {
        const Schema& cur = set[w].data;
        if (cur.generation != schema.generation ||
            (cur.address_space == schema.address_space && cur.code_addr == schema.code_addr)) {
            target = w;
            break;
        }
        target = (w + 1) % TableWays;
    }
    Slot& slot = set[target];
    const u32 seq = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    slot.data.address_space = schema.address_space;
    slot.data.code_addr = schema.code_addr;
    slot.data.generation = schema.generation;
    slot.data.placeable = schema.placeable;
    slot.data.count = schema.count;
    slot.data.null_count = schema.null_count;
    for (u8 i = 0; i < schema.count; ++i) {
        slot.data.slots[i] = schema.slots[i];
    }
    for (u8 i = 0; i < schema.null_count; ++i) {
        slot.data.null_slots[i] = schema.null_slots[i];
    }
    slot.seq.store(seq + 2, std::memory_order_release);
}

inline void PublishEmpty(u64 address_space, u64 code_addr) noexcept {
    Schema schema{};
    schema.address_space = address_space;
    schema.code_addr = code_addr;
    schema.generation = Generation();
    schema.placeable = true;
    StoreSchema(schema);
}

inline void Publish(u64 address_space, u64 code_addr, const Shader::Info& info,
                    std::span<const std::pair<u32, u32>> null_pointer_slots) noexcept {
    Schema schema{};
    schema.address_space = address_space;
    schema.code_addr = code_addr;
    schema.generation = Generation();
    // All SPIR-V global stores route strictly through storage_buffers_descriptors with
    // is_written = true and write_extent = {} (full bound range).
    bool ok = null_pointer_slots.size() <= MaxNullPointerSlots &&
              std::ranges::none_of(info.image_buffer_descriptors,
                                   &Shader::ImageBufferDescriptor::is_written);
    if (ok) {
        for (const auto& [cbuf_index, cbuf_offset] : null_pointer_slots) {
            if (cbuf_index >= 8 || cbuf_offset > 0xffffU) {
                ok = false;
                break;
            }
            schema.null_slots[schema.null_count++] = NullPointerSlot{
                .cbuf_index = static_cast<u8>(cbuf_index),
                .cbuf_offset = static_cast<u16>(cbuf_offset),
            };
        }
    }
    if (ok) {
        for (const auto& desc : info.storage_buffers_descriptors) {
            if (!desc.is_written) {
                continue;
            }
            if (desc.count != 1 || desc.cbuf_index >= 8 || schema.count >= MaxWrittenSsbos) {
                ok = false;
                break;
            }
            schema.slots[schema.count++] = WrittenSsboSlot{
                .cbuf_index = static_cast<u8>(desc.cbuf_index),
                .is_bindless_cbuf = desc.is_bindless_cbuf,
                .cbuf_offset = static_cast<u16>(desc.cbuf_offset),
                .indirect_offset = desc.indirect_offset,
                .write_extent = desc.write_extent,
            };
        }
    }
    schema.placeable = ok;
    StoreSchema(schema);
}

[[nodiscard]] inline bool Lookup(u64 address_space, u64 code_addr, Schema& out) noexcept {
    const u64 gen = Generation();
    const auto& set = GetTable().sets[SetIndex(address_space, code_addr)];
    for (size_t w = 0; w < TableWays; ++w) {
        const Slot& slot = set[w];
        const u32 seq0 = slot.seq.load(std::memory_order_acquire);
        if ((seq0 & 1U) != 0) {
            continue;
        }
        // Check the 32-byte header before copying variable-length slot arrays so misses and
        // zero-write shaders never copy 4.4 KiB across L2/L3.
        const u64 slot_gen = slot.data.generation;
        const u64 slot_as = slot.data.address_space;
        const u64 slot_code = slot.data.code_addr;
        if (slot_gen != gen || slot_as != address_space || slot_code != code_addr) {
            continue;
        }
        const bool placeable = slot.data.placeable;
        const u8 count = (std::min<u8>)(slot.data.count, static_cast<u8>(MaxWrittenSsbos));
        const u8 null_count =
            (std::min<u8>)(slot.data.null_count, static_cast<u8>(MaxNullPointerSlots));
        out.address_space = slot_as;
        out.code_addr = slot_code;
        out.generation = slot_gen;
        out.placeable = placeable;
        out.count = count;
        out.null_count = null_count;
        for (u8 i = 0; i < count; ++i) {
            out.slots[i] = slot.data.slots[i];
        }
        for (u8 i = 0; i < null_count; ++i) {
            out.null_slots[i] = slot.data.null_slots[i];
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.seq.load(std::memory_order_relaxed) != seq0) {
            continue;
        }
        return true;
    }
    return false;
}

} // namespace VideoCommon::Nx2ComputeWrites
