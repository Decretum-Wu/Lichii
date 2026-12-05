// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/object_pool.h"

namespace {

using Shader::Maxwell::Flow::MAX_PROGRAM_SIZE;

constexpr u64 Exit = 0xE30000000007000FULL; // EXIT, unconditional

// Guest memory that reads as zeros, with an optional EXIT at one address. Zero words decode to an
// instruction that neither branches nor exits, so analysis walks on until it finds the exit.
class ZeroMemory final : public Shader::Environment {
public:
    explicit ZeroMemory(std::optional<u32> exit_address_) : exit_address{exit_address_} {
        stage = Shader::Stage::Compute;
    }
    u64 ReadInstruction(u32 address) override {
        ++reads;
        return exit_address && address == *exit_address ? Exit : 0;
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

    std::optional<u32> exit_address;
    u64 reads{};
};

void Analyze(ZeroMemory& env, u32 start) {
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> blocks{32};
    Shader::Maxwell::Flow::CFG cfg{env, blocks, start};
}

} // namespace

TEST_CASE("Control flow analysis of a program with no exit stops at the program size limit",
          "[shader][control_flow]") {
    for (const u32 start : {0u, 0x50u, 0x7fff'0000u}) {
        ZeroMemory env{std::nullopt};
        CHECK_THROWS_AS(Analyze(env, start), Shader::RuntimeError);
        // Every instruction slot up to the limit, and no more.
        CHECK(env.reads <= MAX_PROGRAM_SIZE / sizeof(u64));
    }
}

TEST_CASE("Control flow analysis accepts a program that ends at the size limit",
          "[shader][control_flow]") {
    for (const u32 start : {0u, 0x50u}) {
        // The last instruction slot inside the limit (offset 24 of its 32-byte group).
        const u32 last = start + MAX_PROGRAM_SIZE - static_cast<u32>(sizeof(u64));
        ZeroMemory env{last};
        CHECK_NOTHROW(Analyze(env, start));
    }
}
