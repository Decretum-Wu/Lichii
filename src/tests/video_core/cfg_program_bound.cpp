// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <stdexcept>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/decode.h"
#include "shader_recompiler/frontend/maxwell/opcodes.h"
#include "shader_recompiler/object_pool.h"

namespace {

using Shader::MAX_PROGRAM_SIZE;
using Shader::Maxwell::Opcode;

constexpr u64 Nop = 0x50B0000000070F00ULL;  // NOP: neither branches nor exits
constexpr u64 Exit = 0xE30000000007000FULL; // EXIT, unconditional
constexpr u64 Brx = 0xE25000000007000FULL;  // BRX through R0, no table set up for it

// More reads than any bounded analysis makes: past it the analysis is running away, and the test
// fails at once instead of walking the address space.
constexpr u64 ReadCap = MAX_PROGRAM_SIZE / sizeof(u64) + 4096;

// Guest memory filled with NOPs, with optional instructions at given addresses.
class NopMemory final : public Shader::Environment {
public:
    NopMemory() {
        stage = Shader::Stage::Compute;
    }
    u64 ReadInstruction(u32 address) override {
        if (++reads > ReadCap) {
            throw std::runtime_error("analysis ran past every bound");
        }
        for (const auto& [at, word] : words) {
            if (at && *at == address) {
                return word;
            }
        }
        return Nop;
    }
    u32 ProgramSizeLimit() const override {
        return limit;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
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
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

    std::array<std::pair<std::optional<u32>, u64>, 2> words{};
    u32 limit{MAX_PROGRAM_SIZE};
    u64 reads{};
};

void Analyze(NopMemory& env, u32 start) {
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> blocks{32};
    Shader::Maxwell::Flow::CFG cfg{env, blocks, start};
}

} // namespace

TEST_CASE("The test program's filler is a NOP", "[shader][control_flow]") {
    CHECK(Shader::Maxwell::Decode(Nop) == Opcode::NOP);
    CHECK(Shader::Maxwell::Decode(Exit) == Opcode::EXIT);
    CHECK(Shader::Maxwell::Decode(Brx) == Opcode::BRX);
}

TEST_CASE("Control flow analysis of a program with no exit stops at the program size limit",
          "[shader][control_flow]") {
    for (const u32 start : {0u, 0x50u, 0x7fff'0000u}) {
        NopMemory env;
        CHECK_THROWS_AS(Analyze(env, start), Shader::RuntimeError);
        // Every instruction slot up to the limit, and no more.
        CHECK(env.reads <= MAX_PROGRAM_SIZE / sizeof(u64));
    }
}

TEST_CASE("Control flow analysis accepts a program that ends at the size limit",
          "[shader][control_flow]") {
    for (const u32 start : {0u, 0x50u}) {
        // The last instruction slot inside the limit (offset 24 of its 32-byte group).
        NopMemory env;
        env.words[0] = {start + MAX_PROGRAM_SIZE - static_cast<u32>(sizeof(u64)), Exit};
        CHECK_NOTHROW(Analyze(env, start));
    }
}

TEST_CASE("An environment that bounds its own reads can raise the analysis limit",
          "[shader][control_flow]") {
    NopMemory env;
    env.limit = 2 * MAX_PROGRAM_SIZE;
    env.words[0] = {MAX_PROGRAM_SIZE + 0x18u, Exit};
    CHECK_NOTHROW(Analyze(env, 0));
}

TEST_CASE("The indirect branch table search stops at a program that starts at address 0",
          "[shader][control_flow]") {
    // A BRX in the program's first slot, with nothing before it that loads its table: the
    // search back from it reaches the start at once.
    NopMemory env;
    env.words[0] = {8u, Brx};
    CHECK_THROWS_AS(Analyze(env, 0), Shader::Exception);
    CHECK(env.reads < 16);
}
