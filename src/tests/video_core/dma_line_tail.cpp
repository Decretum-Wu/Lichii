// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/page_table.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/engine_upload.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/pte_kind.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/textures/decoders.h"

namespace {
using Tegra::Engines::MaxwellDMA;

/// Guest memory at device 0x10000 (0x40000 bytes), mapped for the GPU twice: pitch at 0x100000
/// and block linear at 0x200000.
struct DmaFixture {
    static constexpr GPUVAddr Pitch = 0x100000;
    static constexpr GPUVAddr BlockLinear = 0x200000;

    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    std::optional<Tegra::MemoryManager> memory;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};
    u8* bytes{};

    DmaFixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        bytes = physical.GetPointerFromRaw<u8>(0x10000);
        std::memset(bytes, 0, 0x40000);
        for (u64 page = 0; page < 64; ++page) {
            table.entries.GetAndFault(0x10 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - 0x10000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device.RegisterProcess(&process->GetMemory());
        device.BindInterface(&rasterizer);
        device.Map(0x10000, 0x10000, 0x40000, asid);
        memory.emplace(system, device, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&rasterizer);
        memory->Map(Pitch, 0x10000, 0x10000, Tegra::PTEKind::PITCH, true);
        memory->Map(BlockLinear, 0x20000, 0x10000, Tegra::PTEKind::GENERIC_16BX2, true);
    }
    ~DmaFixture() {
        memory.reset();
        device.Unmap(0x10000, 0x40000);
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    /// Host bytes behind a GPU address of either mapping.
    u8* Bytes(GPUVAddr address) {
        return address >= BlockLinear ? bytes + 0x10000 + (address - BlockLinear)
                                      : bytes + (address - Pitch);
    }

    /// A one-line, non-remapped copy, as a 1D DMA launch with no semaphore.
    void Copy(GPUVAddr source, GPUVAddr destination, u32 length) {
        MaxwellDMA dma{*memory};
        dma.BindRasterizer(&rasterizer);
        // The registers, by method: offset_in and offset_out (upper, lower), line_length_in and
        // line_count, at bytes 0x400 to 0x41c.
        const auto set = [&](u32 byte_offset, u32 value) {
            dma.CallMethod(system, byte_offset / 4, value, true);
        };
        set(0x400, static_cast<u32>(source >> 32));
        set(0x404, static_cast<u32>(source));
        set(0x408, static_cast<u32>(destination >> 32));
        set(0x40c, static_cast<u32>(destination));
        set(0x418, length);
        set(0x41c, 1);
        // Non-pipelined, one line, no remap, semaphore or interrupt. The 1D path takes the layouts
        // from the page kinds, not from the launch.
        constexpr u32 launch =
            static_cast<u32>(MaxwellDMA::LaunchDMA::DataTransferType::NON_PIPELINED);
        dma.CallMethod(system, MaxwellDMA::LaunchDmaMethod, launch, true);
    }

    /// One side of a copy of lines: pitch linear, or in the block linear Volume.
    struct Side {
        GPUVAddr address;
        s32 pitch; ///< 0: block linear
        u32 layer;
    };

    /// A copy of Lines lines of LineBytes, at (OriginX, OriginY) of the block linear sides.
    void CopyLines(const Side& source, const Side& destination) {
        MaxwellDMA dma{*memory};
        dma.BindRasterizer(&rasterizer);
        const auto set = [&](u32 byte_offset, u32 value) {
            dma.CallMethod(system, byte_offset / 4, value, true);
        };
        const auto surface = [&](u32 byte_offset, u32 layer) {
            set(byte_offset, (BlockHeight << 4) | (BlockDepth << 8));
            set(byte_offset + 0x4, Width);
            set(byte_offset + 0x8, Height);
            set(byte_offset + 0xc, Depth);
            set(byte_offset + 0x10, layer);
            set(byte_offset + 0x14, OriginX | (OriginY << 16));
        };
        set(0x400, static_cast<u32>(source.address >> 32));
        set(0x404, static_cast<u32>(source.address));
        set(0x408, static_cast<u32>(destination.address >> 32));
        set(0x40c, static_cast<u32>(destination.address));
        set(0x410, static_cast<u32>(source.pitch));
        set(0x414, static_cast<u32>(destination.pitch));
        set(0x418, LineBytes);
        set(0x41c, Lines);
        surface(0x70c, destination.layer);
        surface(0x728, source.layer);
        // Non-pipelined, many lines, each side's layout
        const u32 launch =
            static_cast<u32>(MaxwellDMA::LaunchDMA::DataTransferType::NON_PIPELINED) |
            (source.pitch != 0 ? 1U << 7 : 0U) | (destination.pitch != 0 ? 1U << 8 : 0U) |
            (1U << 9);
        dma.CallMethod(system, MaxwellDMA::LaunchDmaMethod, launch, true);
    }

    // A volume of 5 slices of 80x20 bytes, in blocks of two GOBs by two slices
    static constexpr u32 Width = 80;
    static constexpr u32 Height = 20;
    static constexpr u32 Depth = 5;
    static constexpr u32 BlockHeight = 1;
    static constexpr u32 BlockDepth = 1;
    static constexpr u32 OriginX = 16;
    static constexpr u32 OriginY = 3;
    static constexpr u32 LineBytes = 48;
    static constexpr u32 Lines = 9;

    /// The volume at a block linear address, slice after slice of Width by Height bytes.
    std::vector<u8> ReadVolume(GPUVAddr address) {
        std::vector<u8> linear(Width * Height * Depth);
        Tegra::Texture::UnswizzleTexture(linear, {Bytes(address), VolumeBytes()}, 1, Width, Height,
                                         Depth, BlockHeight, BlockDepth);
        return linear;
    }
    void WriteVolume(GPUVAddr address, std::span<const u8> linear) {
        Tegra::Texture::SwizzleTexture({Bytes(address), VolumeBytes()}, linear, 1, Width, Height,
                                       Depth, BlockHeight, BlockDepth);
    }
    static size_t VolumeBytes() {
        return Tegra::Texture::CalculateSize(true, 1, Width, Height, Depth, BlockHeight,
                                             BlockDepth);
    }
    /// Where a line's first byte is in a volume as ReadVolume returns it.
    static size_t LineOffset(u32 layer, u32 line) {
        return (size_t{layer} * Height + OriginY + line) * Width + OriginX;
    }
};

/// Bytes that differ between neighbouring lines and slices.
std::vector<u8> Pattern(size_t size) {
    std::vector<u8> bytes(size);
    for (size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<u8>((i * 31 + i / 80 * 7 + i / 1600 * 101) % 251);
    }
    return bytes;
}
} // Anonymous namespace

TEST_CASE("A 1D DMA copy between pitch and block linear writes only its length",
          "[video_core][dma]") {
    // The 1D copy between a pitch and a block linear page moves 16 bytes at a time. A length
    // that isn't a multiple of 16 must not write the rest of the last 16 bytes.
    DmaFixture f;
    const bool to_block_linear = GENERATE(true, false);
    const u32 length = GENERATE(16U, 20U, 31U, 33U);
    CAPTURE(to_block_linear, length);
    const GPUVAddr source = to_block_linear ? DmaFixture::Pitch : DmaFixture::BlockLinear;
    const GPUVAddr destination = to_block_linear ? DmaFixture::BlockLinear : DmaFixture::Pitch;
    std::memset(f.Bytes(source), 0xab, 0x200);
    std::memset(f.Bytes(destination), 0xee, 0x200);
    f.Copy(source, destination, length);
    const auto copied = std::ranges::count(f.Bytes(destination), f.Bytes(destination) + 0x200,
                                           u8{0xab});
    CHECK(copied == length);
}

TEST_CASE("A DMA copy of lines starts in the slice its layer names",
          "[video_core][dma][dma_slices]") {
    DmaFixture f;
    using F = DmaFixture;
    const u32 layer = GENERATE(0U, 1U, 2U, 4U);
    CAPTURE(layer);
    constexpr u32 pitch = 64;
    SECTION("pitch to block linear") {
        const std::vector<u8> source = Pattern(pitch * F::Lines);
        std::ranges::copy(source, f.Bytes(F::Pitch));
        std::vector<u8> expected(F::Width * F::Height * F::Depth);
        for (u32 line = 0; line < F::Lines; ++line) {
            std::memcpy(&expected[F::LineOffset(layer, line)], &source[line * pitch], F::LineBytes);
        }
        f.CopyLines({F::Pitch, pitch, 0}, {F::BlockLinear, 0, layer});
        CHECK(f.ReadVolume(F::BlockLinear) == expected);
    }
    SECTION("block linear to pitch") {
        const std::vector<u8> volume = Pattern(F::Width * F::Height * F::Depth);
        f.WriteVolume(F::BlockLinear, volume);
        std::vector<u8> expected(pitch * F::Lines);
        for (u32 line = 0; line < F::Lines; ++line) {
            std::memcpy(&expected[line * pitch], &volume[F::LineOffset(layer, line)], F::LineBytes);
        }
        f.CopyLines({F::BlockLinear, 0, layer}, {F::Pitch, pitch, 0});
        CHECK(std::ranges::equal(std::span{f.Bytes(F::Pitch), expected.size()}, expected));
    }
    SECTION("block linear to block linear, from one slice to another") {
        constexpr GPUVAddr destination = F::BlockLinear + 0x8000;
        const u32 source_layer = F::Depth - 1 - layer;
        const std::vector<u8> volume = Pattern(F::Width * F::Height * F::Depth);
        f.WriteVolume(F::BlockLinear, volume);
        std::vector<u8> expected(volume.size());
        for (u32 line = 0; line < F::Lines; ++line) {
            std::memcpy(&expected[F::LineOffset(layer, line)],
                        &volume[F::LineOffset(source_layer, line)], F::LineBytes);
        }
        f.CopyLines({F::BlockLinear, 0, source_layer}, {destination, 0, layer});
        CHECK(f.ReadVolume(destination) == expected);
    }
    SECTION("inline upload") {
        const std::vector<u8> source = Pattern(F::LineBytes * F::Lines);
        std::vector<u8> expected(F::Width * F::Height * F::Depth);
        for (u32 line = 0; line < F::Lines; ++line) {
            std::memcpy(&expected[F::LineOffset(layer, line)], &source[line * F::LineBytes],
                        F::LineBytes);
        }
        Tegra::Engines::Upload::Registers regs{};
        regs.line_length_in = F::LineBytes;
        regs.line_count = F::Lines;
        regs.dest.address_low = static_cast<u32>(F::BlockLinear);
        regs.dest.block_height.Assign(F::BlockHeight);
        regs.dest.block_depth.Assign(F::BlockDepth);
        regs.dest.width = F::Width;
        regs.dest.height = F::Height;
        regs.dest.depth = F::Depth;
        regs.dest.layer = layer;
        regs.dest.x = F::OriginX;
        regs.dest.y = F::OriginY;
        Tegra::Engines::Upload::State upload{*f.memory, regs};
        upload.BindRasterizer(&f.rasterizer);
        upload.ProcessExec(false);
        std::vector<u32> words(source.size() / sizeof(u32));
        std::memcpy(words.data(), source.data(), source.size());
        upload.ProcessData(words.data(), words.size());
        CHECK(f.ReadVolume(F::BlockLinear) == expected);
    }
}

TEST_CASE("A DMA copy with a negative pitch takes its lines downwards",
          "[video_core][dma][dma_pitch]") {
    // The offset is the first line's, the highest in memory.
    DmaFixture f;
    using F = DmaFixture;
    constexpr s32 pitch = 64;
    constexpr u32 size = pitch * F::Lines;
    constexpr GPUVAddr lowest = F::Pitch + 0x1000;
    constexpr GPUVAddr first = lowest + size - pitch;
    SECTION("pitch to block linear") {
        const std::vector<u8> source = Pattern(size);
        std::ranges::copy(source, f.Bytes(lowest));
        std::vector<u8> expected(F::Width * F::Height * F::Depth);
        for (u32 line = 0; line < F::Lines; ++line) {
            std::memcpy(&expected[F::LineOffset(0, line)], &source[size - pitch * (line + 1)],
                        F::LineBytes);
        }
        f.CopyLines({first, -pitch, 0}, {F::BlockLinear, 0, 0});
        CHECK(f.ReadVolume(F::BlockLinear) == expected);
    }
    SECTION("block linear to pitch") {
        const std::vector<u8> volume = Pattern(F::Width * F::Height * F::Depth);
        f.WriteVolume(F::BlockLinear, volume);
        // What is around the lines and between them stays.
        std::memset(f.Bytes(F::Pitch), 0xee, 0x2000);
        std::vector<u8> expected(0x2000, 0xee);
        for (u32 line = 0; line < F::Lines; ++line) {
            std::memcpy(&expected[0x1000 + size - pitch * (line + 1)],
                        &volume[F::LineOffset(0, line)], F::LineBytes);
        }
        f.CopyLines({F::BlockLinear, 0, 0}, {first, -pitch, 0});
        CHECK(std::ranges::equal(std::span{f.Bytes(F::Pitch), expected.size()}, expected));
    }
    SECTION("the range a launch says it writes") {
        std::vector<u32> registers(MaxwellDMA::RegisterCount);
        const auto set = [&](u32 byte_offset, u32 value) { registers[byte_offset / 4] = value; };
        set(0x40c, static_cast<u32>(first));
        set(0x414, static_cast<u32>(-pitch));
        set(0x418, F::LineBytes);
        set(0x41c, F::Lines);
        set(0x300, (1U << 8) | (1U << 9));
        const auto writes =
            MaxwellDMA::WritesOfLaunch(std::span<const u32, MaxwellDMA::RegisterCount>{registers});
        CHECK(writes.destination.address == lowest);
        CHECK(writes.destination.size == size);
    }
}
