// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/macro.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace {

using Tegra::Engines::Maxwell3D;

class NoDma final : public Tegra::Engines::AccelerateDMAInterface {
public:
    bool BufferCopy(GPUVAddr, GPUVAddr, u64) override { return true; }
    bool BufferClear(GPUVAddr, u64, u32) override { return true; }
    bool ImageToBuffer(const Tegra::DMA::ImageCopy&, const Tegra::DMA::ImageOperand&,
                       const Tegra::DMA::BufferOperand&) override { return true; }
    bool BufferToImage(const Tegra::DMA::ImageCopy&, const Tegra::DMA::BufferOperand&,
                       const Tegra::DMA::ImageOperand&) override { return true; }
};

/// Records the vertex count of each draw.
class CountRasterizer final : public VideoCore::RasterizerInterface {
public:
    Maxwell3D* maxwell3d = nullptr;
    std::vector<u32> vertex_counts;

    void Draw(bool, u32) override {
        vertex_counts.push_back(maxwell3d->draw_manager.draw_state.vertex_buffer.count);
    }
    void DrawTexture() override {}
    void Clear(u32) override {}
    void DispatchCompute() override {}
    void ResetCounter(VideoCommon::QueryType) override {}
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32,
               u32) override {}
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override {}
    void DisableGraphicsUniformBuffer(size_t, u32) override {}
    void SignalFence(std::function<void()>&& func) override { func(); }
    void SyncOperation(std::function<void()>&& func) override { func(); }
    void SignalSyncPoint(u32) override {}
    void SignalReference() override {}
    void ReleaseFences(bool) override {}
    void FlushAll() override {}
    void FlushRegion(DAddr, u64, VideoCommon::CacheType) override {}
    bool MustFlushRegion(DAddr, u64, VideoCommon::CacheType) override { return false; }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        return {addr, addr + size, false};
    }
    void InvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void OnCacheInvalidation(PAddr, u64) override {}
    bool OnCPUWrite(PAddr, u64) override { return false; }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr, u64) override {}
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override {}
    void FlushAndInvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override { return dma; }
    void AccelerateInlineToMemory(GPUVAddr, size_t, std::span<const u8>) override {}

private:
    NoDma dma;
};

struct ByteCountFixture {
    ByteCountFixture() : memory{system, device_memory, 32, 1ULL << 31}, maxwell3d{memory} {
        rasterizer.maxwell3d = &maxwell3d;
        maxwell3d.BindRasterizer(&rasterizer);
    }

    void Run(u32 stride, u32 byte_count) {
        const std::array<u32, 3> parameters{0x4, stride, byte_count};
        Tegra::HLE_DrawIndirectByteCount{}.Execute(system, maxwell3d, parameters, 0);
    }

    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory;
    CountRasterizer rasterizer;
    Maxwell3D maxwell3d;
};

} // namespace

TEST_CASE("HLE DrawIndirectByteCount draws byte count over stride vertices", "[macro]") {
    ByteCountFixture f;
    f.Run(12, 36);
    REQUIRE(f.rasterizer.vertex_counts.size() == 1);
    CHECK(f.rasterizer.vertex_counts[0] == 3);
}

TEST_CASE("HLE DrawIndirectByteCount skips the draw on a zero stride", "[macro]") {
    ByteCountFixture f;
    f.Run(0, 36);
    CHECK(f.rasterizer.vertex_counts.empty());
}
