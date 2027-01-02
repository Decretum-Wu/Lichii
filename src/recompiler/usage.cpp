// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <vector>

#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#include "recompiler/a64_flow.h"
#include "recompiler/usage.h"

namespace Recompiler {
namespace {

namespace IR = Dynarmic::IR;
namespace A64 = Dynarmic::A64;
using IR::Opcode;

/// Straight code up to a call, a jump or an exit.
struct Part {
    Slots use; ///< Read before it is written
    Slots def;
    enum class End { Next, Call, CallUnknown, System, Return, TailCall, TailUnknown, Exit } end{End::Next};
    u32 callee{};
    u32 at{};
    std::vector<u32> next; ///< Parts
    Slots live;            ///< What may be read from its start on, by a caller too
    Slots need;            ///< The same without what only a caller reads
    bool away{};           ///< Only leaves the function
};

struct Body {
    std::vector<Part> parts;
    u32 first{};
};

void Use(Part& part, u32 slot) {
    if (!part.def[slot]) {
        part.use[slot] = true;
    }
}

Slots AllFlags() {
    Slots slots;
    for (u32 i = 0; i < 4; ++i) {
        slots[SlotFlags + i] = true;
    }
    return slots;
}

void UseFlags(Part& part) {
    part.use |= AllFlags() & ~part.def;
}

void Scan(Part& part, u32 pc, u32 word) {
    const A64::LocationDescriptor location{pc, Dynarmic::FP::FPCR{0}};
    IR::Block block{location};
    A64::TranslateSingleInstruction(block, location, word);
    Slots written;
    const auto reg = [](const IR::Inst& inst) { return static_cast<u32>(inst.GetArg(0).GetA64RegRef()); };
    const auto vec = [](const IR::Inst& inst) { return SlotQ + static_cast<u32>(inst.GetArg(0).GetA64VecRef()); };
    for (const auto& inst : block.Instructions()) {
        switch (inst.GetOpcode()) {
        case Opcode::A64GetW:
        case Opcode::A64GetX:
            if (reg(inst) != 31) {
                Use(part, reg(inst));
            }
            break;
        case Opcode::A64SetW:
        case Opcode::A64SetX:
            written[reg(inst)] = reg(inst) != 31 || written[31];
            break;
        case Opcode::A64GetSP:
            Use(part, SlotSp);
            break;
        case Opcode::A64SetSP:
            written[SlotSp] = true;
            break;
        case Opcode::A64GetS:
        case Opcode::A64GetD:
        case Opcode::A64GetQ:
            Use(part, vec(inst));
            break;
        case Opcode::A64SetS:
        case Opcode::A64SetD:
        case Opcode::A64SetQ:
            written[vec(inst)] = true;
            break;
        case Opcode::A64SetNZCV:
        case Opcode::A64SetNZCVRaw:
            written |= AllFlags();
            break;
        case Opcode::A64GetCFlag:
        case Opcode::A64GetNZCVRaw:
        case Opcode::ConditionalSelect32:
        case Opcode::ConditionalSelect64:
        case Opcode::ConditionalSelectNZCV:
            UseFlags(part);
            break;
        default:
            break;
        }
    }
    part.def |= written;
}

Body Read(const Module& module, const Program& program, const Function& function) {
    Body body;
    std::map<u32, u32> starts;
    std::vector<std::pair<u32, u32>> jumps; ///< From a part to an address
    const auto leave = [&](Part& part, s64 target) {
        if (module.InText(target) && program.Find(static_cast<u32>(target))) {
            part.end = Part::End::TailCall;
            part.callee = static_cast<u32>(target);
        } else {
            part.end = Part::End::Exit;
        }
    };
    const auto inside = [&](s64 target) {
        return std::ranges::any_of(function.blocks, [&](const Block& block) { return block.begin == target; });
    };
    for (const Block& block : function.blocks) {
        starts[block.begin] = static_cast<u32>(body.parts.size());
        body.parts.emplace_back();
        const auto to = [&](s64 address) {
            size_t self = body.parts.size() - 1;
            while (body.parts[self].away) {
                --self;
            }
            if (inside(address)) {
                jumps.emplace_back(static_cast<u32>(self), static_cast<u32>(address));
            } else { // A part of its own, so that what it reads hides nothing of the other ways
                Part away;
                away.away = true;
                leave(away, address);
                body.parts[self].next.push_back(static_cast<u32>(body.parts.size()));
                body.parts.push_back(away);
            }
        };
        bool open = true;
        for (u32 pc = block.begin; pc < block.end; pc += 4) {
            const u32 word = module.Word(pc);
            const Flow flow = DecodeFlow(word);
            Part& part = body.parts.back();
            if (flow.kind == Flow::Kind::Next) {
                if (IsAdr(word) || IsAdrp(word)) {
                    part.def[word & 31] = (word & 31) != 31 || part.def[31];
                } else {
                    Scan(part, pc, word);
                }
                continue;
            }
            if (flow.reg != 31 && flow.kind != Flow::Kind::Jump && flow.kind != Flow::Kind::Condition &&
                flow.kind != Flow::Kind::Call && flow.kind != Flow::Kind::System && flow.kind != Flow::Kind::Trap) {
                Use(part, flow.reg);
            }
            const s64 target = s64{pc} + flow.offset;
            if (flow.kind == Flow::Kind::Call || flow.kind == Flow::Kind::CallReg) {
                part.def[30] = true;
                part.at = pc;
                const bool known = flow.kind == Flow::Kind::Call && module.InText(target) &&
                                   program.Find(static_cast<u32>(target));
                part.end = known ? Part::End::Call : flow.kind == Flow::Kind::CallReg ? Part::End::CallUnknown : Part::End::Exit;
                part.callee = known ? static_cast<u32>(target) : 0;
                part.next.push_back(static_cast<u32>(body.parts.size()));
                body.parts.emplace_back();
                continue;
            }
            if (flow.kind == Flow::Kind::System) {
                part.at = pc;
                part.end = Part::End::System;
                part.next.push_back(static_cast<u32>(body.parts.size()));
                body.parts.emplace_back();
                continue;
            }
            open = false;
            switch (flow.kind) {
            case Flow::Kind::Condition:
                UseFlags(part);
                [[fallthrough]];
            case Flow::Kind::Zero:
            case Flow::Kind::Bit:
                to(target);
                to(s64{pc} + 4);
                break;
            case Flow::Kind::Jump:
                to(target);
                break;
            case Flow::Kind::Return:
                part.end = Part::End::Return;
                break;
            case Flow::Kind::JumpReg: {
                if (const auto it = function.jump_tables.find(pc); it != function.jump_tables.end()) {
                    for (const u32 address : it->second) {
                        to(address);
                    }
                }
                size_t self = body.parts.size() - 1;
                while (body.parts[self].away) {
                    --self;
                }
                body.parts[self].next.push_back(static_cast<u32>(body.parts.size()));
                Part away;
                away.end = Part::End::TailUnknown;
                away.away = true;
                body.parts.push_back(away);
                break;
            }
            default:
                part.end = Part::End::Exit;
                break;
            }
        }
        if (open) {
            to(block.end);
        }
    }
    for (const auto& [from, target] : jumps) {
        body.parts[from].next.push_back(starts.at(target));
    }
    body.first = starts.at(function.entry);
    return body;
}

Slots Range(u32 from, u32 to) {
    Slots slots;
    for (u32 i = from; i <= to; ++i) {
        slots[i] = true;
    }
    return slots;
}

} // Anonymous namespace

Slots ProgramUsage::Passed() {
    return ~(Range(9, 17) | Range(SlotQ + 16, SlotQ + 31) | AllFlags());
}

Slots ProgramUsage::PassedByJump() {
    return Passed() | Range(16, 17);
}

ProgramUsage FindUsage(const Module& module, const Program& program) {
    const Slots passed = ProgramUsage::Passed();
    const Slots all = ~Slots{};
    const Slots system = Range(0, 7);
    // What a call through a register writes, when it keeps the calling convention
    const Slots clobbered = Range(0, 18) | Range(30, 30) | Range(SlotQ, SlotQ + 7) |
                            Range(SlotQ + 16, SlotQ + 31) | AllFlags();
    ProgramUsage result;
    std::map<u32, Body> bodies;
    std::vector<bool> inside((module.text_end - module.text_begin) / 4);
    for (const Function& function : program.functions) {
        bodies.emplace(function.entry, Read(module, program, function));
        result.functions.emplace(function.entry, Usage{});
        for (const Block& block : function.blocks) {
            for (u32 pc = block.begin; pc < block.end; pc += 4) {
                inside[(pc - module.text_begin) / 4] = true;
            }
        }
    }
    for (auto& [entry, usage] : result.functions) {
        // Any function may be called through a register: its callers then read what the convention says.
        usage.returns = program.taken.contains(entry) ? passed : Slots{};
    }
    for (u32 pc = module.text_begin; pc < module.text_end; pc += 4) {
        if (inside[(pc - module.text_begin) / 4]) {
            continue;
        }
        const Flow flow = DecodeFlow(module.Word(pc));
        if (const auto it = result.functions.find(static_cast<u32>(pc + flow.offset));
            flow.HasTarget() && it != result.functions.end()) {
            it->second.returns = all;
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        const auto add = [&](Slots& to, const Slots& more) {
            if ((more & ~to).any()) {
                to |= more;
                changed = true;
            }
        };
        for (auto entry = bodies.rbegin(); entry != bodies.rend(); ++entry) {
            auto& [address, body] = *entry;
            Usage& self = result.functions.at(address);
            for (auto it = body.parts.rbegin(); it != body.parts.rend(); ++it) {
                Part& part = *it;
                Slots live;
                Slots need;
                for (const u32 next : part.next) {
                    live |= body.parts[next].live;
                    need |= body.parts[next].need;
                }
                add(self.writes, part.def);
#ifdef LICHII_RECOMPILER_TEST_STOPS
                self.leaves = true;
#endif
                const bool leaves = part.end == Part::End::Call || part.end == Part::End::TailCall
                                        ? result.functions.at(part.callee).leaves
                                        : part.end != Part::End::Next && part.end != Part::End::Return;
                if (leaves && !self.leaves) {
                    self.leaves = true;
                    changed = true;
                }
                switch (part.end) {
                case Part::End::Next:
                    break;
                case Part::End::Call: {
                    Usage& callee = result.functions.at(part.callee);
                    add(callee.returns, live);
                    add(result.after_call[part.at], live);
                    add(self.writes, callee.writes);
                    live |= callee.reads;
                    need |= callee.reads;
                    break;
                }
                case Part::End::CallUnknown:
                    add(result.after_call[part.at], live);
                    add(self.writes, all);
                    live = (live & ~clobbered) | passed;
                    need = (need & ~clobbered) | passed;
                    break;
                case Part::End::System:
                    add(result.after_call[part.at], live);
                    add(self.writes, system);
                    live |= system;
                    need |= system;
                    break;
                case Part::End::Return:
                    live = self.returns;
                    break;
                case Part::End::TailCall: {
                    Usage& callee = result.functions.at(part.callee);
                    add(callee.returns, self.returns);
                    add(self.writes, callee.writes);
                    live = callee.reads | self.returns;
                    need = callee.reads;
                    break;
                }
                case Part::End::TailUnknown:
                    add(self.writes, all);
                    live = ProgramUsage::PassedByJump() | self.returns;
                    need = ProgramUsage::PassedByJump();
                    break;
                case Part::End::Exit:
                    add(self.writes, all);
                    live = all;
                    need = all;
                    break;
                }
                add(part.live, (live & ~part.def) | part.use);
                add(part.need, (need & ~part.def) | part.use);
            }
            add(self.reads, body.parts[body.first].need);
        }
    }
    return result;
}

} // namespace Recompiler
