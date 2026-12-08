// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/nvdata.h"
#include "tests/core/system_test_context.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/host1x/host1x.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"

namespace {

class HeadlessContext final : public Core::Frontend::GraphicsContext {};

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<HeadlessContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

enum class Event { Boundary, Composite };

struct Recorded {
    std::mutex mutex;
    std::vector<Event> events;
    std::thread::id boundary_thread;

    void Note(Event event) {
        std::scoped_lock lk{mutex};
        events.push_back(event);
        if (event == Event::Boundary) {
            boundary_thread = std::this_thread::get_id();
        }
    }
    std::vector<Event> Take() {
        std::scoped_lock lk{mutex};
        return std::exchange(events, {});
    }
};

class BoundaryRasterizer final : public VideoCore::RasterizerInterface {
public:
    explicit BoundaryRasterizer(Recorded& recorded_) : recorded{recorded_} {}

    void OnBackFrameBoundary() override {
        recorded.Note(Event::Boundary);
    }

    void Draw(bool, u32) override {}
    void DrawTexture() override {}
    void Clear(u32) override {}
    void DispatchCompute() override {}
    void ResetCounter(VideoCommon::QueryType) override {}
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32,
               u32) override {}
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override {}
    void DisableGraphicsUniformBuffer(size_t, u32) override {}
    void SignalFence(std::function<void()>&&) override {}
    void SyncOperation(std::function<void()>&&) override {}
    void SignalSyncPoint(u32) override {}
    void SignalReference() override {}
    void ReleaseFences(bool) override {}
    void FlushAll() override {}
    void FlushRegion(DAddr, u64, VideoCommon::CacheType) override {}
    bool MustFlushRegion(DAddr, u64, VideoCommon::CacheType) override {
        return false;
    }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        return {addr, addr + size, false};
    }
    void InvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void OnCacheInvalidation(DAddr, u64) override {}
    bool OnCPUWrite(DAddr, u64) override {
        return false;
    }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr, u64) override {}
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override {}
    void FlushAndInvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override {
        std::terminate();
    }
    void AccelerateInlineToMemory(GPUVAddr, size_t, std::span<const u8>) override {}

private:
    Recorded& recorded;
};

class BoundaryRenderer final : public VideoCore::RendererBase {
public:
    BoundaryRenderer(Core::Frontend::EmuWindow& window, Recorded& recorded_)
        : RendererBase{window, window.CreateSharedContext()}, recorded{recorded_},
          rasterizer{recorded_} {}

    void Composite(std::span<const Tegra::FramebufferConfig>) override {
        recorded.Note(Event::Composite);
    }
    std::vector<u8> GetAppletCaptureBuffer() override {
        return {};
    }
    VideoCore::RasterizerInterface* ReadRasterizer() override {
        return &rasterizer;
    }
    std::string GetDeviceVendor() const override {
        return {};
    }

private:
    Recorded& recorded;
    BoundaryRasterizer rasterizer;
};

} // Anonymous namespace

// The back's Ocarina capture gates end their frame where the GPU thread places a present in the
// stream (RasterizerInterface::OnBackFrameBoundary). A present without fences, or one whose fence
// was reached before its request, composites at once in its request, which GPURender runs lent;
// one whose fence another thread reaches is posted by the GPU thread later.
TEST_CASE("Every present notes a frame boundary on the GPU thread before it composites",
          "[video_core][present_frame_boundary]") {
    ScopedSystemTestContext environment;
    const auto previous_backend = Settings::values.renderer_backend.GetValue();
    const auto previous_async = Settings::values.use_asynchronous_gpu_emulation.GetValue();
    SCOPE_EXIT {
        Settings::values.renderer_backend.SetValue(previous_backend);
        Settings::values.use_asynchronous_gpu_emulation.SetValue(previous_async);
    };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    // The GPU thread is never started: its ticks only queue, and the test runs its requests.
    Settings::values.use_asynchronous_gpu_emulation.SetValue(true);

    Recorded recorded;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    HeadlessWindow window;
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    SCOPE_EXIT {
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    auto& gpu = system.GPU();
    gpu.BindRenderer(std::make_unique<BoundaryRenderer>(window, recorded));
    std::thread::id gpu_thread_id;
    const auto on_gpu_thread = [&](auto&& work) {
        std::jthread thread{[&] {
            VideoCommon::GpuSplit::MarkGpuThread();
            gpu_thread_id = std::this_thread::get_id();
            work();
        }};
    };

    SECTION("A present without fences") {
        unsigned composited = 0;
        gpu.RequestComposite({}, {}, [&] { ++composited; });
        on_gpu_thread([&] { gpu.TickWork(); });
        CHECK(composited == 1);
        CHECK(recorded.Take() == std::vector<Event>{Event::Boundary, Event::Composite});
        CHECK(recorded.boundary_thread == gpu_thread_id);
    }

    SECTION("A present whose fence was reached before its request") {
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        constexpr u32 id = 7;
        syncpoints.IncrementGuest(id);
        const u32 value = syncpoints.GetGuestSyncpointValue(id);
        unsigned composited = 0;
        gpu.RequestComposite({}, {Service::Nvidia::NvFence{static_cast<s32>(id), value}},
                             [&] { ++composited; });
        on_gpu_thread([&] { gpu.TickWork(); });
        CHECK(composited == 1);
        CHECK(recorded.Take() == std::vector<Event>{Event::Boundary, Event::Composite});
        CHECK(recorded.boundary_thread == gpu_thread_id);
    }

    SECTION("A present whose fence another thread reaches") {
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        constexpr u32 id = 7;
        const u32 value = syncpoints.GetGuestSyncpointValue(id) + 1;
        unsigned composited = 0;
        gpu.RequestComposite({}, {Service::Nvidia::NvFence{static_cast<s32>(id), value}},
                             [&] { ++composited; });
        on_gpu_thread([&] { gpu.TickWork(); });
        CHECK(composited == 0);
        recorded.Take();
        syncpoints.IncrementGuest(id);
        on_gpu_thread([&] { gpu.TickWork(); });
        CHECK(composited == 1);
        CHECK(recorded.Take() == std::vector<Event>{Event::Boundary, Event::Composite});
        CHECK(recorded.boundary_thread == gpu_thread_id);
    }
}
