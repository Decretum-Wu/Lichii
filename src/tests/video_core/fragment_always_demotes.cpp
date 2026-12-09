// SPDX-License-Identifier: GPL-3.0-or-later

#include <deque>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;
using Type = IR::AbstractSyntaxNode::Type;

class TestEnvironment final : public Shader::Environment {
public:
    TestEnvironment() { stage = Shader::Stage::Fragment; }
    u64 ReadInstruction(u32) override { return 0; }
    u32 ReadCbufValue(u32, u32) override { return 0; }
    Shader::TextureType ReadTextureType(u32) override { return Shader::TextureType::Color2D; }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 1; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return 0; }
    u32 SharedMemorySize() const override { return 0; }
    std::array<u32, 3> WorkgroupSize() const override { return {1, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

enum class Demote { Entry, InBranch, AfterBranchReturn };

// entry, then an if over `branch`, then `merge`. The demote goes where `where` says; with
// AfterBranchReturn the branch returns and the merge demotes.
bool AlwaysDemotes(Demote where, Shader::Stage stage = Shader::Stage::Fragment) {
    Shader::ObjectPool<IR::Inst> pool{64};
    std::deque<IR::Block> blocks;
    IR::Block& entry{blocks.emplace_back(pool)};
    IR::Block& branch{blocks.emplace_back(pool)};
    IR::Block& merge{blocks.emplace_back(pool)};
    entry.AddBranch(&branch);
    entry.AddBranch(&merge);
    branch.AddBranch(&merge);
    IR::IREmitter entry_ir{entry};
    const IR::U1 cond{
        entry_ir.INotEqual(entry_ir.GetCbuf(entry_ir.Imm32(1), entry_ir.Imm32(0)), entry_ir.Imm32(0))};
    IR::IREmitter branch_ir{branch};
    IR::IREmitter merge_ir{merge};
    if (where == Demote::Entry) {
        entry_ir.DemoteToHelperInvocation();
    } else if (where == Demote::InBranch) {
        branch_ir.DemoteToHelperInvocation();
    } else {
        merge_ir.DemoteToHelperInvocation();
    }
    merge_ir.Epilogue();

    IR::Program program;
    program.stage = stage;
    program.blocks = {&entry, &branch, &merge};
    program.post_order_blocks = {&merge, &branch, &entry};
    auto& list{program.syntax_list};
    list.push_back({.data{.block = &entry}, .type = Type::Block});
    IR::AbstractSyntaxNode if_node{.type = Type::If};
    if_node.data.if_node = {.cond = cond, .body = &branch, .merge = &merge};
    list.push_back(if_node);
    list.push_back({.data{.block = &branch}, .type = Type::Block});
    if (where == Demote::AfterBranchReturn) {
        list.push_back({.type = Type::Return});
    }
    IR::AbstractSyntaxNode end_if{.type = Type::EndIf};
    end_if.data.end_if = {.merge = &merge};
    list.push_back(end_if);
    list.push_back({.data{.block = &merge}, .type = Type::Block});
    list.push_back({.type = Type::Return});
    TestEnvironment env;
    Shader::Optimization::CollectShaderInfoPass(env, program);
    return program.info.always_demotes;
}
} // Anonymous namespace

TEST_CASE("A fragment shader that demotes outside every branch writes no colour",
          "[shader_recompiler][always_demotes]") {
    // Yo-kai Watch's packing shader stores four texels through an image, then demotes.
    REQUIRE(AlwaysDemotes(Demote::Entry));
    REQUIRE_FALSE(AlwaysDemotes(Demote::InBranch));
    REQUIRE_FALSE(AlwaysDemotes(Demote::AfterBranchReturn));
    REQUIRE_FALSE(AlwaysDemotes(Demote::Entry, Shader::Stage::VertexB));
}
