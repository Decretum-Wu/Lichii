// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <variant>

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

TEST_CASE("nvdrv gives a closed device's file descriptor out again", "[core][nvdrv][nvdrv_fd]") {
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

    SECTION("while others stay open") {
        const DeviceFD first = module.Open("/dev/nvmap", session);
        const DeviceFD second = module.Open("/dev/nvhost-ctrl-gpu", session);
        const DeviceFD third = module.Open("/dev/nvmap", session);
        CHECK(first != second);
        CHECK(second != third);
        CHECK(first != third);
        REQUIRE(module.Close(second) == NvResult::Success);
        CHECK(module.VerifyFD(second) != NvResult::Success);
        // A device only Switch 2 drivers use, which is opened on a path of its own
        CHECK(module.Open("/dev/nvhost-tsg-gpu", session) == second);
        CHECK(module.VerifyFD(first) == NvResult::Success);
        CHECK(module.VerifyFD(third) == NvResult::Success);
        for (const DeviceFD fd : {first, second, third}) {
            CHECK(module.Close(fd) == NvResult::Success);
        }
    }
    SECTION("so that a video still has its devices after many others") {
        for (std::size_t i = 0; i < host1x.devices.size(); ++i) {
            const DeviceFD fd = module.Open("/dev/nvmap", session);
            REQUIRE(module.Close(fd) == NvResult::Success);
        }
        const DeviceFD nvdec = module.Open("/dev/nvhost-nvdec", session);
        const DeviceFD vic = module.Open("/dev/nvhost-vic", session);
        CAPTURE(nvdec, vic);
        REQUIRE(host1x.ValidFd(nvdec));
        REQUIRE(host1x.ValidFd(vic));
        CHECK(std::holds_alternative<Tegra::Host1x::Nvdec>(host1x.devices[nvdec]));
        CHECK(std::holds_alternative<Tegra::Host1x::Vic>(host1x.devices[vic]));
        CHECK(module.Close(vic) == NvResult::Success);
        CHECK(module.Close(nvdec) == NvResult::Success);
    }
}
