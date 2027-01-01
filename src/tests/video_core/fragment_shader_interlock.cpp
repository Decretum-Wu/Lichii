// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/impl.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"

namespace {

using namespace Shader;

class TestEnvironment final : public Environment {
public:
    explicit TestEnvironment(Stage stage_ = Stage::Fragment) { stage = stage_; }

    u64 ReadInstruction(u32 address) override {
        if (address == 0x10) {
            return 0xF0C8000000F70000ULL; // S2R R0, SR_ORDERING_TICKET
        }
        if (address == 0x18) {
            return 0xE30000000007000FULL; // EXIT
        }
        return 0x50B0000000070F00ULL; // NOP
    }
    u32 ReadCbufValue(u32, u32) override { return 0; }
    TextureType ReadTextureType(u32) override { return TextureType::Color2D; }
    TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 1; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return 0; }
    u32 SharedMemorySize() const override { return 0; }
    std::array<u32, 3> WorkgroupSize() const override { return {32, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    bool HasNativeInstructions() const override { return false; }
    std::optional<ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

struct Program {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    Profile profile{};

    Program() {
        program.stage = Stage::Fragment;
        program.blocks = {&block};
        program.post_order_blocks = {&block};
        program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                               {{}, IR::AbstractSyntaxNode::Type::Return}};
        profile.supported_spirv = 0x00010300;
        profile.min_ssbo_alignment = 16;
    }
};

struct Translation {
    TestEnvironment env;
    ObjectPool<IR::Inst> inst_pool{256};
    ObjectPool<IR::Block> block_pool{32};
    ObjectPool<Maxwell::Flow::Block> flow_pool{32};
    Maxwell::Flow::CFG cfg;
    IR::Program program;

    explicit Translation(Stage stage)
        : env{stage}, cfg{env, flow_pool, 0x10},
          program{Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, {})} {}
};

std::vector<std::vector<u32>> Instructions(const std::vector<u32>& code, u32 opcode) {
    std::vector<std::vector<u32>> result;
    for (size_t i = 5; i < code.size();) {
        const u32 count{code[i] >> 16};
        REQUIRE(count > 0);
        REQUIRE(i + count <= code.size());
        if ((code[i] & 0xffff) == opcode) {
            result.emplace_back(code.begin() + i + 1, code.begin() + i + count);
        }
        i += count;
    }
    return result;
}

bool HasExtension(const std::vector<u32>& code, std::string_view name) {
    std::vector<u32> expected((name.size() + 3) / 4);
    for (size_t i = 0; i < name.size(); ++i) {
        expected[i / 4] |= static_cast<u32>(static_cast<u8>(name[i])) << ((i % 4) * 8);
    }
    const auto extensions{
        Instructions(code, static_cast<u32>(spv::Op::OpExtension))};
    return std::ranges::any_of(extensions, [&](const auto& operands) {
        return operands.size() >= expected.size() &&
               std::equal(expected.begin(), expected.end(), operands.begin());
    });
}

size_t OffsetOf(const std::vector<u32>& code, spv::Op opcode, size_t start = 5) {
    for (size_t i = start; i < code.size();) {
        const u32 count{code[i] >> 16};
        REQUIRE(count > 0);
        if (static_cast<spv::Op>(code[i] & 0xffff) == opcode) {
            return i;
        }
        i += count;
    }
    return code.size();
}

void AddResources(Program& fixture) {
    fixture.program.info.used_storage_buffer_types = IR::Type::U32;
    fixture.program.info.storage_buffers_descriptors = {{0, 0, 1, true}};
    fixture.program.info.image_descriptors.push_back({
        .type = TextureType::Color2D,
        .format = ImageFormat::R32_UINT,
        .is_written = true,
        .is_read = true,
        .is_integer = true,
        .cbuf_index = 0,
        .cbuf_offset = 0,
        .count = 1,
        .size_shift = 2,
    });
}

} // namespace

TEST_CASE("Fragment shader S2R SR_ORDERING_TICKET marks the program for pixel interlock",
          "[video_core][shader][interlock]") {
    TestEnvironment env{Stage::Fragment};
    Program fixture;
    bool uses_ordering_ticket{};
    Maxwell::TranslatorVisitor visitor{env, fixture.block, &uses_ordering_ticket};
    visitor.S2R(0xF0C8000000F70000ULL);
    CHECK(uses_ordering_ticket);
    CHECK_FALSE(fixture.block.Instructions().empty());

    TestEnvironment compute_env{Stage::Compute};
    Program compute_fixture;
    bool compute_uses_ordering_ticket{};
    Maxwell::TranslatorVisitor compute_visitor{compute_env, compute_fixture.block,
                                               &compute_uses_ordering_ticket};
    compute_visitor.S2R(0xF0C8000000F70000ULL);
    CHECK_FALSE(compute_uses_ordering_ticket);
}

TEST_CASE("Translated fragment shader that reads SR_ORDERING_TICKET asks for interlock",
          "[video_core][shader][interlock]") {
    const Translation translation{Stage::Fragment};
    CHECK(translation.program.info.uses_ordering_ticket);
    CHECK_FALSE(translation.program.blocks.empty());
}

TEST_CASE("SPIR-V for an interlocked fragment shader uses pixel interlock and coherent resources",
          "[video_core][shader][interlock]") {
    for (const bool supported : {false, true}) {
        Program fixture;
        AddResources(fixture);
        fixture.profile.support_fragment_shader_interlock = supported;
        fixture.program.info.uses_ordering_ticket = true;

        const auto code{Backend::SPIRV::EmitSPIRV(fixture.profile, fixture.program)};
        const auto capabilities{
            Instructions(code, static_cast<u32>(spv::Op::OpCapability))};
        const auto modes{Instructions(code, static_cast<u32>(spv::Op::OpExecutionMode))};
        const bool has_capability{std::ranges::any_of(capabilities, [](const auto& operands) {
            return operands.size() == 1 &&
                   operands[0] ==
                       static_cast<u32>(spv::Capability::FragmentShaderPixelInterlockEXT);
        })};
        const bool has_mode{std::ranges::any_of(modes, [](const auto& operands) {
            return operands.size() == 2 &&
                   operands[1] ==
                       static_cast<u32>(spv::ExecutionMode::PixelInterlockOrderedEXT);
        })};
        const auto begins{
            Instructions(code, static_cast<u32>(spv::Op::OpBeginInvocationInterlockEXT))};
        const auto ends{
            Instructions(code, static_cast<u32>(spv::Op::OpEndInvocationInterlockEXT))};

        CHECK(HasExtension(code, "SPV_EXT_fragment_shader_interlock") == supported);
        CHECK(has_capability == supported);
        CHECK(has_mode == supported);
        CHECK(begins.size() == (supported ? 1U : 0U));
        CHECK(ends.size() == (supported ? 1U : 0U));

        if (supported) {
            const size_t begin{OffsetOf(code, spv::Op::OpBeginInvocationInterlockEXT)};
            const size_t end{OffsetOf(code, spv::Op::OpEndInvocationInterlockEXT)};
            const size_t ret{OffsetOf(code, spv::Op::OpReturn)};
            CHECK(begin < end);
            CHECK(end < ret);
        }

        const auto decorations{Instructions(code, static_cast<u32>(spv::Op::OpDecorate))};
        const auto member_decorations{
            Instructions(code, static_cast<u32>(spv::Op::OpMemberDecorate))};
        const auto coherent_decorations = [](const auto& ops, size_t decoration_index) {
            return std::ranges::any_of(ops, [&](const auto& operands) {
                return operands.size() > decoration_index &&
                       operands[decoration_index] ==
                           static_cast<u32>(spv::Decoration::Coherent);
            });
        };
        CHECK(coherent_decorations(decorations, 1) == supported);
        CHECK(coherent_decorations(member_decorations, 2) == supported);
    }
}

TEST_CASE("Interlocked fragment shader ends the interlock before every exit",
          "[video_core][shader][interlock]") {
    Program fixture;
    AddResources(fixture);
    fixture.profile.support_fragment_shader_interlock = true;
    fixture.program.info.uses_ordering_ticket = true;
    IR::IREmitter{fixture.block}.DemoteToHelperInvocation();

    const auto code{Backend::SPIRV::EmitSPIRV(fixture.profile, fixture.program)};
    const auto begins{
        Instructions(code, static_cast<u32>(spv::Op::OpBeginInvocationInterlockEXT))};
    const auto ends{Instructions(code, static_cast<u32>(spv::Op::OpEndInvocationInterlockEXT))};
    CHECK(begins.size() == 1);
    CHECK(ends.size() == 2);

    const size_t begin{OffsetOf(code, spv::Op::OpBeginInvocationInterlockEXT)};
    const size_t kill{OffsetOf(code, spv::Op::OpKill)};
    const size_t ret{OffsetOf(code, spv::Op::OpReturn)};
    REQUIRE(kill < code.size());
    REQUIRE(ret < code.size());
    CHECK(begin < kill);
    CHECK(OffsetOf(code, spv::Op::OpEndInvocationInterlockEXT) < kill);
    CHECK(OffsetOf(code, spv::Op::OpEndInvocationInterlockEXT, kill) < ret);
}

TEST_CASE("Compute shader reading SR_ORDERING_TICKET emits no fragment interlock",
          "[video_core][shader][interlock]") {
    Program fixture;
    fixture.program.stage = Stage::Compute;
    fixture.program.workgroup_size = {32, 1, 1};
    fixture.profile.support_fragment_shader_interlock = true;
    fixture.program.info.uses_ordering_ticket = true;
    const auto code{Backend::SPIRV::EmitSPIRV(fixture.profile, fixture.program)};
    CHECK_FALSE(HasExtension(code, "SPV_EXT_fragment_shader_interlock"));
    CHECK(Instructions(code, static_cast<u32>(spv::Op::OpBeginInvocationInterlockEXT)).empty());
    CHECK(Instructions(code, static_cast<u32>(spv::Op::OpEndInvocationInterlockEXT)).empty());
}
