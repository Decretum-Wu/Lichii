// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <barrier>
#include <cstddef>
#include <memory>
#include <set>
#include <thread>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "tests/core/system_test_context.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/nvdec.h"
#include "video_core/host1x/vic.h"

namespace {

class HiddenWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

} // Anonymous namespace

TEST_CASE("nvdrv file descriptors name one device each", "[core][nvdrv][nvdrv_fd]") {
    using namespace Service::Nvidia;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT {
        Settings::values.renderer_backend.SetValue(backend);
    };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    HiddenWindow window;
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
    SCOPE_EXIT {
        process->Close(kernel);
    };

    Module module{system};
    const auto session = module.GetContainer().OpenSession(process);
    SCOPE_EXIT {
        module.GetContainer().CloseSession(session);
    };
    const auto& host1x = system.Host1x();

    SECTION("a closed one names nothing, whatever is opened later") {
        // The second is a device only Switch 2 drivers use, which is opened on a path of its own.
        for (const char* const name : {"/dev/nvhost-nvdec", "/dev/nvhost-tsg-gpu"}) {
            const DeviceFD closed = module.Open(name, session);
            REQUIRE(module.VerifyFD(closed) == NvResult::Success);
            REQUIRE(module.Close(closed) == NvResult::Success);
            const DeviceFD later = module.Open(name, session);
            CHECK(later != closed);
            // A close that comes late leaves the new device open, and a VIC that took its frames
            // from the closed decoder doesn't find the new one.
            CHECK(module.Close(closed) == NvResult::NotImplemented);
            CHECK(host1x.FindDevice(closed) == nullptr);
            CHECK(module.VerifyFD(later) == NvResult::Success);
            CHECK(module.Close(later) == NvResult::Success);
        }
    }
    SECTION("a video has its devices after many others") {
        for (int i = 0; i < 1024; ++i) {
            const DeviceFD fd = module.Open("/dev/nvmap", session);
            REQUIRE(module.Close(fd) == NvResult::Success);
        }
        const DeviceFD nvdec = module.Open("/dev/nvhost-nvdec", session);
        const DeviceFD vic = module.Open("/dev/nvhost-vic", session);
        CAPTURE(nvdec, vic);
        const auto nvdec_device = host1x.FindDevice(nvdec);
        const auto vic_device = host1x.FindDevice(vic);
        REQUIRE(nvdec_device);
        REQUIRE(vic_device);
        CHECK(std::holds_alternative<Tegra::Host1x::Nvdec>(*nvdec_device));
        CHECK(std::holds_alternative<Tegra::Host1x::Vic>(*vic_device));
        CHECK(module.Close(vic) == NvResult::Success);
        CHECK(module.Close(nvdec) == NvResult::Success);
        CHECK(host1x.FindDevice(vic) == nullptr);
        CHECK(host1x.FindDevice(nvdec) == nullptr);
    }
    SECTION("two threads that open at once get their own") {
        constexpr std::size_t Opens = 2000;
        std::array<std::vector<DeviceFD>, 2> fds;
        std::barrier start{2};
        {
            std::array<std::jthread, 2> threads;
            for (std::size_t i = 0; i < threads.size(); ++i) {
                threads[i] = std::jthread([&, i] {
                    start.arrive_and_wait();
                    for (std::size_t n = 0; n < Opens; ++n) {
                        fds[i].push_back(module.Open("/dev/nvmap", session));
                    }
                });
            }
        }
        std::set<DeviceFD> different;
        std::size_t closed = 0;
        for (const auto& list : fds) {
            different.insert(list.begin(), list.end());
            closed += std::ranges::count_if(
                list, [&](DeviceFD fd) { return module.Close(fd) == NvResult::Success; });
        }
        CHECK(different.size() == 2 * Opens);
        CHECK(closed == 2 * Opens);
    }
}
