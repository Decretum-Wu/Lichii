// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <bit>
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/direct_fragment.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/impl.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"

namespace Shader::Ampere {
namespace {

enum class Op {
    Unsupported,
    Nop,
    Mov,
    ZeroPair,
    Ipa,
    Fmul,
    Fadd,
    Ffma,
    MinMax,
    Mufu,
    Tex2D,
    WidenHalf,
    Exit
};

bool ValidSource(const Instruction& insn) {
    switch (insn.Bits(9, 3)) {
    case 1:
        return insn.Bits(40, 22) == 0;
    case 2:
    case 4:
        return true;
    case 3:
    case 5:
        return insn.Bits(32, 8) == 0 && insn.Bits(59, 3) == 0 && insn.Bits(54, 5) < 17;
    default:
        return false;
    }
}

Op Decode(const Instruction& insn) {
    const auto& [word, b, mode, control] = insn.words;
    if (insn.Bits(12, 4) != 7 || (control & 0xc00001ffU) != 0) {
        return Op::Unsupported;
    }
    const u32 form = insn.Bits(9, 3);
    switch (insn.Bits(0, 12)) {
    case 0x918:
        if (word == 0x7918 && b == 0 && mode == 0) {
            return Op::Nop;
        }
        break;
    case 0x91a:
        if (word == 0x791a && (b & ~0x7fffU) == 0x8000 && mode == 0) {
            return Op::Nop;
        }
        break;
    case 0x805:
        if (!insn.Bits(24, 8) && b == 0 && mode == 0x1ff00 && insn.Bits(16, 8) < 254) {
            return Op::ZeroPair;
        }
        break;
    case 0x94d:
        if (word == 0x794d && b == 0 && mode == 0x03800000) {
            return Op::Exit;
        }
        break;
    case 0x202:
    case 0x802:
    case 0xa02:
        if (ValidSource(insn) && mode == 0xf00 && !insn.Bits(24, 8) &&
            (form == 4 || !insn.Bits(62, 2))) {
            return Op::Mov;
        }
        break;
    case 0x326: {
        const auto attr = static_cast<IR::Attribute>(insn.Bits(64, 8));
        if (!insn.Bits(24, 8) && b == 255 && (mode & ~0x50ffU) == 0xe0000 &&
            (IR::IsGeneric(attr) ||
             (attr >= IR::Attribute::PositionX && attr <= IR::Attribute::PositionW))) {
            return Op::Ipa;
        }
        break;
    }
    case 0x220:
    case 0x820:
    case 0xa20:
        if (ValidSource(insn) && (mode & ~0x1e300U) == 0x400000 &&
            (insn.Bits(78, 2) == 0 || insn.Bits(78, 2) == 3)) {
            return Op::Fmul;
        }
        break;
    case 0x221:
    case 0x421:
    case 0x621:
    case 0x821:
    case 0xa21:
        if (ValidSource(insn) && (mode & ~0x12300U) == 0) {
            return Op::Fadd;
        }
        break;
    case 0x223:
    case 0x423:
    case 0x623:
    case 0x823:
    case 0xa23:
        if (ValidSource(insn) && (mode & ~0x12fffU) == 0) {
            return Op::Ffma;
        }
        break;
    case 0x209:
    case 0x809:
    case 0xa09:
        if (ValidSource(insn) && (mode & ~0x04010300U) == 0x03800000) {
            return Op::MinMax;
        }
        break;
    case 0x308:
    case 0xb08: {
        const u32 function = insn.Bits(74, 6);
        if (ValidSource(insn) && !insn.Bits(24, 8) && (mode & ~0xfc00U) == 0 &&
            ((function >= 2 && function <= 5) || function == 8)) {
            return Op::Mufu;
        }
        break;
    }
    case 0x304:
        if (!insn.Bits(24, 8) && b < 256 && mode == 0x00101000) {
            return Op::WidenHalf;
        }
        break;
    case 0xb60: {
        const u32 mask = insn.Bits(72, 4);
        const u32 count = static_cast<u32>(std::popcount(mask));
        const u32 first = insn.Bits(16, 8);
        const u32 second = insn.Bits(64, 8);
        if ((b & 0xffe00000U) != 0x30800000 || (mode & ~0x04900fffU) != 0xe0000 || count == 0 ||
            first + std::min(2U, count) > 255 || (count > 1 && first % 2)) {
            break;
        }
        if (count <= 2) {
            return second == 255 ? Op::Tex2D : Op::Unsupported;
        }
        if (second + count - 2 <= 255 && second != first && second != first + 1 &&
            (count == 3 || !(second % 2))) {
            return Op::Tex2D;
        }
        break;
    }
    }
    return Op::Unsupported;
}

class FragmentTranslator {
public:
    explicit FragmentTranslator(Environment& env, IR::Block& block)
        : visitor{env, block}, ir{visitor.ir} {}

    void Translate(const Instruction& insn) {
        const auto dest = static_cast<IR::Reg>(insn.Bits(16, 8));
        const Op op = Decode(insn);
        switch (op) {
        case Op::Nop:
            return;
        case Op::Mov:
            visitor.X(dest, Source(insn));
            return;
        case Op::ZeroPair:
            visitor.X(dest, ir.Imm32(0U));
            visitor.X(dest + 1, ir.Imm32(0U));
            return;
        case Op::Ipa: {
            const auto attr = static_cast<IR::Attribute>(insn.Bits(64, 8));
            visitor.F(dest,
                      visitor.InterpolatedAttribute(attr, ir.GetAttribute(attr), insn.Bits(78, 1)));
            return;
        }
        case Op::Mufu:
            visitor.F(dest, Mufu(insn));
            return;
        case Op::WidenHalf: {
            const auto halves = ir.UnpackHalf2x16(Source(insn));
            visitor.F(dest, IR::F32{ir.CompositeExtract(halves, 0)});
            return;
        }
        case Op::Tex2D:
            Sample(insn);
            return;
        case Op::Fmul:
        case Op::Fadd:
        case Op::Ffma:
        case Op::MinMax:
            visitor.F(dest, Arithmetic(insn, op));
            return;
        case Op::Exit:
            visitor.ExitFragment();
            return;
        default:
            throw NotImplementedException("Unsupported direct fragment instruction");
        }
    }

private:
    IR::F32 Mufu(const Instruction& insn) {
        const auto value = FloatSource(insn);
        switch (insn.Bits(74, 6)) {
        case 2:
            return ir.FPExp2(value);
        case 3:
            return ir.FPLog2(value);
        case 4:
            return ir.FPRecip(value);
        case 5:
            return ir.FPRecipSqrt(value);
        case 8:
            return ir.FPSqrt(value);
        default:
            throw NotImplementedException("Unsupported direct MUFU");
        }
    }

    void Sample(const Instruction& insn) {
        const auto x = visitor.F(static_cast<IR::Reg>(insn.Bits(24, 8)));
        const auto y = visitor.F(static_cast<IR::Reg>(insn.Bits(32, 8)));
        const auto coords = ir.CompositeConstruct(x, y);
        const auto handle = ir.Imm32(insn.Bits(40, 14) * 4U);
        IR::TextureInstInfo info{};
        info.type.Assign(TextureType::Color2D);
        const auto sample =
            insn.Bits(87, 1) ? ir.ImageSampleExplicitLod(handle, coords, ir.Imm32(0.0f), {}, info)
                             : ir.ImageSampleImplicitLod(handle, coords, {}, {}, {}, info);
        u32 written{};
        for (u32 channel = 0; channel < 4; ++channel) {
            if (insn.Bits(72 + channel, 1)) {
                const u32 base = insn.Bits(written < 2 ? 16 : 64, 8);
                visitor.F(static_cast<IR::Reg>(base + written % 2),
                          IR::F32{ir.CompositeExtract(sample, channel)});
                ++written;
            }
        }
    }

    IR::U32 Source(const Instruction& insn) {
        switch (insn.Bits(9, 3)) {
        case 1:
            return visitor.X(static_cast<IR::Reg>(insn.Bits(32, 8)));
        case 2:
        case 4:
            return ir.Imm32(insn.words[1]);
        default:
            return ir.GetCbuf(ir.Imm32(insn.Bits(54, 5)), ir.Imm32(insn.Bits(38, 16)));
        }
    }

    IR::F32 FloatSource(const Instruction& insn) {
        const IR::F32 value{ir.BitCast<IR::F32>(Source(insn))};
        const u32 form = insn.Bits(9, 3);
        if (form == 2 || form == 4) {
            return value;
        }
        return ir.FPAbsNeg(value, insn.Bits(62, 1), insn.Bits(63, 1));
    }

    IR::F32 Arithmetic(const Instruction& insn, Op op) {
        const IR::F32 a{ir.FPAbsNeg(visitor.F(static_cast<IR::Reg>(insn.Bits(24, 8))),
                                    insn.Bits(73, 1), insn.Bits(72, 1))};
        const IR::F32 b{FloatSource(insn)};
        const auto fmz = insn.Bits(80, 1) ? IR::FmzMode::FTZ : IR::FmzMode::None;
        if (op == Op::MinMax) {
            const IR::FpControl control{.fmz_mode = fmz};
            return insn.Bits(90, 1) ? ir.FPMax(a, b, control) : ir.FPMin(a, b, control);
        }
        const IR::FpControl control{
            .no_contraction = true,
            .rounding = insn.Bits(78, 2) == 3 ? IR::FpRounding::RZ : IR::FpRounding::RN,
            .fmz_mode = fmz,
        };
        const auto result = [&]() -> IR::F32 {
            if (op == Op::Fadd) {
                return ir.FPAdd(a, b, control);
            }
            if (op == Op::Fmul) {
                return ir.FPMul(a, b, control);
            }
            const IR::F32 c{ir.FPAbsNeg(visitor.F(static_cast<IR::Reg>(insn.Bits(64, 8))),
                                        insn.Bits(74, 1), insn.Bits(75, 1))};
            const u32 form = insn.Bits(9, 3);
            return form == 2 || form == 3 ? ir.FPFma(a, c, b, control) : ir.FPFma(a, b, c, control);
        }();
        return insn.Bits(77, 1) ? IR::F32{ir.FPSaturate(result)} : result;
    }

    Maxwell::TranslatorVisitor visitor;
    IR::IREmitter& ir;
};

} // Anonymous namespace

std::optional<FragmentInputs> AnalyzeFragment(std::span<const Instruction> code) {
    if (code.size() < 2 || Decode(code.back()) != Op::Exit) {
        return std::nullopt;
    }
    FragmentInputs inputs;
    for (const auto& insn : code.first(code.size() - 1)) {
        const Op op = Decode(insn);
        if (op == Op::Unsupported || op == Op::Exit) {
            return std::nullopt;
        }
        if (op == Op::Tex2D) {
            inputs.texture_buffer = insn.Bits(54, 5);
        }
    }
    return inputs;
}

IR::Program TranslateFragment(ObjectPool<IR::Inst>& inst_pool, ObjectPool<IR::Block>& block_pool,
                              Environment& env, const HostTranslateInfo& host_info) {
    if (env.ShaderStage() != Stage::Fragment || !env.IsNativeProgram() ||
        !AnalyzeFragment(env.DirectFragment())) {
        throw NotImplementedException("Unsupported direct fragment program");
    }
    IR::Block* const block{block_pool.Create(inst_pool)};
    IR::IREmitter{*block}.Prologue();
    FragmentTranslator translator{env, *block};
    for (const auto& insn : env.DirectFragment()) {
        translator.Translate(insn);
    }
    IR::Block* const exit{block_pool.Create(inst_pool)};
    IR::IREmitter{*exit}.Epilogue();
    block->AddBranch(exit);
    IR::AbstractSyntaxList syntax;
    for (IR::Block* current : {block, exit}) {
        auto& node = syntax.emplace_back();
        node.type = IR::AbstractSyntaxNode::Type::Block;
        node.data.block = current;
    }
    syntax.emplace_back().type = IR::AbstractSyntaxNode::Type::Return;
    HostTranslateInfo normalized{host_info};
    normalized.ApplyDescriptorLimitPolicy();
    return Maxwell::FinalizeProgram(std::move(syntax), env, normalized);
}

} // namespace Shader::Ampere
