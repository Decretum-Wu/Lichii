// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <span>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/devices/nvhost_as_gpu.h"
#include "core/hle/service/nvdrv/devices/nvmap.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "tests/core/system_test_context.h"

namespace {

class AddressSpaceWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

} // namespace

TEST_CASE("GPU maps stay inside their nvmap handle", "[core][nvdrv][nvhost_as_gpu]") {
    using namespace Service::Nvidia;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    AddressSpaceWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    SCOPE_EXIT {
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    auto* process = Kernel::KProcess::Create(kernel);
    REQUIRE(process);
    REQUIRE(process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    SCOPE_EXIT { process->Close(kernel); };
    auto& table = process->GetPageTable();
    Kernel::KProcessAddress heap{};
    constexpr u32 heap_size = 0x200000;
    REQUIRE(table.SetMaxHeapSize(heap_size).IsSuccess());
    REQUIRE(table.SetHeapSize(&heap, heap_size).IsSuccess());

    Module module{system};
    auto& container = module.GetContainer();
    const auto session = container.OpenSession(process);
    Devices::nvmap maps{system, container};
    Devices::nvhost_as_gpu space{system, module, container};
    constexpr DeviceFD fd = 1;
    maps.OnOpen(session, fd);
    space.OnOpen(session, fd);

    // A buffer of three small pages in big pages: the last big page is only partly the buffer's.
    constexpr u64 big_page = 0x10000;
    constexpr u64 size = big_page + 0x3000;
    Devices::nvmap::IocCreateParams create{};
    create.size = size;
    REQUIRE(maps.IocCreate(create) == NvResult::Success);
    Devices::nvmap::IocAllocParams alloc{};
    alloc.handle = create.handle;
    alloc.address = GetInteger(heap);
    alloc.align = Kernel::PageSize;
    REQUIRE(maps.IocAlloc(alloc, fd) == NvResult::Success);

    const auto ioctl = [&](u32 command, auto& params) {
        const std::span bytes{reinterpret_cast<u8*>(&params), sizeof(params)};
        return space.Ioctl1(fd, {.raw = (u32{'A'} << 8) | command}, bytes, bytes);
    };
    struct {
        u32 flags, as_fd, big_page_size, reserved;
        u64 start, end, split;
    } create_space{.big_page_size = big_page};
    REQUIRE(ioctl(0x9, create_space) == NvResult::Success);

    struct Map {
        u32 flags, kind, handle, page_size;
        s64 buffer_offset;
        u64 mapping_size;
        s64 offset;
    };
    const auto map = [&](s64 offset, u64 mapping_size) {
        Map params{.handle = create.handle, .buffer_offset = offset, .mapping_size = mapping_size};
        return ioctl(0x6, params);
    };
    CHECK(map(0, 0) == NvResult::Success);
    CHECK(map(0, size) == NvResult::Success);
    CHECK(map(big_page, 0x3000) == NvResult::Success);
    CHECK(map(big_page, big_page) == NvResult::Success);
    CHECK(map(0, 3 * big_page) == NvResult::BadValue);
    CHECK(map(2 * big_page, 0x1000) == NvResult::BadValue);
    CHECK(map(-0x1000, 0x1000) == NvResult::BadValue);
    CHECK(map(0x1000, ~u64{0}) == NvResult::BadValue);

    struct {
        u32 pages, page_size, flags, pad;
        u64 offset;
    } reserve{.pages = 4, .page_size = big_page, .flags = 2};
    REQUIRE(ioctl(0x2, reserve) == NvResult::Success);
    struct RemapEntry {
        u16 flags, kind;
        u32 handle, handle_offset_big_pages, as_offset_big_pages, big_pages;
    };
    const auto remap = [&](u32 handle_page, u32 pages) {
        RemapEntry entry{.handle = create.handle,
                         .handle_offset_big_pages = handle_page,
                         .as_offset_big_pages = static_cast<u32>(reserve.offset / big_page),
                         .big_pages = pages};
        return ioctl(0x14, entry);
    };
    CHECK(remap(0, 2) == NvResult::Success);
    CHECK(remap(1, 1) == NvResult::Success);
    CHECK(remap(0, 3) == NvResult::BadValue);
    CHECK(remap(2, 1) == NvResult::BadValue);
}
