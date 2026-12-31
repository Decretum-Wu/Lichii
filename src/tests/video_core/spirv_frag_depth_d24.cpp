// SPDX-License-Identifier: GPL-3.0-or-later

#include <bit>
#include <cstring>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/runtime_info.h"

namespace {
namespace IR = Shader::IR;

constexpr u32 OpExtInstImport = 11;
constexpr u32 OpExtInst = 12;
constexpr u32 GLSLstd450RoundEven = 2;

size_t CountRoundEven(const std::vector<u32>& code) {
    constexpr std::string_view glsl{"GLSL.std.450"};
    u32 glsl_set{};
    size_t count{};
    for (size_t offset = 5; offset < code.size();) {
        const u32 word_count = code[offset] >> 16;
        REQUIRE(word_count > 0);
        REQUIRE(offset + word_count <= code.size());
        const u32 opcode = code[offset] & 0xffff;
        if (opcode == OpExtInstImport && word_count >= 3) {
            const auto* name = reinterpret_cast<const char*>(&code[offset + 2]);
            if (std::strncmp(name, glsl.data(), glsl.size()) == 0) {
                glsl_set = code[offset + 1];
            }
        } else if (opcode == OpExtInst && word_count >= 5 && code[offset + 3] == glsl_set &&
                   code[offset + 4] == GLSLstd450RoundEven) {
            ++count;
        }
        offset += word_count;
    }
    return count;
}

std::vector<u32> EmitFragDepth(bool quantize, bool from_frag_coord) {
    Shader::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Shader::Stage::Fragment;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    IR::IREmitter ir{block};
    if (from_frag_coord) {
        ir.SetFragDepth(ir.GetAttribute(IR::Attribute::PositionZ));
        program.info.loads.Set(IR::Attribute::PositionZ, true);
    } else {
        ir.SetFragDepth(ir.Imm32(0.25f));
    }
    program.info.stores_frag_depth = true;
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    Shader::RuntimeInfo runtime_info{};
    runtime_info.quantize_frag_depth_d24 = quantize;
    Shader::Backend::Bindings bindings;
    return Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, program, bindings);
}
} // Anonymous namespace

TEST_CASE("SPIR-V FragDepth is rounded to D24 only when the host emulates D24",
          "[video_core][spirv][frag_depth_d24]") {
    for (const bool from_frag_coord : {false, true}) {
        CAPTURE(from_frag_coord);
        CHECK(CountRoundEven(EmitFragDepth(false, from_frag_coord)) == 0);
        // Without a FragCoord load of its own the shader still declares FragCoord to compare.
        CHECK(CountRoundEven(EmitFragDepth(true, from_frag_coord)) == 1);
    }
}

TEST_CASE("A signed viewport restores raster depth even without guest FragCoord reads",
          "[video_core][spirv][signed_viewport_depth]") {
    for (const bool restore : {false, true}) {
        CAPTURE(restore);
        Shader::ObjectPool<IR::Inst> pool;
        IR::Block block{pool};
        IR::Program program;
        program.stage = Shader::Stage::Fragment;
        program.blocks = {&block};
        program.post_order_blocks = {&block};
        program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                               {{}, IR::AbstractSyntaxNode::Type::Return}};
        IR::IREmitter ir{block};
        ir.Prologue();
        Shader::Profile profile{};
        profile.supported_spirv = 0x00010300;
        Shader::RuntimeInfo runtime{};
        runtime.restore_signed_depth = restore;
        Shader::Backend::Bindings bindings;
        const auto code = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
        bool replacing{}, stored{};
        u32 glsl{}, float_type{}, uint_type{}, index_z{}, zero{}, one{}, two{}, minus_one{};
        u32 coord{}, depth{}, ptr_z{}, z{}, remapped{}, lower_bound{}, clamped{};
        for (size_t pos = 5; pos < code.size();) {
            const u32 size = code[pos] >> 16;
            REQUIRE(size > 0);
            REQUIRE(pos + size <= code.size());
            const auto op = static_cast<spv::Op>(code[pos] & 0xffff);
            if (op == spv::Op::OpExtInstImport && size >= 6 &&
                std::memcmp(&code[pos + 2], "GLSL.std.450", sizeof("GLSL.std.450")) == 0) {
                glsl = code[pos + 1];
            } else if (op == spv::Op::OpExecutionMode &&
                code[pos + 2] == static_cast<u32>(spv::ExecutionMode::DepthReplacing)) {
                replacing = true;
            } else if (op == spv::Op::OpDecorate && size == 4 &&
                       code[pos + 2] == static_cast<u32>(spv::Decoration::BuiltIn)) {
                const auto builtin = static_cast<spv::BuiltIn>(code[pos + 3]);
                if (builtin == spv::BuiltIn::FragDepth) {
                    depth = code[pos + 1];
                } else if (builtin == spv::BuiltIn::FragCoord) {
                    coord = code[pos + 1];
                }
            } else if (op == spv::Op::OpTypeFloat && code[pos + 2] == 32) {
                float_type = code[pos + 1];
            } else if (op == spv::Op::OpTypeInt && code[pos + 2] == 32 && code[pos + 3] == 0) {
                uint_type = code[pos + 1];
            } else if (op == spv::Op::OpConstant && size == 4 && code[pos + 1] == uint_type &&
                       code[pos + 3] == 2) {
                index_z = code[pos + 2];
            } else if (op == spv::Op::OpConstant && size == 4 && code[pos + 1] == float_type) {
                const auto value = std::bit_cast<float>(code[pos + 3]);
                if (value == 0.0f) {
                    zero = code[pos + 2];
                } else if (value == 1.0f) {
                    one = code[pos + 2];
                } else if (value == 2.0f) {
                    two = code[pos + 2];
                } else if (value == -1.0f) {
                    minus_one = code[pos + 2];
                }
            } else if (op == spv::Op::OpAccessChain && size == 5 && code[pos + 3] == coord &&
                       code[pos + 4] == index_z) {
                ptr_z = code[pos + 2];
            } else if (op == spv::Op::OpLoad && code[pos + 3] == ptr_z) {
                z = code[pos + 2];
            } else if (op == spv::Op::OpExtInst && code[pos + 3] == glsl) {
                if (size == 8 && code[pos + 4] == GLSLstd450Fma && code[pos + 5] == z &&
                    code[pos + 6] == two && code[pos + 7] == minus_one) {
                    remapped = code[pos + 2];
                } else if (size == 7 && code[pos + 4] == GLSLstd450NMax &&
                           code[pos + 5] == remapped && code[pos + 6] == zero) {
                    lower_bound = code[pos + 2];
                } else if (size == 7 && code[pos + 4] == GLSLstd450NMin &&
                           code[pos + 5] == lower_bound && code[pos + 6] == one) {
                    clamped = code[pos + 2];
                }
            } else if (op == spv::Op::OpStore && code[pos + 1] == depth) {
                CHECK(code[pos + 2] == clamped);
                stored = true;
            }
            pos += size;
        }
        CHECK(replacing == restore);
        CHECK((remapped != 0) == restore);
        CHECK((clamped != 0) == restore);
        CHECK(stored == restore);
    }
}
