// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <functional>
#include <optional>
#include <thread>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/nx2_async_readback.h"
#include "video_core/rasterizer_download_area.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

void SetupProcessMemory(Core::System& system, Kernel::KProcess& process, u64 vaddr, u64 size,
                        u64 dram_offset, bool enable_fastmem = false) {
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(20, 12);
    auto& memory = process.GetMemory();
    memory.SetCurrentPageTable(process);
    if (enable_fastmem) {
        table.fastmem_arena = system.DeviceMemory().buffer.VirtualBasePointer();
    }
    memory.MapMemoryRegion(table, vaddr, size, Core::DramMemoryMap::Base + dram_offset,
                           Common::MemoryPermission::ReadWrite, false);
}

} // namespace

TEST_CASE("Memory preserves armed software read traps across uncache and recache", "[core]") {
    ScopedSystemTestContext context;
    const bool prev_reactive = Settings::values.use_reactive_flushing.GetValue();
    const bool prev_force = Settings::values.force_reactive_flushing;
    const auto prev_backend = Settings::values.cpu_backend.GetValue();
    SCOPE_EXIT {
        Settings::values.use_reactive_flushing.SetValue(prev_reactive);
        Settings::values.force_reactive_flushing = prev_force;
        Settings::values.cpu_backend.SetValue(prev_backend);
    };
    Settings::values.use_reactive_flushing.SetValue(true);
    Settings::values.force_reactive_flushing = false;
    Settings::values.cpu_backend.SetValue(Settings::CpuBackend::Dynarmic);

    Core::System system;
    system.Initialize();
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };

    constexpr u64 base = 0x4000;
    constexpr u64 page_size = Core::Memory::LICHII_PAGESIZE;
    SetupProcessMemory(system, process, base, page_size * 2, 0x10000);
    auto& memory = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();

    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    memory.RasterizerArmReadTraps(base + page_size, page_size);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base, page_size));
    REQUIRE(memory.IsReadTrapArmed(base + page_size, page_size));

    // Temporarily uncaching (e.g. when a CPU write untracks the page) must not discard armed read
    // traps for GPU-modified data that has not been downloaded yet.
    memory.RasterizerMarkRegionCached(base, page_size * 2, false);
    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base, page_size));
    REQUIRE(memory.IsReadTrapArmed(base + page_size, page_size));

    // Unmapping the guest VMA itself still forgets armed read traps.
    memory.UnmapRegion(table, base, page_size * 2, false);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base + page_size, page_size));
}

TEST_CASE("Memory preserves armed hardware read traps and page protection across uncache/recache",
          "[core]") {
    ScopedSystemTestContext context;
    const bool prev_reactive = Settings::values.use_reactive_flushing.GetValue();
    const bool prev_force = Settings::values.force_reactive_flushing;
    const auto prev_backend = Settings::values.cpu_backend.GetValue();
    const bool prev_fastmem = Settings::values.cpuopt_fastmem.GetValue();
    SCOPE_EXIT {
        Settings::values.use_reactive_flushing.SetValue(prev_reactive);
        Settings::values.force_reactive_flushing = prev_force;
        Settings::values.cpu_backend.SetValue(prev_backend);
        Settings::values.cpuopt_fastmem.SetValue(prev_fastmem);
    };
    Settings::values.use_reactive_flushing.SetValue(false);
    Settings::values.force_reactive_flushing = false;
    Settings::values.cpu_backend.SetValue(Settings::CpuBackend::Dynarmic);
    Settings::values.cpuopt_fastmem.SetValue(true);

    Core::System system;
    system.Initialize();
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };

    constexpr u64 base = 0x4000;
    constexpr u64 page_size = Core::Memory::LICHII_PAGESIZE;
    SetupProcessMemory(system, process, base, page_size * 2, 0x20000, true);
    auto& memory = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    REQUIRE(table.fastmem_arena != nullptr);

    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    memory.RasterizerArmReadTraps(base + page_size, page_size);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base, page_size));
    REQUIRE(memory.IsReadTrapArmed(base + page_size, page_size));
    REQUIRE_FALSE(memory.CanBridgeCachedProtection());

    memory.RasterizerMarkRegionCached(base, page_size * 2, false);
    memory.RasterizerMarkRegionCached(base, page_size * 2, true);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base, page_size));
    REQUIRE(memory.IsReadTrapArmed(base + page_size, page_size));

#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi0{};
    MEMORY_BASIC_INFORMATION mbi1{};
    REQUIRE(VirtualQuery(table.fastmem_arena + base, &mbi0, sizeof(mbi0)) == sizeof(mbi0));
    REQUIRE(VirtualQuery(table.fastmem_arena + base + page_size, &mbi1, sizeof(mbi1)) ==
            sizeof(mbi1));
    REQUIRE((mbi0.Protect & 0xFF) == PAGE_READONLY);
    REQUIRE((mbi1.Protect & 0xFF) == PAGE_NOACCESS);
#endif

    memory.UnmapRegion(table, base, page_size * 2, false);
    REQUIRE_FALSE(memory.IsReadTrapArmed(base + page_size, page_size));
    REQUIRE(memory.CanBridgeCachedProtection());
}

namespace {

constexpr u64 GuestPage = 0x4000;
constexpr u64 NextGuestPage = 0x5000;
constexpr DAddr DevicePage = 0x10000;

/// Two cached guest pages with the software read traps (reactive flushing, a non-NCE backend) and
/// a fastmem arena.
/// Guest reads the traps send to the GPU are recorded in `reads` instead, by device address, and
/// get an area over both pages, as a texture covering them would. With `gpu_data`, they count as
/// reads that found GPU data.
struct ReadTrapFixture {
    ReadTrapFixture() {
        Settings::values.use_reactive_flushing.SetValue(true);
        Settings::values.cpu_backend.SetValue(Settings::CpuBackend::Dynarmic);
        system.Initialize();
        process.emplace(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(20, 12);
        bytes = physical.GetPointerFromRaw<u8>(0x20000);
        std::memset(bytes, 0, 0x2000);
        for (const u64 page : {GuestPage, NextGuestPage}) {
            table.entries.GetAndFault(page >> 12).Store(
                false, Common::PageType::Memory, 1,
                reinterpret_cast<uintptr_t>(bytes) - GuestPage);
        }
        Memory().SetCurrentPageTable(*process);
        // As for an application process with fastmem: uncached pages forget their read traps.
        table.fastmem_arena = system.DeviceMemory().buffer.VirtualBasePointer();
        asid = device.RegisterProcess(&Memory());
        device.Map(DevicePage, GuestPage, 0x2000, asid);
        Memory().SetGpuReadsForTest(&device, [this](DAddr address, u64) {
            reads.push_back(address);
            if (gpu_data) {
                ++VideoCore::AsyncReadback::t_reads;
            }
            if (during_read) {
                during_read();
            }
            return VideoCore::RasterizerDownloadArea{
                .start_address = DevicePage,
                .end_address = DevicePage + 0x2000,
                .preemtive = true,
            };
        });
        Memory().RasterizerMarkRegionCached(GuestPage, 0x2000, true);
    }
    ~ReadTrapFixture() {
        Memory().RasterizerMarkRegionCached(GuestPage, 0x2000, false);
        Memory().SetGpuReadsForTest(nullptr, {});
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(&*process);
        Settings::values.use_reactive_flushing.SetValue(reactive);
        Settings::values.cpu_backend.SetValue(backend);
    }

    Core::Memory::Memory& Memory() {
        return process->GetMemory();
    }

    /// Runs `body` on a thread the kernel counts as core 0, which keeps a read area.
    template <typename Func>
    void OnCore(Func&& body) {
        std::jthread core{[&] {
            system.Kernel().RegisterCoreThread(0);
            body();
        }};
    }

    bool reactive = Settings::values.use_reactive_flushing.GetValue();
    Settings::CpuBackend backend = Settings::values.cpu_backend.GetValue();
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    std::optional<Kernel::KProcess> process;
    Core::Asid asid{};
    u8* bytes{};
    std::vector<DAddr> reads;
    bool gpu_data{};
    std::function<void()> during_read;
};

} // Anonymous namespace

TEST_CASE("A GPU write to a page still armed ends the read areas over it", "[core][read_traps]") {
    ReadTrapFixture f;
    std::vector<size_t> counts;
    f.OnCore([&] {
        f.Memory().RasterizerArmReadTraps(GuestPage, 0x2000);
        (void)f.Memory().Read32(GuestPage);
        counts.push_back(f.reads.size());
        // Core 0's area covers the next page too, whose trap is still set: reads there return
        // inside the area.
        (void)f.Memory().Read32(NextGuestPage);
        counts.push_back(f.reads.size());
        // The GPU writes it again: the next read there must reach the GPU.
        f.Memory().RasterizerArmReadTraps(NextGuestPage, 0x1000);
        (void)f.Memory().Read32(NextGuestPage);
    });
    REQUIRE(counts == std::vector<size_t>{1, 1});
    REQUIRE(f.reads == std::vector<DAddr>{DevicePage, DevicePage + 0x1000});
}

TEST_CASE("A GPU submit arms the pages reads took traps on again", "[core][read_traps]") {
    ReadTrapFixture f;
    f.gpu_data = true;
    f.Memory().RasterizerArmReadTraps(GuestPage, 0x1000);
    (void)f.Memory().Read32(GuestPage);
    // The guest submits work that writes the page again and reads it before the back records the
    // write, which would arm the page: the read must still reach the GPU.
    f.Memory().RearmGpuReadBacks();
    (void)f.Memory().Read32(GuestPage);
    // The trap marks a GPU-written page even when its data had already landed.
    f.gpu_data = false;
    f.Memory().RasterizerArmReadTraps(NextGuestPage, 0x1000);
    (void)f.Memory().Read32(NextGuestPage);
    f.Memory().RearmGpuReadBacks();
    (void)f.Memory().Read32(NextGuestPage);
    REQUIRE(f.reads ==
            std::vector<DAddr>{DevicePage, DevicePage, DevicePage + 0x1000, DevicePage + 0x1000});
}

TEST_CASE("A block read that finds GPU data has submits arm its page", "[core][read_traps]") {
    ReadTrapFixture f;
    f.gpu_data = true;
    u32 value{};
    REQUIRE(f.Memory().ReadBlock(GuestPage, &value, sizeof(value)));
    f.Memory().RearmGpuReadBacks();
    (void)f.Memory().Read32(GuestPage);
    REQUIRE(f.reads == std::vector<DAddr>{DevicePage, DevicePage});
}

TEST_CASE("A submit during a read's download arms the page after it", "[core][read_traps]") {
    ReadTrapFixture f;
    f.gpu_data = true;
    f.during_read = [&f] { f.Memory().RearmGpuReadBacks(); };
    f.Memory().RasterizerArmReadTraps(GuestPage, 0x1000);
    (void)f.Memory().Read32(GuestPage);
    f.during_read = {};
    (void)f.Memory().Read32(GuestPage);
    REQUIRE(f.reads == std::vector<DAddr>{DevicePage, DevicePage});
}
