// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <unordered_map>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "shader_recompiler/shader_info.h"
#include "tests/common/committed_guest_memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/gpu.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2_compute_writes.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/shader_environment.h"

namespace {

constexpr GPUVAddr Table = 0x100000;
constexpr GPUVAddr Buffer = 0x102000;
constexpr GPUVAddr MappedEnd = 0x104000;
constexpr u32 Entry = 0x18;

constexpr u64 SlotKey(u32 index, u32 offset) {
    return (u64{index} << 32) | offset;
}

constexpr u64 TableKey(u32 index, u32 offset, u32 indirect) {
    return (u64{1} << 63) | (u64{indirect} << 40) | SlotKey(index, offset);
}

/// A compute program whose c1[0] points to the table at `Table`
class TableEnvironment final : public VideoCommon::GenericEnvironment {
public:
    explicit TableEnvironment(Tegra::MemoryManager& memory) {
        gpu_memory = &memory;
        stage = Shader::Stage::Compute;
    }

    u32 ReadCbufValue(u32 index, u32 offset) override {
        const auto it = values.find(SlotKey(index, offset));
        return it == values.end() ? 0 : it->second;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }

private:
    std::unordered_map<u64, u32> values{{SlotKey(1, 0), static_cast<u32>(Table)},
                                        {SlotKey(1, 4), static_cast<u32>(Table >> 32)}};
};

struct GuestMemory {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    u8* backing{};

    void Write(GPUVAddr address, u64 value) {
        std::memcpy(backing + (address - Table), &value, sizeof(value));
    }
};

} // Anonymous namespace

TEST_CASE("A pointer-table entry that held no buffer at translation is watched until it fills",
          "[video_core][pointer_table_slots]") {
    GuestMemory f;
    f.system.Initialize();
    Kernel::KProcess process{f.system.Kernel()};
    SCOPE_EXIT {
        f.system.Kernel().UnregisterKernelObject(&process);
    };
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(20, 12);
    constexpr u64 Size = MappedEnd - Table;
    f.backing = f.physical.GetPointerFromRaw<u8>(0x10000);
    Tests::CommitFixtureMemory(f.physical);
    std::memset(f.backing, 0, Size);
    for (u64 page = 0; page < Size / 0x1000; ++page) {
        table.entries.GetAndFault(4 + page)
            .Store(false, Common::PageType::Memory, 1,
                   reinterpret_cast<uintptr_t>(f.backing) - 0x4000);
    }
    process.GetMemory().SetCurrentPageTable(process);
    const auto asid = f.device_memory.RegisterProcess(&process.GetMemory());
    f.device_memory.BindInterface(&f.rasterizer);
    SCOPE_EXIT {
        f.device_memory.Unmap(0x10000, Size);
        f.device_memory.UnregisterProcess(asid);
    };
    f.device_memory.Map(0x10000, 0x4000, Size, asid);
    f.memory.BindRasterizer(&f.rasterizer);
    f.memory.Map(Table, 0x10000, Size, Tegra::PTEKind::PITCH, false);

    TableEnvironment empty{f.memory};
    REQUIRE(empty.IsCbufStorageBufferPointer(1, 0));
    REQUIRE_FALSE(empty.IsCbufIndirectStorageBufferPointer(1, 0, Entry));
    REQUIRE(empty.UnmappedStoragePointerTableKeys() == std::vector<u64>{TableKey(1, 0, Entry)});
    REQUIRE(empty.MappedStoragePointerKeys() == std::vector<u64>{SlotKey(1, 0)});
    REQUIRE(empty.NullStoragePointerSlots().empty());

    // The rebuild check: nothing to rebuild for while the entry holds no mapped address.
    REQUIRE_FALSE(VideoCommon::StoragePointerTableEntryMapped(f.memory, Table + Entry));
    f.Write(Table + Entry, 0x200000);
    REQUIRE_FALSE(VideoCommon::StoragePointerTableEntryMapped(f.memory, Table + Entry));
    REQUIRE_FALSE(VideoCommon::StoragePointerTableEntryMapped(f.memory, MappedEnd - 4));
    f.Write(Table + Entry, Buffer);
    REQUIRE(VideoCommon::StoragePointerTableEntryMapped(f.memory, Table + Entry));

    // The program translated again binds the entry.
    TableEnvironment filled{f.memory};
    REQUIRE(filled.IsCbufIndirectStorageBufferPointer(1, 0, Entry));
    REQUIRE(filled.UnmappedStoragePointerTableKeys().empty());
    REQUIRE(filled.MappedStoragePointerKeys() ==
            std::vector<u64>{SlotKey(1, 0), TableKey(1, 0, Entry)});
}

TEST_CASE("A compute write schema keeps the pointer-table entries it must find empty",
          "[video_core][pointer_table_slots]") {
    using namespace VideoCommon::Nx2ComputeWrites;
    const Shader::Info info{};
    InvalidateAll();

    const std::vector<u64> one{TableKey(4, 0xc0, Entry)};
    Publish(1, 0x1000, info, {}, one);
    Schema schema;
    REQUIRE(Lookup(1, 0x1000, schema));
    REQUIRE(schema.placeable);
    REQUIRE(schema.null_table_count == 1);
    REQUIRE(schema.null_table_slots[0].cbuf_index == 4);
    REQUIRE(schema.null_table_slots[0].cbuf_offset == 0xc0);
    REQUIRE(schema.null_table_slots[0].indirect_offset == Entry);

    const std::vector<u64> too_many(MaxNullTableSlots + 1, TableKey(4, 0xc0, Entry));
    Publish(1, 0x2000, info, {}, too_many);
    REQUIRE(Lookup(1, 0x2000, schema));
    REQUIRE_FALSE(schema.placeable);

    const std::vector<u64> high_bank{TableKey(9, 0, Entry)};
    Publish(1, 0x3000, info, {}, high_bank);
    REQUIRE(Lookup(1, 0x3000, schema));
    REQUIRE_FALSE(schema.placeable);
}
