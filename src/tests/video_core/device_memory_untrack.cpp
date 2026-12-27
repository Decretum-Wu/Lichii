// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/null_rasterizer.h"
#include "video_core/buffer_cache/memory_tracker_base.h"
#include "video_core/memory_manager.h"

namespace {

using Tracker = VideoCommon::MemoryTrackerBase<Tegra::MaxwellDeviceMemoryManager>;

/// Tells a memory tracker of writes as RasterizerVulkan's buffer cache does.
class TrackingRasterizer final : public NullRasterizer {
public:
    explicit TrackingRasterizer(Tracker& tracker_) : tracker{tracker_} {}

    void InvalidateRegion(DAddr addr, u64 size, VideoCommon::CacheType) override {
        ++all_cache_visits;
        tracker.MarkRegionAsWrittenTracked(addr, size);
    }
    void OnCacheInvalidation(DAddr addr, u64 size) override {
        ++all_cache_visits;
        tracker.MarkRegionAsCpuModified(addr, size);
    }
    void UntrackBufferPages(DAddr addr, u64 size) override {
        tracker.MarkRegionAsCpuModified(addr, size);
    }

    /// Calls that reach the texture and pipeline caches too.
    int all_cache_visits{};

private:
    Tracker& tracker;
};

} // namespace

// The device addresses of a process that ended go to the next one. Pages left watched were never
// write protected for it, and the buffer cache missed its writes.
TEST_CASE("Device pages are watched again for the process they are mapped to next",
          "[memory_manager][video_core]") {
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tracker tracker{device_memory};
    TrackingRasterizer rasterizer{tracker};
    device_memory.BindInterface(&rasterizer);

    Kernel::KProcess first{system.Kernel()};
    Kernel::KProcess second{system.Kernel()};
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&first);
        system.Kernel().UnregisterKernelObject(&second);
    };

    constexpr DAddr device_addr = 0x10000;
    constexpr u64 guest_page = 8;
    constexpr u64 guest_addr = guest_page << Core::Memory::LICHII_PAGEBITS;
    constexpr u64 size = Core::Memory::LICHII_PAGESIZE;
    const auto back = [](Kernel::KProcess& process, u8* host) {
        process.GetPageTable().GetImpl().Resize(20, 12);
        process.GetPageTable()
            .GetImpl()
            .entries.GetAndFault(guest_page)
            .Store(false, Common::PageType::Memory, 1,
                   reinterpret_cast<uintptr_t>(host) - guest_addr);
        process.GetMemory().SetCurrentPageTable(process);
    };
    back(first, physical.GetPointerFromRaw<u8>(0x10000));
    back(second, physical.GetPointerFromRaw<u8>(0x30000));
    const auto watched = [](Kernel::KProcess& process) {
        return process.GetPageTable().GetImpl().entries[guest_page].Type() ==
               Common::PageType::RasterizerCachedMemory;
    };

    const Core::Asid asid_first = device_memory.RegisterProcess(&first.GetMemory());
    const Core::Asid asid_second = device_memory.RegisterProcess(&second.GetMemory());
    SCOPE_EXIT {
        device_memory.UnregisterProcess(asid_first);
        device_memory.UnregisterProcess(asid_second);
    };

    // An upload watches the page.
    device_memory.Map(device_addr, guest_addr, size, asid_first);
    tracker.UnmarkRegionAsCpuModified(device_addr, size);
    REQUIRE(watched(first));

    rasterizer.all_cache_visits = 0;
    device_memory.Unmap(device_addr, size);
    CHECK_FALSE(watched(first));
    CHECK(tracker.IsRegionCpuModified(device_addr, size));
    // The textures and pipelines are invalidated once, not again to untrack the buffer pages.
    CHECK(rasterizer.all_cache_visits == 1);

    device_memory.Map(device_addr, guest_addr, size, asid_second);
    tracker.UnmarkRegionAsCpuModified(device_addr, size);
    CHECK(watched(second));
    device_memory.Unmap(device_addr, size);
}
