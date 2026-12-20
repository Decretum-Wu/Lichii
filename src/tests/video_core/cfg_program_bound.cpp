// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/decode.h"
#include "shader_recompiler/frontend/maxwell/opcodes.h"
#include "shader_recompiler/object_pool.h"
#include "video_core/shader_environment.h"
#include "video_core/stage_cache.h"

namespace {

using Shader::MAX_PROGRAM_SIZE;
using Shader::Maxwell::Opcode;

constexpr u64 Nop = 0x50B0000000070F00ULL;  // NOP: neither branches nor exits
constexpr u64 Exit = 0xE30000000007000FULL; // EXIT, unconditional

/// BRA, unconditional, to `target` from an instruction at `pc` (the offset counts from the next
/// instruction).
constexpr u64 Branch(u32 pc, u32 target) {
    const u32 offset = target - (pc + 8);
    return 0xE24000000007000FULL | (u64{offset & 0xFFFFFF} << 20);
}

/// Instruction slots control flow analysis reads in a window of `bytes`: every fourth 8-byte slot
/// of a 32-byte group is a scheduling word, which it skips.
constexpr u64 InstructionReads(u64 bytes) {
    return bytes / sizeof(u64) / 4 * 3;
}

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

/// The shader cache's environment over a program it holds whole, as for a lowered native
/// program: `bytes` of NOPs from address 0 with an EXIT in the last instruction slot. Reads past
/// the held code would go to guest memory, which this environment has none of, so the program
/// is longer than every read the analysis makes.
class HeldProgram final : public VideoCommon::GenericEnvironment {
public:
    HeldProgram(u32 bytes, bool native) {
        stage = Shader::Stage::Compute;
        code.assign(bytes / sizeof(u64) + 4, Nop);
        exit_address = bytes - static_cast<u32>(sizeof(u64));
        code[exit_address / sizeof(u64)] = Exit;
        cached_lowest = 0;
        cached_highest = static_cast<u32>((code.size() - 1) * sizeof(u64));
        workgroup_size = {1, 1, 1};
        // A lowered native program records how much native code it came from.
        native_source_size = native ? bytes : 0;
    }

    u32 exit_address{};

    void Put(u32 address, u64 word) {
        code[address / sizeof(u64)] = word;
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
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
};

/// The same program as a disk cache record replays it.
VideoCommon::FileEnvironment Recorded(const HeldProgram& program) {
    std::ostringstream out{std::ios::binary};
    program.Serialize(out, 0);
    const std::string bytes = out.str();
    std::istringstream in{bytes, std::ios::binary};
    VideoCommon::FileEnvironment file;
    file.Deserialize(in, static_cast<std::streamoff>(bytes.size()));
    return file;
}

void Analyze(Shader::Environment& env, u32 start) {
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> blocks{32};
    Shader::Maxwell::Flow::CFG cfg{env, blocks, start};
}

// A window past 1 MiB: its EXIT is beyond a guest memory program's limit.
constexpr u32 LongProgram = MAX_PROGRAM_SIZE + 0x1000;

} // namespace

TEST_CASE("The test programs' instruction words decode as intended", "[shader][control_flow]") {
    CHECK(Shader::Maxwell::Decode(Nop) == Opcode::NOP);
    CHECK(Shader::Maxwell::Decode(Exit) == Opcode::EXIT);
    CHECK(Shader::Maxwell::Decode(Branch(0x108, 0x8)) == Opcode::BRA);
}

TEST_CASE("Control flow analysis of a program with no exit stops at the program size limit",
          "[shader][control_flow]") {
    for (const u32 start : {0u, 0x50u, 0x7fff'0000u}) {
        NopMemory env;
        CHECK_THROWS_AS(Analyze(env, start), Shader::RuntimeError);
        // Exactly the instruction slots of the window from the start, and not one more.
        CHECK(env.reads == InstructionReads(MAX_PROGRAM_SIZE));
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

TEST_CASE("Control flow analysis refuses a program whose exit is the first slot past the limit",
          "[shader][control_flow]") {
    // From 0x50 the slot at start + limit is an instruction, not a scheduling word: the first
    // address outside the window is read only if the bound lets it through.
    NopMemory env;
    env.words[0] = {0x50u + MAX_PROGRAM_SIZE, Exit};
    CHECK_THROWS_AS(Analyze(env, 0x50), Shader::RuntimeError);
    CHECK(env.reads == InstructionReads(MAX_PROGRAM_SIZE));
}

TEST_CASE("Control flow analysis refuses a branch to before the program's start",
          "[shader][control_flow]") {
    // The program's first instruction branches 0x100 bytes back, below its start.
    NopMemory env;
    env.words[0] = {0x108u, Branch(0x108, 0x8)};
    env.words[1] = {0x8u, Exit};
    CHECK_THROWS_AS(Analyze(env, 0x100), Shader::RuntimeError);
    CHECK(env.reads < 16);
}

TEST_CASE("An environment that bounds its own reads can raise the analysis limit",
          "[shader][control_flow]") {
    NopMemory env;
    env.limit = 2 * MAX_PROGRAM_SIZE;
    env.words[0] = {MAX_PROGRAM_SIZE + 0x18u, Exit};
    CHECK_NOTHROW(Analyze(env, 0));
}

TEST_CASE("A lowered native program is analyzed past a guest memory program's limit",
          "[shader][control_flow]") {
    HeldProgram native{LongProgram, true};
    REQUIRE(native.exit_address >= MAX_PROGRAM_SIZE);
    CHECK_NOTHROW(Analyze(native, 0));

    // The same code, held but not lowered, is a guest memory program: refused at the limit.
    HeldProgram guest{LongProgram, false};
    CHECK_THROWS_AS(Analyze(guest, 0), Shader::RuntimeError);
}

TEST_CASE("A disk cache record is analyzed past a guest memory program's limit",
          "[shader][control_flow]") {
    // A record of the lowered program above, as the pipeline cache replays it at boot.
    HeldProgram native{LongProgram, true};
    VideoCommon::FileEnvironment record = Recorded(native);
    CHECK_NOTHROW(Analyze(record, 0));
}

TEST_CASE("Control flow analysis refuses a branch to before the program's start at any limit",
          "[shader][control_flow]") {
    // As above, in environments that raise the limit to the largest size: 0x8 is 0xffffff00 bytes
    // from the start (0x108, after its scheduling word) through the subtraction's wrap, inside
    // that limit, and each of them can read it.
    SECTION("an environment with the largest limit") {
        NopMemory env;
        env.limit = ~0U;
        env.words[0] = {0x108u, Branch(0x108, 0x8)};
        env.words[1] = {0x8u, Exit};
        CHECK_THROWS_AS(Analyze(env, 0x100), Shader::RuntimeError);
        CHECK(env.reads < 16);
    }
    HeldProgram native{0x1000, true};
    native.Put(0x108, Branch(0x108, 0x8));
    SECTION("a lowered native program, which holds its code from address 0") {
        CHECK_THROWS_AS(Analyze(native, 0x100), Shader::RuntimeError);
    }
    SECTION("its disk cache record") {
        VideoCommon::FileEnvironment record = Recorded(native);
        CHECK_THROWS_AS(Analyze(record, 0x100), Shader::RuntimeError);
    }
}

TEST_CASE("A stage cache Recorder reports its environment's program size limit",
          "[shader][control_flow][stage_cache]") {
    NopMemory env;
    VideoCommon::StageCache::Recorder recorder{env};
    for (const u32 limit : {MAX_PROGRAM_SIZE, 2 * MAX_PROGRAM_SIZE, ~0U}) {
        env.limit = limit;
        CHECK(recorder.ProgramSizeLimit() == limit);
    }
    for (const bool native : {false, true}) {
        HeldProgram program{0x1000, native};
        VideoCommon::StageCache::Recorder held{program};
        CHECK(held.ProgramSizeLimit() == program.ProgramSizeLimit());
    }
}

TEST_CASE("A lowered native program recorded by the stage cache is analyzed past a guest memory "
          "program's limit",
          "[shader][control_flow][stage_cache]") {
    // The pipeline cache analyzes a stage through a Recorder when it records the stage for reuse,
    // over the shader cache's environment or, at boot, over the disk cache record.
    HeldProgram native{LongProgram, true};
    SECTION("the shader cache's environment") {
        VideoCommon::StageCache::Recorder recorder{native};
        CHECK_NOTHROW(Analyze(recorder, 0));
    }
    SECTION("its disk cache record") {
        VideoCommon::FileEnvironment record = Recorded(native);
        VideoCommon::StageCache::Recorder recorder{record};
        CHECK_NOTHROW(Analyze(recorder, 0));
    }
    SECTION("the same code, held but not lowered, is still refused at the limit") {
        HeldProgram guest{LongProgram, false};
        VideoCommon::StageCache::Recorder recorder{guest};
        CHECK_THROWS_AS(Analyze(recorder, 0), Shader::RuntimeError);
    }
}
