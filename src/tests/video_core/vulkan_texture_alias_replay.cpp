// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/stb.h"
#include "core/core.h"
#include "core/hle/service/nvdrv/devices/nx2_stub_device.h"
#include "shader_recompiler/program_header.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/dma_pusher.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"
#include "video_core/gpu_trace/replay.h"
#include "video_core/gpu_trace/trace_file.h"
#include "video_core/nx2.h"
#include "video_core/pte_kind.h"
#include "video_core/textures/decoders.h"
#include "video_core/textures/texture.h"

// These tests run a hand-written Switch 1 command stream through the whole GPU: the engines, the
// shader translation, the texture cache and the Vulkan renderer (lavapipe in CI). A replay sets up
// state that other tests expect untouched, so they are hidden and run in a process of their own.

#ifdef __linux__
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;

TEST_CASE("Replayed images of the same bytes stay in step", "[video_core][texture_cache]") {
    std::string exe = std::filesystem::read_symlink("/proc/self/exe").string();
    std::string filter = "[.alias_replay]";
    char* argv[] = {exe.data(), filter.data(), nullptr};
    pid_t child{};
    REQUIRE(posix_spawn(&child, exe.c_str(), nullptr, nullptr, argv, environ) == 0);
    int status{};
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    constexpr int AllSkipped = 4;
    if (WEXITSTATUS(status) == AllSkipped) {
        SKIP("No Vulkan device");
    }
    CHECK(WEXITSTATUS(status) == 0);
}
#endif

namespace {
using namespace VideoCommon::GpuTrace;
using Tegra::RenderTargetFormat;
using Tegra::Engines::Fermi2D;
using Tegra::Engines::Maxwell3D;
using Tegra::Texture::ComponentType;
using Tegra::Texture::TextureFormat;

constexpr u64 DeviceBase = 0x40000000;
constexpr u64 PhysicalBase = 0x40000000;
constexpr u64 GpuBase = 0x200000000;
constexpr u64 Size = 32ULL << 20;
constexpr u64 ProgramOffset = 0x100000;
constexpr u64 HandleOffset = 0x120000;
constexpr u64 VertexOffset = 0x121000;
constexpr u64 HeaderOffset = 0x130000;
constexpr u64 SamplerOffset = 0x131000;
/// The memory the aliased images share, a sprite target and the presented image.
constexpr u64 SharedOffset = 0x200000;
constexpr u64 SpriteOffset = 0x400000;
constexpr u64 OutputOffset = 0x600000;
/// A 2x2 multisampled target, twice as wide and high in samples.
constexpr u64 MultisampledOffset = 0x800000;
constexpr u32 Width = 640;
constexpr u32 Height = 360;
constexpr u32 BlockHeightLog2 = 4;
constexpr s32 Channel = 1;
constexpr u32 HandleBank = 2;

using Pixels = std::vector<u32>;

std::span<const u8> AsBytes(const auto& values) {
    return {reinterpret_cast<const u8*>(values.data()), values.size() * sizeof(values[0])};
}

/// Colours that change by a little from one texel to the next. The top byte keeps each word a
/// normal float.
Pixels Pattern(u32 seed) {
    Pixels pixels(Width * Height);
    for (u32 y = 0; y < Height; ++y) {
        for (u32 x = 0; x < Width; ++x) {
            const u32 wave = x * 5 % 510;
            pixels[y * Width + x] = 0x40000000u | ((seed + x / 8) << 16) |
                                    ((y * 255 / Height) << 8) | (wave < 256 ? wave : 510 - wave);
        }
    }
    return pixels;
}

Pixels Solid(u32 word) {
    return Pixels(Width * Height, word);
}

/// The four words repeated along each row: what an RGBA32 image cleared to them holds.
Pixels Words(const std::array<u32, 4>& words) {
    Pixels pixels(Width * Height);
    for (size_t i = 0; i < pixels.size(); ++i) {
        pixels[i] = words[i % 4];
    }
    return pixels;
}

std::vector<u8> Tiled(const Pixels& pixels) {
    std::vector<u8> tiled(
        Tegra::Texture::CalculateSize(true, 4, Width, Height, 1, BlockHeightLog2, 0));
    Tegra::Texture::SwizzleTexture(tiled, AsBytes(pixels), 4, Width, Height, 1, BlockHeightLog2, 0);
    return tiled;
}

namespace Asm {
constexpr u64 Always = 7ULL << 16;
constexpr u64 RZ = 0xff;
constexpr u64 Exit = 0xe30000000007000fULL;
constexpr u64 Kill = 0xe33000000007000fULL;
constexpr u64 Self = 0xe2400fffff87000fULL;

/// ALD: rd.. = a[offset..], count words.
constexpr u64 Ald(u32 rd, u32 offset, u32 count) {
    return (0xefd8ULL << 48) | (u64{count - 1} << 47) | (RZ << 39) | (u64{offset} << 20) |
           Always | (RZ << 8) | rd;
}
constexpr u64 Ast(u32 offset, u32 rs, u32 count) {
    return (0xeff0ULL << 48) | (u64{count - 1} << 47) | (RZ << 39) | (u64{offset} << 20) |
           Always | (RZ << 8) | rs;
}
constexpr u64 Mov(u32 rd, u32 value) {
    return (0x010ULL << 52) | (u64{value} << 20) | Always | (0xfULL << 12) | rd;
}
constexpr u64 Ipa(u32 rd, u32 offset) {
    return (0xe0ULL << 56) | (u64{offset / 4} << 30) | (RZ << 20) | Always | (RZ << 8) | rd;
}
/// F2I.S32.F32.TRUNC
constexpr u64 F2i(u32 rd, u32 rs) {
    return (0x5cb0ULL << 48) | (3ULL << 39) | (u64{rs} << 20) | Always | (1ULL << 12) |
           (2ULL << 10) | (2ULL << 8) | rd;
}
constexpr u64 Shl(u32 rd, u32 rs, u32 shift) {
    return (0x3848ULL << 48) | (u64{shift} << 20) | Always | (u64{rs} << 8) | rd;
}
constexpr u64 Iadd(u32 rd, u32 rs, u32 value) {
    return (0x1c0ULL << 52) | (u64{value} << 20) | Always | (u64{rs} << 8) | rd;
}
/// TLDS.LZ 2D of the texture at the handle, x in rx and y in ry: red to rd, or all four from rd.
constexpr u64 Tlds(u32 rd, u32 rx, u32 ry, u32 handle, bool all) {
    return (0xdULL << 60) | (1ULL << 59) | (1ULL << 57) | (2ULL << 53) |
           (u64{all ? 4u : 0u} << 50) | (u64{handle} << 36) | (all ? u64{rd + 2} << 28 : RZ << 28) |
           (u64{ry} << 20) | Always | (u64{rx} << 8) | rd;
}
/// SUST.D.B128 2D of rs.. at x in rc and y in rc + 1.
constexpr u64 Sust(u32 rs, u32 rc, u32 handle) {
    return (0xeb3ULL << 52) | (1ULL << 51) | (u64{handle} << 36) | (3ULL << 33) | (6ULL << 20) |
           Always | (u64{rc} << 8) | rs;
}
} // namespace Asm

/// The code with a scheduling word before every three instructions, after its header.
std::vector<u8> Program(std::initializer_list<u64> code, bool pixel, bool kills = false) {
    Shader::ProgramHeader sph;
    std::memset(&sph, 0, sizeof(sph));
    sph.common0.sph_type.Assign(pixel ? 2 : 1);
    sph.common0.version.Assign(3);
    sph.common0.shader_type.Assign(static_cast<u32>(pixel ? Maxwell3D::Regs::ShaderType::Pixel
                                                          : Maxwell3D::Regs::ShaderType::VertexB));
    if (pixel) {
        sph.common0.kills_pixels.Assign(kills ? 1 : 0);
        sph.ps.imap_systemb.position.Assign(3);
        sph.ps.omap.target = 0xf;
    } else {
        sph.vtg.imap_generic_vector[0] = 0x3;
        sph.vtg.omap_systemb.raw = 0xf0;
    }
    std::vector<u64> words;
    const auto push = [&words](u64 instruction) {
        if (words.size() % 4 == 0) {
            words.push_back(0x001f8000fc0007e0ULL);
        }
        words.push_back(instruction);
    };
    for (const u64 instruction : code) {
        push(instruction);
    }
    push(Asm::Self);
    std::vector<u8> bytes(sizeof(sph) + words.size() * sizeof(u64));
    std::memcpy(bytes.data(), &sph, sizeof(sph));
    std::memcpy(bytes.data() + sizeof(sph), words.data(), words.size() * sizeof(u64));
    return bytes;
}

/// Texture headers, by index. Shaders name them by the same handle.
enum Header : u32 {
    SpritePacked,
    Sprite,
    SharedRgba8,
    SharedPacked,
    SharedRgba32,
    HeaderCount
};
enum PixelProgram : u32 {
    ShowSprite,
    ShowShared,
    ShowSharedPacked,
    Pack,
    PackAndColour,
    PixelProgramCount
};

constexpr u64 ProgramStart(u32 index) {
    // The code starts 0x50 bytes later, at a 32-byte boundary.
    return 0x1000 * u64{index} + 0x30;
}

std::vector<u8> PixelCode(PixelProgram program) {
    using namespace Asm;
    switch (program) {
    case ShowSprite:
    case ShowShared:
        return Program({Ipa(8, 0x70), Ipa(9, 0x74), F2i(8, 8), F2i(9, 9),
                        Tlds(0, 8, 9, program == ShowSprite ? Sprite : SharedRgba8, true), Exit},
                       true);
    case ShowSharedPacked:
        return Program({Ipa(8, 0x70), Ipa(9, 0x74), F2i(8, 8), F2i(9, 9),
                        Tlds(0, 8, 9, SharedPacked, true), Exit},
                       true);
    case Pack:
        // Yo-kai Watch's shader: four packed texels stored as one RGBA32 texel, then a discard.
        return Program({Ipa(8, 0x70), Ipa(9, 0x74), F2i(8, 8), F2i(9, 9), Shl(12, 8, 2),
                        Iadd(13, 12, 1), Iadd(14, 12, 2), Iadd(15, 12, 3),
                        Tlds(0, 12, 9, SpritePacked, false), Tlds(1, 13, 9, SpritePacked, false),
                        Tlds(2, 14, 9, SpritePacked, false), Tlds(3, 15, 9, SpritePacked, false),
                        Sust(0, 8, SharedRgba32), Kill, Exit},
                       true, true);
    case PackAndColour:
        // The same store without the discard: its colour output is the draw's last word.
        return Program({Ipa(8, 0x70), Ipa(9, 0x74), F2i(8, 8), F2i(9, 9), Mov(0, 0), Mov(1, 0),
                        Mov(2, 0), Mov(3, 0), Sust(0, 8, SharedRgba32), Mov(0, 0x3f800000),
                        Mov(1, 0x3f800000), Mov(2, 0x3f800000), Mov(3, 0x3f800000), Exit},
                       true);
    default:
        return {};
    }
}

Tegra::Texture::TICEntry TextureHeader(u64 offset, TextureFormat format, ComponentType type,
                                       u32 width, bool packed) {
    Tegra::Texture::TICEntry entry;
    entry.raw = {};
    entry.format.Assign(format);
    entry.r_type.Assign(type);
    entry.g_type.Assign(type);
    entry.b_type.Assign(type);
    entry.a_type.Assign(type);
    const bool red_only = format == TextureFormat::R8;
    using Tegra::Texture::SwizzleSource;
    entry.x_source.Assign(SwizzleSource::R);
    entry.y_source.Assign(red_only ? SwizzleSource::Zero : SwizzleSource::G);
    entry.z_source.Assign(red_only ? SwizzleSource::Zero : SwizzleSource::B);
    entry.w_source.Assign(red_only ? SwizzleSource::OneFloat : SwizzleSource::A);
    const u64 address = GpuBase + offset;
    entry.address_low = static_cast<u32>(address);
    entry.address_high.Assign(static_cast<u32>(address >> 32));
    entry.header_version.Assign(Tegra::Texture::TICHeaderVersion::BlockLinear);
    entry.block_height.Assign(BlockHeightLog2);
    entry.width_minus_one.Assign(width - 1);
    entry.texture_type.Assign(Tegra::Texture::TextureType::Texture2D);
    entry.height_minus_1.Assign(Height - 1);
    entry.normalized_coords.Assign(1);
    entry.raw[0] |= u64{packed} << 31;
    return entry;
}

class Commands {
public:
    void Method(u32 subchannel, u32 method, std::span<const u32> arguments) {
        Tegra::CommandHeader header{};
        header.method.Assign(method);
        header.subchannel.Assign(subchannel);
        header.arg_count.Assign(static_cast<u32>(arguments.size()));
        header.mode.Assign(Tegra::SubmissionMode::Increasing);
        words.push_back(header.argument);
        words.insert(words.end(), arguments.begin(), arguments.end());
    }
    void Draw3D(u32 method, std::initializer_list<u32> arguments) {
        Method(0, method, {arguments.begin(), arguments.size()});
    }

    void Target(u64 offset, RenderTargetFormat format, u32 width, u32 height = Height) {
        const u64 address = GpuBase + offset;
        Draw3D(MAXWELL3D_REG_INDEX(rt),
               {static_cast<u32>(address >> 32), static_cast<u32>(address), width, height,
                static_cast<u32>(format), BlockHeightLog2 << 4, 1, 0, 0});
        Draw3D(MAXWELL3D_REG_INDEX(rt_control), {1});
        Draw3D(MAXWELL3D_REG_INDEX(surface_clip), {width << 16, height << 16});
    }

    void Clear(const std::array<u32, 4>& color) {
        Draw3D(MAXWELL3D_REG_INDEX(clear_control), {0});
        Draw3D(MAXWELL3D_REG_INDEX(clear_color), {color[0], color[1], color[2], color[3]});
        Draw3D(MAXWELL3D_REG_INDEX(clear_surface), {0x3c});
    }

    /// Clears the RGBA8 image at offset to a word.
    void ClearRgba8(u64 offset, u32 word) {
        std::array<u32, 4> color;
        for (u32 i = 0; i < 4; ++i) {
            color[i] = std::bit_cast<u32>(static_cast<f32>((word >> (i * 8)) & 0xff) / 255.0f);
        }
        Target(offset, RenderTargetFormat::A8B8G8R8_UNORM, Width);
        Clear(color);
    }

    /// Clears the shared memory as an RGBA32 image a quarter as wide: each word is one RGBA8 texel.
    void ClearRgba32(const std::array<u32, 4>& texels) {
        Target(SharedOffset, RenderTargetFormat::R32G32B32A32_FLOAT, Width / 4);
        Clear(texels);
    }

    /// Clears the top half of the shared memory's RGBA32 image, leaving the rest as it was.
    void ClearRgba32TopHalf(const std::array<u32, 4>& texels) {
        Target(SharedOffset, RenderTargetFormat::R32G32B32A32_FLOAT, Width / 4);
        Draw3D(MAXWELL3D_REG_INDEX(scissor_test), {1, (Width / 4) << 16, (Height / 2) << 16});
        Draw3D(MAXWELL3D_REG_INDEX(clear_control), {1 << 8});
        Draw3D(MAXWELL3D_REG_INDEX(clear_color), {texels[0], texels[1], texels[2], texels[3]});
        Draw3D(MAXWELL3D_REG_INDEX(clear_surface), {0x3c});
        Draw3D(MAXWELL3D_REG_INDEX(scissor_test), {0});
    }

    /// Clears the shared memory as an R8 image four times as wide, each byte to value.
    void ClearR8(u8 value) {
        Target(SharedOffset, RenderTargetFormat::R8_UNORM, Width * 4);
        const u32 red = std::bit_cast<u32>(static_cast<f32>(value) / 255.0f);
        Clear({red, red, red, red});
    }

    /// Clears a multisampled image to a word and resolves it into the shared memory as RGBA8.
    void ResolveIntoShared(u32 word) {
        std::array<u32, 4> color;
        for (u32 i = 0; i < 4; ++i) {
            color[i] = std::bit_cast<u32>(static_cast<f32>((word >> (i * 8)) & 0xff) / 255.0f);
        }
        Draw3D(MAXWELL3D_REG_INDEX(anti_alias_samples_mode),
               {static_cast<u32>(Tegra::Texture::MsaaMode::Msaa2x2)});
        Target(MultisampledOffset, RenderTargetFormat::A8B8G8R8_UNORM, Width * 2, Height * 2);
        Clear(color);
        Draw3D(MAXWELL3D_REG_INDEX(anti_alias_samples_mode), {0});
        Blit(SharedOffset, Width, Height, MultisampledOffset, Width * 2, Height * 2);
    }

    void Quad(PixelProgram program, u32 width) {
        const u32 index = static_cast<u32>(Maxwell3D::Regs::ShaderType::Pixel);
        constexpr u32 Stride = sizeof(Maxwell3D::Regs::Pipeline) / sizeof(u32);
        Draw3D(static_cast<u32>(MAXWELL3D_REG_INDEX(pipelines)) + index * Stride,
               {1 | (index << 4), static_cast<u32>(ProgramStart(1 + program))});
        const f32 half_width = static_cast<f32>(width) / 2;
        const f32 half_height = static_cast<f32>(Height) / 2;
        Draw3D(MAXWELL3D_REG_INDEX(viewport_transform),
               {std::bit_cast<u32>(half_width), std::bit_cast<u32>(half_height),
                std::bit_cast<u32>(0.5f), std::bit_cast<u32>(half_width),
                std::bit_cast<u32>(half_height), std::bit_cast<u32>(0.5f)});
        Draw3D(MAXWELL3D_REG_INDEX(viewports), {width << 16, Height << 16, std::bit_cast<u32>(0.0f),
                                                std::bit_cast<u32>(1.0f)});
        Draw3D(MAXWELL3D_REG_INDEX(vertex_buffer.first), {0, 6});
        Draw3D(MAXWELL3D_REG_INDEX(draw.begin),
               {static_cast<u32>(Maxwell3D::Regs::PrimitiveTopology::Triangles)});
        Draw3D(MAXWELL3D_REG_INDEX(draw.end), {0});
    }

    /// Yo-kai Watch's packing draw: the target bound stays the RGBA8 image it stores into.
    void PackSprite(PixelProgram program = Pack) {
        Target(SharedOffset, RenderTargetFormat::A8B8G8R8_UNORM, Width);
        Quad(program, Width / 4);
    }

    /// Samples the shared memory as RGBA8 into the presented image.
    void DrawShared() {
        Target(OutputOffset, RenderTargetFormat::A8B8G8R8_UNORM, Width);
        Quad(ShowShared, Width);
    }

    /// Samples the shared memory through a packed header, before anything else has used it.
    void DrawSharedPacked() {
        Target(OutputOffset, RenderTargetFormat::A8B8G8R8_UNORM, Width);
        Quad(ShowSharedPacked, Width);
    }

    /// Copies the shared memory as RGBA8 into the presented image with the 2D engine.
    void BlitShared() {
        Blit(OutputOffset, Width, Height, SharedOffset, Width, Height);
    }

    void Blit(u64 dst, u32 dst_width, u32 dst_height, u64 src, u32 src_width, u32 src_height) {
        const auto surface = [](u64 offset, u32 width, u32 height) {
            const u64 address = GpuBase + offset;
            return std::array<u32, 10>{static_cast<u32>(RenderTargetFormat::A8B8G8R8_UNORM),
                                       0,
                                       BlockHeightLog2 << 4,
                                       1,
                                       0,
                                       0,
                                       width,
                                       height,
                                       static_cast<u32>(address >> 32),
                                       static_cast<u32>(address)};
        };
        Method(3, FERMI2D_REG_INDEX(dst), surface(dst, dst_width, dst_height));
        Method(3, FERMI2D_REG_INDEX(src), surface(src, src_width, src_height));
        const std::array operation{static_cast<u32>(Fermi2D::Operation::SrcCopy)};
        Method(3, FERMI2D_REG_INDEX(operation), operation);
        const std::array<u32, 1> sample_mode{};
        Method(3, FERMI2D_REG_INDEX(pixels_from_memory.sample_mode), sample_mode);
        const std::array<u32, 12> region{
            0, 0, dst_width, dst_height, 0, src_width / dst_width, 0, src_height / dst_height,
            0, 0, 0,         0};
        Method(3, FERMI2D_REG_INDEX(pixels_from_memory.dst_x0), region);
    }

    std::vector<u32> words;
};

Commands Setup() {
    Commands commands;
    const std::array<u32, 1> three_d{0xb197};
    const std::array<u32, 1> two_d{0x902d};
    commands.Method(0, 0, three_d);
    commands.Method(3, 0, two_d);
    const auto address = [](u64 offset) {
        const u64 value = GpuBase + offset;
        return std::array{static_cast<u32>(value >> 32), static_cast<u32>(value)};
    };
    const auto program = address(ProgramOffset);
    commands.Draw3D(MAXWELL3D_REG_INDEX(program_region), {program[0], program[1]});
    const u32 vertex = static_cast<u32>(Maxwell3D::Regs::ShaderType::VertexB);
    commands.Draw3D(static_cast<u32>(MAXWELL3D_REG_INDEX(pipelines)) +
                        vertex * sizeof(Maxwell3D::Regs::Pipeline) / sizeof(u32),
                    {1 | (vertex << 4), static_cast<u32>(ProgramStart(0))});
    const auto headers = address(HeaderOffset);
    commands.Draw3D(MAXWELL3D_REG_INDEX(tex_header), {headers[0], headers[1], HeaderCount - 1});
    const auto samplers = address(SamplerOffset);
    commands.Draw3D(MAXWELL3D_REG_INDEX(tex_sampler), {samplers[0], samplers[1], 0});
    commands.Draw3D(MAXWELL3D_REG_INDEX(bindless_texture_const_buffer_slot), {HandleBank});
    const auto handles = address(HandleOffset);
    commands.Draw3D(MAXWELL3D_REG_INDEX(const_buffer), {0x100, handles[0], handles[1]});
    commands.Draw3D(MAXWELL3D_REG_INDEX(bind_groups[4].raw_config), {1 | (HandleBank << 4)});

    Maxwell3D::Regs::VertexAttribute attribute{};
    attribute.size.Assign(Maxwell3D::Regs::VertexAttribute::Size::Size_R32_G32);
    attribute.type.Assign(Maxwell3D::Regs::VertexAttribute::Type::Float);
    commands.Draw3D(MAXWELL3D_REG_INDEX(vertex_attrib_format), {attribute.hex});
    const auto vertices = address(VertexOffset);
    commands.Draw3D(MAXWELL3D_REG_INDEX(vertex_streams),
                    {(1u << 12) | (2 * sizeof(f32)), vertices[0], vertices[1]});
    commands.Draw3D(MAXWELL3D_REG_INDEX(vertex_stream_limits), {vertices[0], vertices[1] + 47});
    commands.Draw3D(MAXWELL3D_REG_INDEX(viewport_scale_offset_enabled), {1});
    commands.Draw3D(MAXWELL3D_REG_INDEX(depth_test_enable), {0});
    return commands;
}

class Trace {
public:
    explicit Trace(const std::filesystem::path& path) : writer{path} {
        const nlohmann::json config{
            {"program_id", "0100000000000001"}, {"switch2", false}, {"synthetic", true},
            {"memory_layout", 0},               {"width", Width},   {"height", Height},
        };
        const std::string text = config.dump();
        writer.Write(RecordType::Config, AsBytes(text));
        writer.WritePod(RecordType::AddressSpace, AddressSpaceRecord{0, 40, 1ULL << 34, 16, 12});
        writer.WritePod(RecordType::SmmuMap, SmmuMapRecord{DeviceBase, PhysicalBase, Size});
        writer.WritePod(RecordType::GmmuMap,
                        GmmuMapRecord{0, static_cast<u32>(Tegra::PTEKind::PITCH), GpuBase,
                                      DeviceBase, Size, 0, 0});
        writer.WritePod(RecordType::Channel, ChannelRecord{Channel, 0, 0x0100000000000001ULL});
        writer.Write(RecordType::SnapshotEnd, std::span<const u8>{});

        Cpu(ProgramOffset + ProgramStart(0),
            Program({Asm::Ald(0, 0x80, 2), Asm::Mov(2, 0), Asm::Mov(3, 0x3f800000),
                     Asm::Ast(0x70, 0, 4), Asm::Exit},
                    false));
        for (u32 i = 0; i < PixelProgramCount; ++i) {
            Cpu(ProgramOffset + ProgramStart(1 + i), PixelCode(static_cast<PixelProgram>(i)));
        }
        std::array<Tegra::Texture::TICEntry, HeaderCount> headers;
        headers[SpritePacked] = TextureHeader(SpriteOffset, TextureFormat::A8B8G8R8,
                                              ComponentType::UNORM, Width, true);
        headers[Sprite] = TextureHeader(SpriteOffset, TextureFormat::A8B8G8R8,
                                        ComponentType::UNORM, Width, false);
        headers[SharedRgba8] = TextureHeader(SharedOffset, TextureFormat::A8B8G8R8,
                                             ComponentType::UNORM, Width, false);
        headers[SharedRgba32] = TextureHeader(SharedOffset, TextureFormat::R32G32B32A32,
                                              ComponentType::UINT, Width / 4, false);
        headers[SharedPacked] = TextureHeader(SharedOffset, TextureFormat::A8B8G8R8,
                                              ComponentType::UNORM, Width, true);
        Cpu(HeaderOffset, AsBytes(headers));
        std::array<u32, HeaderCount> handles;
        for (u32 i = 0; i < HeaderCount; ++i) {
            handles[i] = i;
        }
        Cpu(HandleOffset, AsBytes(handles));
        std::array<Tegra::Texture::TSCEntry, 1> samplers;
        samplers[0].raw = {};
        samplers[0].mag_filter.Assign(Tegra::Texture::TextureFilter::Nearest);
        samplers[0].min_filter.Assign(Tegra::Texture::TextureFilter::Nearest);
        samplers[0].mipmap_filter.Assign(Tegra::Texture::TextureMipmapFilter::None);
        Cpu(SamplerOffset, AsBytes(samplers));
        constexpr std::array<f32, 12> Vertices{-1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1};
        Cpu(VertexOffset, AsBytes(Vertices));
        Submit(Setup());
    }

    void Cpu(u64 offset, std::span<const u8> bytes) {
        writer.WriteMemory(PhysicalBase + offset, bytes);
    }

    void Submit(const Commands& commands) {
        const u64 offset = push_offset;
        push_offset += 0x1000;
        Cpu(offset, AsBytes(commands.words));
        Tegra::CommandListHeader entry{};
        entry.addr.Assign(GpuBase + offset);
        entry.size.Assign(commands.words.size());
        const SubmitRecord header{Channel, 1, 0, 0, 0, 0};
        const std::array<std::span<const u8>, 2> parts{
            std::span<const u8>{reinterpret_cast<const u8*>(&header), sizeof(header)},
            std::span<const u8>{reinterpret_cast<const u8*>(&entry.raw), sizeof(entry.raw)}};
        writer.Write(RecordType::Submit, parts);
    }

    void Submit(const std::function<void(Commands&)>& build) {
        Commands commands;
        build(commands);
        Submit(commands);
    }

    void Present() {
        PresentLayer layer{};
        layer.address = DeviceBase + OutputOffset;
        layer.width = Width;
        layer.height = Height;
        layer.stride = Width;
        layer.pixel_format = 1; // Rgba8888
        layer.crop_right = static_cast<s32>(Width);
        layer.crop_bottom = static_cast<s32>(Height);
        layer.layer_stack_mask = 1;
        const PresentRecord header{16'666'667ULL * ++presents, 1, 0};
        const std::array<std::span<const u8>, 2> parts{
            std::span<const u8>{reinterpret_cast<const u8*>(&header), sizeof(header)},
            std::span<const u8>{reinterpret_cast<const u8*>(&layer), sizeof(layer)}};
        writer.Write(RecordType::Present, parts);
    }

    bool Finish() {
        return writer.Finish();
    }

private:
    Writer writer;
    u64 push_offset = 0;
    u64 presents = 0;
};

/// Replays the trace build writes and returns its last presented frame.
Pixels Render(const std::function<void(Trace&)>& build,
              Settings::ResolutionSetup scale = Settings::ResolutionSetup::Res1X) {
    { VideoCore::Tests::VulkanTestDevice needs_a_device; }
    ScopedSystemTestContext environment;
    auto& values = Settings::values;
    const auto backend = values.renderer_backend.GetValue();
    const auto async_gpu = values.use_asynchronous_gpu_emulation.GetValue();
    const auto async_shaders = values.use_asynchronous_shaders.GetValue();
    const auto disk_cache = values.use_disk_shader_cache.GetValue();
    const auto resolution = values.resolution_setup.GetValue();
    const auto filter = values.scaling_filter.GetValue();
    const u64 program_id = Settings::GetCurrentProgramID();
    const bool is_switch2 = Settings::CurrentProgramIsSwitch2();
    const bool ampere = Tegra::g_nx2_ampere;
    const bool nx2_driver = Service::Nvidia::Devices::g_nx2_driver;
    SCOPE_EXIT {
        values.renderer_backend.SetValue(backend);
        values.use_asynchronous_gpu_emulation.SetValue(async_gpu);
        values.use_asynchronous_shaders.SetValue(async_shaders);
        values.use_disk_shader_cache.SetValue(disk_cache);
        values.resolution_setup.SetValue(resolution);
        values.scaling_filter.SetValue(filter);
        Settings::SetCurrentProgramID(program_id);
        Settings::SetCurrentProgramIsSwitch2(is_switch2);
        Tegra::g_nx2_ampere = ampere;
        Service::Nvidia::Devices::g_nx2_driver = nx2_driver;
    };
    values.use_asynchronous_shaders.SetValue(false);
    values.use_disk_shader_cache.SetValue(false);
    values.scaling_filter.SetValue(Settings::ScalingFilter::NearestNeighbor);

    const auto path = environment.Directory() / "alias.lxtrace";
    const auto out = environment.Directory() / "frames";
    u32 last_frame = 0;
    {
        Trace trace{path};
        build(trace);
        trace.Present();
        REQUIRE(trace.Finish());
    }
    ReplayOptions options;
    options.trace = path;
    options.out = out;
    options.resolution = scale;
    std::string error;
    {
        Core::System system;
        const bool replayed = Replay(system, options, error);
        INFO(error);
        REQUIRE(replayed);
    }
    while (std::filesystem::exists(out / fmt::format("frame-{:04}.png", last_frame + 1))) {
        ++last_frame;
    }
    std::ifstream file{out / fmt::format("frame-{:04}.png", last_frame), std::ios::binary};
    const std::vector<char> png{std::istreambuf_iterator<char>{file}, {}};
    int width{};
    int height{};
    int channels{};
    u8* const data =
        stbi_load_from_memory(reinterpret_cast<const u8*>(png.data()), static_cast<int>(png.size()),
                              &width, &height, &channels, 4);
    REQUIRE(data != nullptr);
    SCOPE_EXIT {
        stbi_image_free(data);
    };
    REQUIRE(static_cast<u32>(width) == Width);
    REQUIRE(static_cast<u32>(height) == Height);
    Pixels pixels(Width * Height);
    std::memcpy(pixels.data(), data, pixels.size() * sizeof(u32));
    return pixels;
}

/// Whether two colours are the same but for the little of the next texel that presenting blends in.
/// A presented frame's alpha is not the image's.
bool SameColour(u32 lhs, u32 rhs) {
    constexpr int Tolerance = 8;
    for (u32 shift = 0; shift < 24; shift += 8) {
        const int difference =
            static_cast<int>((lhs >> shift) & 0xff) - static_cast<int>((rhs >> shift) & 0xff);
        if (std::abs(difference) > Tolerance) {
            return false;
        }
    }
    return true;
}

size_t Mismatches(const Pixels& frame, const Pixels& expected) {
    size_t count = 0;
    for (size_t i = 0; i < frame.size(); ++i) {
        if (!SameColour(frame[i], expected[i]) && count++ < 4) {
            UNSCOPED_INFO(fmt::format("({}, {}): {:06x}, expected {:06x}", i % Width, i / Width,
                                      frame[i] & 0xffffff, expected[i] & 0xffffff));
        }
    }
    return count;
}

constexpr u32 Atlas = 0x402010ffu;
constexpr std::array<u32, 4> Texels{0x40102030, 0x41506070, 0x42708090, 0x43a0b0c0};
} // Anonymous namespace

TEST_CASE("The replayed draws and copies show the image they read", "[.alias_replay]") {
    const Pixels sprite = Pattern(0x33);
    CHECK(Mismatches(Render([&](Trace& trace) {
                         trace.Cpu(SharedOffset, Tiled(sprite));
                         trace.Submit([](Commands& commands) { commands.DrawShared(); });
                     }),
                     sprite) == 0);
    CHECK(Mismatches(Render([&](Trace& trace) {
                         trace.Submit([](Commands& commands) {
                             commands.ClearRgba8(SharedOffset, Atlas);
                             commands.BlitShared();
                         });
                     }),
                     Solid(Atlas)) == 0);
}

TEST_CASE("RGBA8 shows what was rendered as RGBA32 at its address", "[.alias_replay]") {
    for (const bool blit : {false, true}) {
        CAPTURE(blit);
        const Pixels frame = Render([&](Trace& trace) {
            trace.Submit([&](Commands& commands) {
                commands.ClearRgba8(SharedOffset, Atlas);
                commands.ClearRgba32(Texels);
                blit ? commands.BlitShared() : commands.DrawShared();
            });
        });
        CHECK(Mismatches(frame, Words(Texels)) == 0);
    }
}

TEST_CASE("Yo-kai Watch's packing draw reaches the RGBA8 image it stores into",
          "[.alias_replay]") {
    const Pixels sprite = Pattern(0x55);
    const Pixels frame = Render([&](Trace& trace) {
        trace.Cpu(SpriteOffset, Tiled(sprite));
        trace.Submit([](Commands& commands) {
            commands.ClearRgba8(SharedOffset, Atlas);
            commands.PackSprite();
            commands.DrawShared();
        });
    });
    CHECK(Mismatches(frame, sprite) == 0);
}

TEST_CASE("A texture the CPU loads over an old RGBA32 target shows the load",
          "[.alias_replay]") {
    const Pixels texture = Pattern(0x77);
    for (const bool seen_before : {false, true}) {
        CAPTURE(seen_before);
        const Pixels frame = Render([&](Trace& trace) {
            trace.Submit([&](Commands& commands) {
                if (seen_before) {
                    commands.ClearRgba8(SharedOffset, Atlas);
                }
                commands.ClearRgba32(Texels);
            });
            trace.Cpu(SharedOffset, Tiled(texture));
            trace.Submit([](Commands& commands) { commands.DrawShared(); });
        });
        CHECK(Mismatches(frame, texture) == 0);
    }
}

TEST_CASE("A draw that stores into an alias and writes colour leaves its colour",
          "[.alias_replay]") {
    const Pixels frame = Render([&](Trace& trace) {
        trace.Submit([](Commands& commands) {
            commands.ClearRgba8(SharedOffset, Atlas);
            commands.PackSprite(PackAndColour);
            commands.DrawShared();
        });
    });
    Pixels expected = Solid(Atlas);
    for (size_t i = 0; i < expected.size(); ++i) {
        if (i % Width < Width / 4) {
            expected[i] = 0xffffffff;
        }
    }
    CHECK(Mismatches(frame, expected) == 0);
}

TEST_CASE("RGBA8 shows an RGBA32 render when its image was first sampled packed",
          "[.alias_replay]") {
    const Pixels frame = Render([](Trace& trace) {
        trace.Cpu(SharedOffset, Tiled(Solid(Atlas)));
        trace.Submit([](Commands& commands) {
            commands.DrawSharedPacked();
            commands.ClearRgba32(Texels);
            commands.DrawShared();
        });
    });
    CHECK(Mismatches(frame, Words(Texels)) == 0);
}

TEST_CASE("An RGBA32 image takes an R8 render through the RGBA8 image between them",
          "[.alias_replay]") {
    constexpr u8 Byte = 0x60;
    const Pixels frame = Render([](Trace& trace) {
        trace.Submit([](Commands& commands) {
            commands.ClearRgba8(SharedOffset, Atlas);
            commands.ClearR8(Byte);
            commands.ClearRgba32TopHalf(Texels);
            commands.DrawShared();
        });
    });
    // Presenting smooths the edge between the halves: compare the last quarter, which only the R8
    // render wrote.
    const auto bottom = static_cast<std::ptrdiff_t>(frame.size() / 4 * 3);
    const Pixels last_quarter{frame.begin() + bottom, frame.end()};
    CHECK(Mismatches(last_quarter, Pixels(last_quarter.size(), Byte * 0x01010101u)) == 0);
}

/// Targets are scaled once they have been drawn to in a few frames.
constexpr u32 FramesToScale = 4;

Pixels PackAtTwiceTheResolution(const Pixels& sprite, bool resolve) {
    return Render(
        [&](Trace& trace) {
            trace.Cpu(SpriteOffset, Tiled(sprite));
            for (u32 i = 0; i < FramesToScale; ++i) {
                trace.Submit([](Commands& commands) {
                    commands.ClearRgba8(SharedOffset, Atlas);
                    commands.DrawShared();
                });
                trace.Present();
            }
            for (u32 i = 0; i < FramesToScale; ++i) {
                trace.Submit([&](Commands& commands) {
                    commands.ClearRgba8(SharedOffset, Atlas);
                    if (resolve) {
                        commands.ResolveIntoShared(Atlas);
                    }
                    commands.PackSprite();
                    commands.DrawShared();
                });
                trace.Present();
            }
        },
        Settings::ResolutionSetup::Res2X);
}

TEST_CASE("Yo-kai Watch's packing draw reaches the RGBA8 image at 2x",
          "[.alias_replay]") {
    const Pixels sprite = Pattern(0x55);
    CHECK(Mismatches(PackAtTwiceTheResolution(sprite, false), sprite) == 0);
}

TEST_CASE("A resolve at 2x leaves the RGBA8 image and its RGBA32 alias unscaled",
          "[.alias_replay]") {
    {
        VideoCore::Tests::VulkanTestDevice device;
        if (device.device->GetDriverID() == VK_DRIVER_ID_MESA_LLVMPIPE) {
            SKIP("lavapipe crashes scaling a multisampled image");
        }
    }
    const Pixels sprite = Pattern(0x55);
    CHECK(Mismatches(PackAtTwiceTheResolution(sprite, true), sprite) == 0);
}

TEST_CASE("A multisampled image resolved into shared memory shows there",
          "[.alias_replay]") {
    constexpr u32 Resolved = 0x4060a020u;
    const Pixels frame = Render([](Trace& trace) {
        trace.Submit([](Commands& commands) {
            commands.ClearRgba8(SharedOffset, Atlas);
            commands.ClearRgba32(Texels);
            commands.ResolveIntoShared(Resolved);
            commands.DrawShared();
        });
    });
    CHECK(Mismatches(frame, Solid(Resolved)) == 0);
}
