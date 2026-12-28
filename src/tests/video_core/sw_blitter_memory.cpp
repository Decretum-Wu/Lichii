// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/literals.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/sw_blitter/blitter.h"
#include "video_core/gpu.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_null/null_rasterizer.h"

#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"

namespace {

struct AllocationHeader {
    void* raw;
    size_t size;
};

std::atomic<size_t> live_bytes{};
std::atomic<size_t> peak_bytes{};
std::atomic<size_t> allocation_limit{};
std::atomic<bool> limit_enabled{};

void Reserve(size_t size) {
    size_t previous = live_bytes.load(std::memory_order_relaxed);
    for (;;) {
        if (limit_enabled.load(std::memory_order_relaxed) &&
            previous + size > allocation_limit.load(std::memory_order_relaxed)) {
            throw std::bad_alloc{};
        }
        if (live_bytes.compare_exchange_weak(previous, previous + size,
                                             std::memory_order_relaxed)) {
            break;
        }
    }
    size_t peak = peak_bytes.load(std::memory_order_relaxed);
    while (previous + size > peak &&
           !peak_bytes.compare_exchange_weak(peak, previous + size, std::memory_order_relaxed)) {
    }
}

void* Allocate(size_t size, size_t alignment) {
    alignment = std::max(alignment, alignof(AllocationHeader));
    Reserve(size);
    void* raw = std::malloc(size + alignment + sizeof(AllocationHeader));
    if (raw == nullptr) {
        live_bytes.fetch_sub(size, std::memory_order_relaxed);
        throw std::bad_alloc{};
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(raw) + sizeof(AllocationHeader);
    const uintptr_t aligned = (start + alignment - 1) & ~(alignment - 1);
    auto* header = reinterpret_cast<AllocationHeader*>(aligned - sizeof(AllocationHeader));
    header->raw = raw;
    header->size = size;
    return reinterpret_cast<void*>(aligned);
}

void Deallocate(void* pointer) noexcept {
    if (pointer == nullptr) {
        return;
    }
    auto* header = reinterpret_cast<AllocationHeader*>(static_cast<u8*>(pointer) -
                                                       sizeof(AllocationHeader));
    live_bytes.fetch_sub(header->size, std::memory_order_relaxed);
    std::free(header->raw);
}

void ResetPeak() {
    peak_bytes.store(live_bytes.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

void SetLimit(size_t bytes) {
    allocation_limit.store(bytes, std::memory_order_relaxed);
    limit_enabled.store(true, std::memory_order_relaxed);
}

void ClearLimit() {
    limit_enabled.store(false, std::memory_order_relaxed);
}

using namespace Common::Literals;
using Format = Tegra::RenderTargetFormat;
using Layout = Tegra::Engines::Fermi2D::MemoryLayout;

struct BlitFixture {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    std::optional<Tegra::MemoryManager> memory;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};

    static constexpr GPUVAddr SrcBase = 0x100000;
    static constexpr GPUVAddr DstBase = 0x100000 + 0x2000000;
    static constexpr u64 MapSize = 0x4000000;

    BlitFixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(32, 12);
        u8* bytes = physical.GetPointerFromRaw<u8>(0x10000);
        std::memset(bytes, 0, MapSize);
        for (u64 page = 0; page < MapSize / 0x1000; ++page) {
            table.entries.GetAndFault(0x10 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - 0x10000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device.RegisterProcess(&process->GetMemory());
        device.BindInterface(&rasterizer);
        device.Map(0x10000, 0x10000, MapSize, asid);
        memory.emplace(system, device, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&rasterizer);
        // Each 64 KiB chunk is mapped to the neighbouring one: still contiguous inside a chunk,
        // but no single span across them, so the guest memory copy path is used.
        constexpr u64 Chunk = 0x10000;
        const u64 chunks = MapSize / Chunk;
        for (u64 chunk = 0; chunk < chunks; ++chunk) {
            const u64 mapped = chunk ^ 1;
            memory->Map(SrcBase + chunk * Chunk, 0x10000 + mapped * Chunk, Chunk,
                        Tegra::PTEKind::PITCH, false);
        }
    }

    ~BlitFixture() {
        memory.reset();
        device.Unmap(0x10000, MapSize);
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    static Tegra::Engines::Fermi2D::Surface MakeSurface(GPUVAddr address, Format format,
                                                        Layout layout, u32 width, u32 height,
                                                        u32 block_height = 0) {
        Tegra::Engines::Fermi2D::Surface surface{};
        surface.format = format;
        surface.linear = layout;
        surface.depth = 1;
        surface.width = width;
        surface.height = height;
        surface.pitch = width * 4;
        surface.block_height.Assign(block_height);
        surface.block_depth.Assign(0);
        surface.block_width.Assign(0);
        surface.addr_upper = static_cast<u32>(address >> 32);
        surface.addr_lower = static_cast<u32>(address);
        return surface;
    }

    static Tegra::Engines::Fermi2D::Config MakeConfig(u32 src_w, u32 src_h, u32 dst_w, u32 dst_h,
                                                      Tegra::Engines::Fermi2D::Filter filter =
                                                          Tegra::Engines::Fermi2D::Filter::Point) {
        Tegra::Engines::Fermi2D::Config config{};
        config.operation = Tegra::Engines::Fermi2D::Operation::SrcCopy;
        config.filter = filter;
        config.src_x0 = 0;
        config.src_y0 = 0;
        config.src_x1 = src_w;
        config.src_y1 = src_h;
        config.dst_x0 = 0;
        config.dst_y0 = 0;
        config.dst_x1 = dst_w;
        config.dst_y1 = dst_h;
        return config;
    }

    void WriteGpu(GPUVAddr address, const std::vector<u8>& bytes) {
        memory->WriteBlock(address, bytes.data(), bytes.size());
    }

    std::vector<u8> ReadGpu(GPUVAddr address, size_t size) {
        std::vector<u8> out(size);
        memory->ReadBlock(address, out.data(), size);
        return out;
    }
};

std::vector<u8> Pattern(size_t size) {
    std::vector<u8> bytes(size);
    for (size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<u8>(i * 131 + 17);
    }
    return bytes;
}

} // namespace

constexpr size_t DefaultAlignment = alignof(std::max_align_t);

void* operator new(std::size_t size) {
    return Allocate(size, DefaultAlignment);
}

void* operator new[](std::size_t size) {
    return Allocate(size, DefaultAlignment);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return Allocate(size, DefaultAlignment);
    } catch (...) {
        return nullptr;
    }
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return Allocate(size, DefaultAlignment);
    } catch (...) {
        return nullptr;
    }
}

void* operator new(std::size_t size, std::align_val_t alignment) {
    return Allocate(size, static_cast<size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment) {
    return Allocate(size, static_cast<size_t>(alignment));
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return Allocate(size, static_cast<size_t>(alignment));
    } catch (...) {
        return nullptr;
    }
}

void* operator new[](std::size_t size, std::align_val_t alignment,
                     const std::nothrow_t&) noexcept {
    try {
        return Allocate(size, static_cast<size_t>(alignment));
    } catch (...) {
        return nullptr;
    }
}

void operator delete(void* pointer) noexcept {
    Deallocate(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept {
    Deallocate(pointer);
}

void operator delete(void* pointer, std::align_val_t) noexcept {
    Deallocate(pointer);
}

void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept {
    Deallocate(pointer);
}

void operator delete[](void* pointer) noexcept {
    Deallocate(pointer);
}

void operator delete[](void* pointer, std::size_t) noexcept {
    Deallocate(pointer);
}

void operator delete[](void* pointer, std::align_val_t) noexcept {
    Deallocate(pointer);
}

void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept {
    Deallocate(pointer);
}

TEST_CASE("SoftwareBlit passthrough keeps one linear copy and its result",
          "[video_core][sw_blitter][memory]") {
    BlitFixture f;

    SECTION("Docked 2560x1440 R32 block linear") {
        constexpr u32 width = 2560;
        constexpr u32 height = 1440;
        constexpr size_t copy = size_t{width} * height * 4;
        constexpr size_t tiled = 15'728'640;
        auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase, Format::R32_FLOAT,
                                            Layout::BlockLinear, width, height, 4);
        auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase, Format::R32_FLOAT,
                                            Layout::BlockLinear, width, height, 4);
        auto config = BlitFixture::MakeConfig(width, height, width, height);
        Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};

        ResetPeak();
        const size_t before = live_bytes.load();
        REQUIRE(blit.Blit(src, dst, config));
        const size_t peak = peak_bytes.load() - before;
        const size_t retained = live_bytes.load() - before;
        // 1440p needs the 128-line padded staging span plus one linear copy, not two.
        CHECK(peak <= 32_MiB);
        CHECK(peak >= tiled + copy);
        CHECK(retained == 0);
    }

    SECTION("Handheld 960x540 R32 block linear keeps one small buffer") {
        constexpr u32 width = 960;
        constexpr u32 height = 540;
        constexpr size_t copy = size_t{width} * height * 4;
        constexpr size_t tiled = 2'457'600;
        auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase, Format::R32_FLOAT,
                                            Layout::BlockLinear, width, height, 4);
        auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase, Format::R32_FLOAT,
                                            Layout::BlockLinear, width, height, 4);
        auto config = BlitFixture::MakeConfig(width, height, width, height);
        Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};

        ResetPeak();
        const size_t before = live_bytes.load();
        REQUIRE(blit.Blit(src, dst, config));
        const size_t peak = peak_bytes.load() - before;
        const size_t retained = live_bytes.load() - before;
        CHECK(peak <= 5_MiB);
        CHECK(peak >= tiled + copy);
        // Only the linear copy is kept: the padded staging span is over 2 MiB and released.
        CHECK(retained <= 2_MiB + 64);
        CHECK(retained >= copy);
    }

    SECTION("Block linear copy matches a whole number of block rows") {
        constexpr u32 width = 960;
        constexpr u32 height = 512;
        constexpr size_t bytes = size_t{width} * height * 4;
        const auto source = Pattern(bytes);
        f.WriteGpu(BlitFixture::SrcBase, source);
        auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase, Format::R32_FLOAT,
                                            Layout::BlockLinear, width, height, 4);
        auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase, Format::R32_FLOAT,
                                            Layout::BlockLinear, width, height, 4);
        auto config = BlitFixture::MakeConfig(width, height, width, height);
        Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};
        REQUIRE(blit.Blit(src, dst, config));
        CHECK(f.ReadGpu(BlitFixture::DstBase, bytes) == source);
    }
}

TEST_CASE("SoftwareBlit refuses a copy the host has no memory for",
          "[video_core][sw_blitter][memory]") {
    BlitFixture f;

    SECTION("Staging the fragmented source fails") {
        constexpr u32 width = 960;
        constexpr u32 height = 540;
        auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase, Format::R32_FLOAT,
                                            Layout::BlockLinear, width, height, 4);
        auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase, Format::R32_FLOAT,
                                            Layout::BlockLinear, width, height, 4);
        auto config = BlitFixture::MakeConfig(width, height, width, height);
        const std::vector<u8> sentinel(0x100, 0xCD);
        f.WriteGpu(BlitFixture::DstBase, sentinel);
        Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};

        const size_t live = live_bytes.load();
        SetLimit(live + 64_KiB);
        bool ok = true;
        bool threw = false;
        try {
            ok = blit.Blit(src, dst, config);
        } catch (...) {
            threw = true;
        }
        ClearLimit();
        CHECK_FALSE(threw);
        CHECK_FALSE(ok);
        CHECK(f.ReadGpu(BlitFixture::DstBase, sentinel.size()) == sentinel);
    }

    SECTION("The linear copy fails after staging") {
        constexpr u32 width = 960;
        constexpr u32 height = 540;
        auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase, Format::R32_FLOAT,
                                            Layout::BlockLinear, width, height, 4);
        auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase, Format::R32_FLOAT,
                                            Layout::BlockLinear, width, height, 4);
        auto config = BlitFixture::MakeConfig(width, height, width, height);
        const std::vector<u8> sentinel(0x100, 0xCD);
        f.WriteGpu(BlitFixture::DstBase, sentinel);
        Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};

        const size_t live = live_bytes.load();
        // The 2,457,600-byte staging span fits; the 2,073,600-byte linear copy does not.
        SetLimit(live + 2'457'600 + 64_KiB);
        bool ok = true;
        bool threw = false;
        try {
            ok = blit.Blit(src, dst, config);
        } catch (...) {
            threw = true;
        }
        ClearLimit();
        CHECK_FALSE(threw);
        CHECK_FALSE(ok);
        CHECK(f.ReadGpu(BlitFixture::DstBase, sentinel.size()) == sentinel);
    }

    SECTION("A conversion buffer fails") {
        constexpr u32 side = 512;
        auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase, Format::A8B8G8R8_UNORM,
                                            Layout::Pitch, side, side);
        auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase, Format::A8R8G8B8_UNORM,
                                            Layout::Pitch, side, side);
        auto config = BlitFixture::MakeConfig(side, side, side, side);
        const std::vector<u8> sentinel(0x100, 0xCD);
        f.WriteGpu(BlitFixture::DstBase, sentinel);
        Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};

        const size_t live = live_bytes.load();
        // Staging, source copy and destination copy fit (3 MiB); the 4 MiB float conversion
        // buffer does not.
        SetLimit(live + 3 * 1'048'576 + 64_KiB);
        bool ok = true;
        bool threw = false;
        try {
            ok = blit.Blit(src, dst, config);
        } catch (...) {
            threw = true;
        }
        ClearLimit();
        CHECK_FALSE(threw);
        CHECK_FALSE(ok);
        CHECK(f.ReadGpu(BlitFixture::DstBase, sentinel.size()) == sentinel);
    }
}

TEST_CASE("SoftwareBlit neighbouring copies still convert and scale",
          "[video_core][sw_blitter][memory]") {
    BlitFixture f;

    SECTION("Pitch linear format conversion swaps red and blue") {
        constexpr u32 side = 64;
        constexpr size_t pixels = side * side;
        std::vector<u8> source(pixels * 4);
        for (size_t i = 0; i < pixels; ++i) {
            source[i * 4 + 0] = static_cast<u8>(i);
            source[i * 4 + 1] = static_cast<u8>(i * 3);
            source[i * 4 + 2] = static_cast<u8>(i * 7);
            source[i * 4 + 3] = static_cast<u8>(255 - i);
        }
        f.WriteGpu(BlitFixture::SrcBase, source);
        auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase, Format::A8B8G8R8_UNORM,
                                            Layout::Pitch, side, side);
        auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase, Format::A8R8G8B8_UNORM,
                                            Layout::Pitch, side, side);
        auto config = BlitFixture::MakeConfig(side, side, side, side);
        Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};
        REQUIRE(blit.Blit(src, dst, config));
        const auto out = f.ReadGpu(BlitFixture::DstBase, source.size());
        for (size_t i = 0; i < pixels; ++i) {
            CHECK(out[i * 4 + 0] == source[i * 4 + 2]);
            CHECK(out[i * 4 + 1] == source[i * 4 + 1]);
            CHECK(out[i * 4 + 2] == source[i * 4 + 0]);
            CHECK(out[i * 4 + 3] == source[i * 4 + 3]);
        }
    }

    SECTION("Point scaling repeats each pixel") {
        constexpr u32 src_side = 128;
        constexpr u32 dst_side = 64;
        std::vector<u8> source(size_t{src_side} * src_side * 4);
        for (size_t i = 0; i < src_side * src_side; ++i) {
            source[i * 4 + 0] = static_cast<u8>(i & 0xFF);
            source[i * 4 + 1] = static_cast<u8>((i >> 8) & 0xFF);
            source[i * 4 + 2] = static_cast<u8>(i * 5);
            source[i * 4 + 3] = 0x5A;
        }
        f.WriteGpu(BlitFixture::SrcBase, source);
        auto src = BlitFixture::MakeSurface(BlitFixture::SrcBase, Format::A8B8G8R8_UNORM,
                                            Layout::Pitch, src_side, src_side);
        auto dst = BlitFixture::MakeSurface(BlitFixture::DstBase, Format::A8B8G8R8_UNORM,
                                            Layout::Pitch, dst_side, dst_side);
        auto config = BlitFixture::MakeConfig(src_side, src_side, dst_side, dst_side);
        Tegra::Engines::Blitter::SoftwareBlitEngine blit{*f.memory};
        REQUIRE(blit.Blit(src, dst, config));
        const auto out = f.ReadGpu(BlitFixture::DstBase, size_t{dst_side} * dst_side * 4);
        for (u32 y = 0; y < dst_side; ++y) {
            for (u32 x = 0; x < dst_side; ++x) {
                const size_t from = (size_t{y * 2} * src_side + x * 2) * 4;
                const size_t to = (size_t{y} * dst_side + x) * 4;
                CHECK(std::equal(out.begin() + to, out.begin() + to + 4,
                                 source.begin() + from));
            }
        }
    }
}
