// SPDX-License-Identifier: GPL-3.0-or-later
// Test branch only: boots guest.nro several times in one System and measures host memory.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <thread>
#include "common/host_memory.h"
#include "common/fs/fs_paths.h"
#include "common/logging.h"
#include "common/memory_detect.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/memory.h"
#include "video_core/gpu.h"
namespace {
class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    HeadlessWindow() { UpdateCurrentFramebufferLayout(1280, 720); }
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override { return std::make_unique<Core::Frontend::GraphicsContext>(); }
    bool IsShown() const override { return true; }
};
struct Report { u64 step, steps, cycles, done, cycle, reached, result, bad_zero, bad_data, first_ticks, again_ticks, heap_ticks, worst_heap_ticks, frequency; };
u64 Commit() { return Common::GetProcessMemoryUsage().system_commit >> 20; }
}
// commit_guest guest.nro launches layout step_mib steps cycles
int main(int argc, char** argv) {
    if (argc < 7) return 2;
    const std::string image = std::filesystem::absolute(argv[1]).string();
    std::filesystem::create_directories(PORTABLE_DIR);
    Common::Log::Initialize();
    Common::Log::SetColorConsoleBackendEnabled(false);
    Common::Log::Start();
    SCOPE_EXIT { Common::Log::Stop(); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);
    Settings::values.use_multi_core.SetValue(true);
    Settings::values.memory_layout_mode.SetValue(static_cast<Settings::MemoryLayout>(std::atoi(argv[3])));
    const u64 idle = Commit();
    std::atomic<u64> peak{idle};
    std::jthread sampler{[&](std::stop_token stop) { while (!stop.stop_requested()) { const u64 now = Commit(); if (now > peak) peak = now; std::this_thread::sleep_for(std::chrono::milliseconds{5}); } }};
    Core::System system;
    if (!system.Initialize()) { std::puts("RESULT initialize failed"); return 1; }
    int status = 0;
    for (int launch = 1; launch <= std::atoi(argv[2]); ++launch) {
        peak = Commit();
        HeadlessWindow window;
        std::promise<void> exited;
        auto completion = exited.get_future();
        const auto start = std::chrono::steady_clock::now();
        Service::AM::FrontendAppletParameters params{.applet_id = Service::AM::AppletId::Application, .applet_type = Service::AM::AppletType::Application};
        const auto result = system.Load(window, image, params);
        const double load_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (result != Core::SystemResultStatus::Success) { std::printf("RESULT launch %d: refused to start, status %u\n", launch, static_cast<u32>(result)); return 3; }
        const u64 loaded = Commit();
        auto* const process = system.Kernel().ApplicationProcess();
        auto& memory = process->GetMemory();
        const u32 text = memory.Read32(GetInteger(process->GetEntryPoint()) + 0x24);
        const u64 address = GetInteger(process->GetEntryPoint()) + text + 0x1000;
        const u64 config[3] = {std::strtoull(argv[4], nullptr, 10) << 20, std::strtoull(argv[5], nullptr, 10), std::strtoull(argv[6], nullptr, 10)};
        memory.WriteBlock(address, config, sizeof(config));
        system.RegisterExitCallback([&] { exited.set_value(); });
        system.GPU().Start();
        system.GetCpuManager().OnGpuReady();
        system.Run();
        const bool finished = completion.wait_for(std::chrono::seconds{120}) == std::future_status::ready;
        Report r{};
        memory.ReadBlock(address, &r, sizeof(r));
        const double ms = r.frequency ? 1e3 / double(r.frequency) : 0;
        const double pages = double(r.reached) / 4096;
        const u64 most = peak;
        system.ShutdownMainProcess();
        system.RegisterExitCallback({});
        std::printf("RESULT launch %d: %s, %llu of %llu cycles, heap reached %llu MiB, guest result %#llx, bad zero %llu, bad data %llu | commit idle %llu, loaded +%lld, peak +%lld, after +%lld MiB | load %.0f ms, SetHeapSize %.1f ms in all, worst %.1f ms, first touch %.2f us/page, again %.2f us/page\n",
                    launch, !finished ? "TIMED OUT" : r.done ? "finished" : "ended early", (unsigned long long)r.cycle, (unsigned long long)r.cycles, (unsigned long long)(r.reached >> 20), (unsigned long long)r.result,
                    (unsigned long long)r.bad_zero, (unsigned long long)r.bad_data, (unsigned long long)idle, (long long)(loaded - idle), (long long)(most - idle), (long long)(Commit() - idle), load_ms,
                    double(r.heap_ticks) * ms, double(r.worst_heap_ticks) * ms, pages ? double(r.first_ticks) * ms * 1e3 / pages : 0, pages && r.cycles > 1 ? double(r.again_ticks) * ms * 1e3 / pages / double(r.cycles - 1) : 0);
        std::fflush(stdout);
        if (!finished || !r.done || r.bad_zero || r.bad_data) status = 1;
        if (!finished) std::_Exit(4);
    }
    return status;
}
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
