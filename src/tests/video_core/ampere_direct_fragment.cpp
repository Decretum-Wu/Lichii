// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <span>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ampere/direct_fragment.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/profile.h"
#include "video_core/shader_jobs.h"
#include "video_core/shader_stage_translation.h"

namespace {

using Shader::Ampere::AnalyzeFragment;
using Shader::Ampere::Instruction;
constexpr Instruction Exit{{0x794d, 0, 0x03800000, 0}};
constexpr Instruction InputX{{0x00047326, 0xff, 0xe0020, 0}};
constexpr Instruction InputY{{0x00057326, 0xff, 0xe0021, 0}};
constexpr Instruction One{{0x00007802, 0x3f800000, 0xf00, 0}};
constexpr Instruction Sample{{0x04007b60, 0x30801105, 0x001e0f02, 0}};

class FragmentEnvironment : public Shader::Environment {
public:
    FragmentEnvironment(std::span<const Instruction> native, bool direct, u32 target) {
        stage = Shader::Stage::Fragment;
        is_proprietary_driver = true;
        sph.ps.omap.target = target;
        sph.ps.imap_generic_vector[0].raw = 0xa;
        if (direct) {
            direct_fragment = native;
        } else {
            const auto lowered = Shader::Ampere::LowerToMaxwell(native);
            REQUIRE(lowered);
            code.resize(sizeof(sph) / sizeof(u64));
            for (u64 instruction : lowered.instructions) {
                if (code.size() % 4 == 0) {
                    code.push_back(0);
                }
                code.push_back(instruction);
            }
        }
    }

    u64 ReadInstruction(u32 address) override {
        ++reads;
        return code.at(address / sizeof(u64));
    }
    u32 ReadCbufValue(u32 bank, u32 offset) override {
        return (bank << 16) | offset;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    u32 TextureBoundBuffer() const override {
        return 2;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    bool HasNativeInstructions() const override {
        return true;
    }
    bool IsNativeProgram() const override {
        return true;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

    u32 reads{};
    std::vector<u64> code;
};

std::vector<u32> Compile(std::span<const Instruction> native, bool direct, u32 target = 1) {
    FragmentEnvironment env{native, direct, target};
    VideoCommon::ShaderPools pools;
    Shader::HostTranslateInfo host{};
    host.support_float16 = true;
    host.support_int64 = true;
    host.support_float64 = true;
    auto program =
        VideoCommon::TranslateGraphicsStage(pools, env, sizeof(Shader::ProgramHeader), false, host);
    CHECK((env.reads == 0) == direct);
    Shader::Optimization::VerificationPass(program);
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010400;
    profile.unified_descriptor_binding = true;
    profile.min_ssbo_alignment = host.min_ssbo_alignment;
    Shader::RuntimeInfo runtime{};
    runtime.previous_stage_stores.Set(Shader::IR::Attribute::Generic0X, true);
    runtime.previous_stage_stores.Set(Shader::IR::Attribute::Generic0Y, true);
    Shader::Backend::Bindings bindings;
    return Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

void Compare(std::span<const Instruction> native, u32 target = 1) {
    REQUIRE(AnalyzeFragment(native));
    const auto reference = Compile(native, false, target);
    const auto direct = Compile(native, true, target);
    REQUIRE_FALSE(direct.empty());
    CHECK((direct == reference));
}

TEST_CASE("Direct Ampere fragments match Maxwell SPIR-V without reading its instruction stream",
          "[ampere_direct]") {
    Compare(std::array{One, Exit});
    Compare(std::array{InputX, Instruction{{0x00007202, 4, 0xf00, 0}}, Exit});
    Compare(std::array{InputX, InputY, Instruction{{0x04007220, 5, 0x412000, 0}}, Exit});
    Compare(std::array{InputX, InputY, Instruction{{0x04007220, 5, 0x40c000, 0}}, Exit});
    Compare(std::array{InputX, InputY, Instruction{{0x04007221, 5, 0x10000, 0}}, Exit});
    Compare(std::array{InputX, InputY, Instruction{{0x04007223, 5, 4, 0}}, Exit});
    for (u32 op : {2U, 3U, 4U, 5U, 8U}) {
        Compare(std::array{InputX, Instruction{{0x00007308, 4, op << 10, 0}}, Exit});
    }
    for (u32 pred : {7U, 15U}) {
        Compare(std::array{InputX, InputY, Instruction{{0x04007209, 5, pred << 23, 0}}, Exit});
    }
    Compare(std::array{Instruction{{0x7805, 0, 0x1ff00, 0}}, Exit}, 3);
    Compare(std::array{Instruction{{0x00007a02, 0x00800100, 0xf00, 0}}, Exit});
    Compare(std::array{InputX, InputY, Sample, Exit}, 15);
    Compare(std::array{InputX, InputY, Sample, Instruction{{0x791a, 0x8000, 0, 0}}, Exit}, 15);
}

TEST_CASE("Direct fragment FMUL keeps the immediate and saturation on shader workers",
          "[ampere_direct]") {
    constexpr std::array code{InputX, Instruction{{0x04007820, 0x3f000000, 0x412000, 0}}, Exit};
    REQUIRE(AnalyzeFragment(code));
    FragmentEnvironment env{code, true, 1};
    VideoCommon::ShaderJobScheduler jobs{{.cpu_threads = 2, .driver_threads = 1, .name = "Direct"}};
    VideoCommon::ShaderPools pools;
    std::array<VideoCommon::StageTranslation, 1> stages{{
        {.env = &env, .pools = &pools, .cfg_offset = sizeof(Shader::ProgramHeader)},
    }};
    VideoCommon::TranslateStages(jobs, stages, {});
    auto program = stages.front().Take();
    REQUIRE(env.reads == 0);
    Shader::Optimization::VerificationPass(program);
    bool saturated = false;
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() == Shader::IR::Opcode::FPSaturate32) {
                const auto* product = inst.Arg(0).InstRecursive();
                REQUIRE(product->GetOpcode() == Shader::IR::Opcode::FPMul32);
                CHECK(product->Arg(1).F32() == 0.5f);
                saturated = true;
            }
        }
    }
    CHECK(saturated);
}

TEST_CASE("Direct fragment selection rejects the whole program on unsupported control and modes",
          "[ampere_direct]") {
    CHECK_FALSE(AnalyzeFragment({}));
    CHECK_FALSE(AnalyzeFragment(std::array{One}));
    CHECK_FALSE(AnalyzeFragment(std::array{One, Exit, One, Exit}));
    for (const auto& unsupported : {
             Instruction{{0x00007947, 0, 0, 0}},
             Instruction{{0x00000802, 0, 0xf00, 0}},
             Instruction{{0x00007802, 0, 0x100, 0}},
             Instruction{{0x00007a02, 0x06000000, 0xf00, 0}},
             Instruction{{0x00047326, 0xff, 0xe0000, 0}},
             Instruction{{0x04007820, 0, 0x414000, 0}},
             Instruction{{0x04007209, 0, 0x03820000, 0}},
             Instruction{{0x00007308, 4, 6U << 10, 0}},
             Instruction{{0x00fe7805, 0, 0x1ff00, 0}},
             Instruction{{0x0000791a, 0, 0, 0}},
             Instruction{{0x04007b60, 0x30801105, 0x001e0ffe, 0}},
             Instruction{{0x04007b60, 0x30801105, 0x001e4f02, 0}},
             Instruction{{0x00177304, 0x10000017, 0x00101000, 0}},
         }) {
        CHECK_FALSE(AnalyzeFragment(std::array{One, unsupported, Exit}));
    }
    CHECK_FALSE(AnalyzeFragment(std::array{One, Instruction{{0x794d, 0, 0, 0}}}));
}

TEST_CASE("Direct fragment widens the low F16 without Maxwell scratch registers",
          "[ampere_direct]") {
    constexpr std::array code{Instruction{{0x00177802, 0x40003c00, 0xf00, 0}},
                              Instruction{{0x00177304, 0x17, 0x00101000, 0}},
                              Instruction{{0x00007202, 0x17, 0xf00, 0}}, Exit};
    REQUIRE(AnalyzeFragment(code));
    CHECK_FALSE(Compile(code, true).empty());
    FragmentEnvironment env{code, true, 1};
    VideoCommon::ShaderPools pools;
    const auto program = Shader::Ampere::TranslateFragment(pools.inst, pools.block, env, {});
    using Shader::IR::Opcode;
    bool found = false;
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() == Opcode::SetFragColor) {
                const auto* extract = inst.Arg(2).TryInstRecursive();
                REQUIRE(extract);
                REQUIRE(extract->GetOpcode() == Opcode::CompositeExtractF32x2);
                CHECK(extract->Arg(1).U32() == 0);
                const auto* unpack = extract->Arg(0).TryInstRecursive();
                REQUIRE(unpack);
                REQUIRE(unpack->GetOpcode() == Opcode::UnpackHalf2x16);
                CHECK(unpack->Arg(0).U32() == 0x40003c00);
                found = true;
            }
        }
    }
    CHECK(found);
}

} // Anonymous namespace
