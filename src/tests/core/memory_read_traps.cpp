// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <optional>
#include <thread>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "common/page_table.h"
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
};

} // Anonymous namespace

TEST_CASE("Software read traps survive pages going uncached and cached again",
          "[core][read_traps]") {
    ReadTrapFixture f;
    REQUIRE(f.process->GetPageTable().GetImpl().fastmem_arena != nullptr);
    // A GPU write arms the page, then a CPU write untracks it and an upload tracks it again. The
    // caches still count it armed and do not arm it at their next GPU write.
    f.Memory().RasterizerArmReadTraps(GuestPage, 0x1000);
    f.Memory().RasterizerMarkRegionCached(GuestPage, 0x1000, false);
    f.Memory().RasterizerMarkRegionCached(GuestPage, 0x1000, true);
    (void)f.Memory().Read32(GuestPage + 0x10);
    REQUIRE(f.reads == std::vector<DAddr>{DevicePage + 0x10});
    // The read took the trap.
    (void)f.Memory().Read32(GuestPage + 0x10);
    REQUIRE(f.reads.size() == 1);
}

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

TEST_CASE("A GPU submit arms the pages reads found GPU data in again", "[core][read_traps]") {
    ReadTrapFixture f;
    f.gpu_data = true;
    f.Memory().RasterizerArmReadTraps(GuestPage, 0x1000);
    (void)f.Memory().Read32(GuestPage);
    // The guest submits work that writes the page again and reads it before the back records the
    // write, which would arm the page: the read must still reach the GPU.
    f.Memory().RearmGpuReadBacks();
    (void)f.Memory().Read32(GuestPage);
    // A read that found no GPU data does not make submits arm its page.
    f.gpu_data = false;
    f.Memory().RasterizerArmReadTraps(NextGuestPage, 0x1000);
    (void)f.Memory().Read32(NextGuestPage);
    f.Memory().RearmGpuReadBacks();
    (void)f.Memory().Read32(NextGuestPage);
    REQUIRE(f.reads == std::vector<DAddr>{DevicePage, DevicePage, DevicePage + 0x1000});
}
