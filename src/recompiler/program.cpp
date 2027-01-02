// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 NotRexed and the Hookshot contributors
// SPDX-FileCopyrightText: Copyright 2026 the Longshot contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// What makes a jump table, and which searches find its address and its base, is after Longshot's
// builder/crates/cfg/src/table.rs (d5483ea70c).

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <set>
#include <unordered_set>

#include "recompiler/a64_flow.h"
#include "recompiler/program.h"

namespace Recompiler {
namespace {

constexpr u32 MaxInstructions = 0x10000;
constexpr u32 Window = 32;
constexpr u32 MaxTableEntries = 2048;

/// Whether an instruction that is no branch writes a general register. Loads, stores and data
/// processing differ in which fields name one; a load pair writes two.
bool Writes(u32 word, u32 reg) {
    if (reg == 31) {
        return false;
    }
    const u32 rd = word & 31;
    const u32 rn = (word >> 5) & 31;
    const u32 group = (word >> 25) & 15;
    if (group == 8 || group == 9 || group == 5 || group == 13) {
        return rd == reg;
    }
    if ((group & 5) == 4) { // Loads and stores
        const bool vector = ((word >> 26) & 1) != 0;
        const bool pair = (word & 0x3A000000) == 0x28000000;
        const bool indexed = pair ? (word & 0x00800000) != 0
                                  : (word & 0x3B200400) == 0x38000400;
        if (indexed && rn == reg) {
            return true;
        }
        if (vector) {
            return (word & 0x3B000000) == 0x08000000 ? rn == reg : false;
        }
        if (pair) {
            return (word & 0x00400000) != 0 && (rd == reg || ((word >> 10) & 31) == reg);
        }
        if (IsLoadLiteral(word)) {
            return rd == reg;
        }
        if ((word & 0x3F000000) == 0x08000000) { // Exclusives
            return rd == reg || ((word >> 16) & 31) == reg || ((word >> 10) & 31) == reg;
        }
        const bool atomic = (word & 0x3B200C00) == 0x38200000;
        return (atomic || ((word >> 22) & 3) != 0) && rd == reg;
    }
    if ((word & 0xFFF00000) == 0xD5300000) { // MRS
        return rd == reg;
    }
    if ((word & 0x5F20FC00) == 0x1E200000 || (word & 0xBFE0FC00) == 0x0E003C00 ||
        (word & 0xBFE0FC00) == 0x0E002C00) { // FMOV, FCVT* to general, UMOV, SMOV
        return rd == reg;
    }
    return false;
}

struct TableJump {
    u32 table{};
    u32 base{};
    u32 entry_size{};
    bool is_signed{};
    u32 shift{};
    std::optional<u32> count;
};

class Finder {
public:
    explicit Finder(const Module& module_) : module{module_} {}

    Program Run() {
        for (const u32 entry : module.entries) {
            Add(entry);
        }
        for (const u32 entry : module.functions) {
            Add(entry);
        }
        for (u32 pc = module.text_begin; pc < module.text_end; pc += 4) {
            const Flow flow = DecodeFlow(module.Word(pc));
            if (flow.kind == Flow::Kind::Call) {
                Add(s64{pc} + flow.offset);
            }
        }
        Program program;
        std::vector<bool> covered((module.text_end - module.text_begin) / 4);
        const auto walk_all = [&](const std::set<u32>& list) {
            for (const u32 entry : list) {
                if (auto function = Walk(entry)) {
                    for (const Block& block : function->blocks) {
                        for (u32 pc = block.begin; pc < block.end; pc += 4) {
                            covered[(pc - module.text_begin) / 4] = true;
                        }
                    }
                    program.functions.push_back(std::move(*function));
                } else {
                    ++program.too_large;
                }
            }
        };
        const std::set<u32> first = entries;
        walk_all(first);
        // Functions that only their address names, in code nothing else leads to.
        std::set<u32> second;
        std::vector<u32> named;
        std::array<s64, 32> pages;
        pages.fill(-1);
        for (u32 pc = module.text_begin; pc < module.text_end; pc += 4) {
            const u32 word = module.Word(pc);
            s64 target = -1;
            if (IsAdr(word)) {
                target = AdrTarget(word, pc);
            } else if (IsAdrp(word)) {
                pages[word & 31] = AdrTarget(word, pc);
            } else if (IsAddLow(word) && pages[(word >> 5) & 31] >= 0) {
                target = pages[(word >> 5) & 31] + ((word >> 10) & 0xFFF);
            }
            if (module.InText(target)) {
                named.push_back(static_cast<u32>(target));
            }
            if (module.InText(target) && !covered[(target - module.text_begin) / 4] &&
                DecodeFlow(module.Word(static_cast<u32>(target))).kind != Flow::Kind::Trap) {
                second.insert(static_cast<u32>(target));
            }
        }
        entries.insert(second.begin(), second.end());
        program.taken.insert(module.entries.begin(), module.entries.end());
        for (const u32 target : named) {
            if (entries.contains(target)) {
                program.taken.insert(target);
            }
        }
        for (u64 at = 0; at + 8 <= module.image.size(); at += 8) {
            if (at >= module.text_begin && at < module.text_end) {
                continue;
            }
            u64 value{};
            std::memcpy(&value, module.image.data() + at, sizeof(value));
            value -= module.link_base;
            if (value < module.text_end && entries.contains(static_cast<u32>(value))) {
                program.taken.insert(static_cast<u32>(value));
            }
        }
        walk_all(second);
        std::ranges::sort(program.functions, {}, &Function::entry);
        return program;
    }

private:
    void Add(s64 entry) {
        if (module.InText(entry)) {
            entries.insert(static_cast<u32>(entry));
        }
    }

    u32 Limit(u32 entry) const {
        const auto next = entries.upper_bound(entry);
        return next == entries.end() ? module.text_end : *next;
    }

    std::optional<Function> Walk(u32 entry) {
        Function function;
        function.entry = entry;
        std::set<u32> starts{entry};
        std::set<u32> seen;
        std::vector<u32> todo{entry};
        std::vector<u32> jumps;
        const auto go = [&](s64 target) {
            if (!module.InText(target)) {
                return;
            }
            const u32 to = static_cast<u32>(target);
            if (to != entry && entries.contains(to)) {
                return; // Another function: a tail call
            }
            starts.insert(to);
            if (!seen.contains(to)) {
                todo.push_back(to);
            }
        };
        while (true) {
            while (!todo.empty()) {
                u32 pc = todo.back();
                todo.pop_back();
                while (module.InText(pc) && seen.insert(pc).second) {
                    if (seen.size() > MaxInstructions) {
                        return std::nullopt;
                    }
                    const Flow flow = DecodeFlow(module.Word(pc));
                    if (flow.HasTarget() && flow.kind != Flow::Kind::Call) {
                        go(s64{pc} + flow.offset);
                    }
                    if (flow.kind == Flow::Kind::JumpReg) {
                        jumps.push_back(pc);
                    }
                    if (!flow.FallsThrough()) {
                        break;
                    }
                    if (flow.EndsBlock()) {
                        go(s64{pc} + 4);
                        break;
                    }
                    pc += 4;
                    if (pc != entry && entries.contains(pc)) {
                        break;
                    }
                }
            }
            if (jumps.empty()) {
                break;
            }
            const u32 jump = jumps.back();
            jumps.pop_back();
            auto targets = JumpTargets(entry, jump, seen);
            if (targets.empty()) {
                ++function.open_jumps;
                continue;
            }
            for (const u32 target : targets) {
                go(target);
            }
            function.jump_tables.emplace(jump, std::move(targets));
        }

        for (auto it = seen.begin(); it != seen.end();) {
            Block block{.begin = *it};
            u32 pc = *it;
            while (true) {
                const bool ends = DecodeFlow(module.Word(pc)).EndsBlock();
                ++it;
                pc += 4;
                if (ends || it == seen.end() || *it != pc || starts.contains(pc)) {
                    break;
                }
            }
            block.end = pc;
            function.blocks.push_back(block);
        }
        return function;
    }

    /// The one constant a register holds at `pc`: made in the code before it, or, when nothing there
    /// writes it, by all of the function's writes of it that make an address.
    std::optional<s64> Constant(u32 pc, u32 reg, const std::set<u32>& seen, unsigned depth = 0) {
        if (depth > 4) {
            return std::nullopt;
        }
        for (u32 at = pc; at >= module.text_begin + 4;) {
            at -= 4;
            if (!seen.contains(at)) {
                break;
            }
            const u32 word = module.Word(at);
            if (const Flow flow = DecodeFlow(word); !flow.FallsThrough()) {
                break;
            } else if ((flow.kind == Flow::Kind::Call || flow.kind == Flow::Kind::CallReg) &&
                       reg <= 18) {
                return std::nullopt;
            }
            if (Writes(word, reg)) {
                return Made(at, word, seen, depth);
            }
        }
        std::optional<s64> found;
        for (const u32 at : seen) {
            const u32 word = module.Word(at);
            if (DecodeFlow(word).kind != Flow::Kind::Next || !Writes(word, reg)) {
                continue;
            }
            const auto value = Made(at, word, seen, depth + 1);
            if (value && found && *found != *value) {
                return std::nullopt;
            }
            if (value) {
                found = value;
            }
        }
        return found;
    }

    std::optional<s64> Made(u32 at, u32 word, const std::set<u32>& seen, unsigned depth) {
        if (IsAdr(word) || IsAdrp(word)) {
            return AdrTarget(word, at);
        }
        if (IsAddLow(word)) {
            if (const auto base = Constant(at, (word >> 5) & 31, seen, depth + 1)) {
                return *base + ((word >> 10) & 0xFFF);
            }
        }
        if ((word & 0xFFE0FFE0) == 0xAA0003E0) {
            return Constant(at, (word >> 16) & 31, seen, depth + 1);
        }
        return std::nullopt;
    }

    /// The place the last write of `reg` before `pc` is at, in the straight line before it.
    std::optional<u32> LastWrite(u32 pc, u32 reg, const std::set<u32>& seen) const {
        for (u32 i = 1; i <= Window && pc >= module.text_begin + 4 * i; ++i) {
            const u32 at = pc - 4 * i;
            const u32 word = module.Word(at);
            const Flow flow = DecodeFlow(word);
            if (!seen.contains(at) || !flow.FallsThrough() || flow.kind == Flow::Kind::Call ||
                flow.kind == Flow::Kind::CallReg) {
                return std::nullopt;
            }
            if (flow.kind == Flow::Kind::Next && Writes(word, reg)) {
                return at;
            }
        }
        return std::nullopt;
    }

    /// The range check of an index before `pc`: CMP with a number and B.HI or B.HS past the table.
    std::optional<u32> Bound(u32 pc, u32 index, const std::set<u32>& seen) const {
        std::optional<u32> limit;
        for (u32 i = 1; i <= Window && pc >= module.text_begin + 4 * i; ++i) {
            const u32 at = pc - 4 * i;
            const u32 word = module.Word(at);
            const Flow flow = DecodeFlow(word);
            if (!seen.contains(at) || !flow.FallsThrough()) {
                return std::nullopt;
            }
            if (flow.kind == Flow::Kind::Condition) {
                const u32 condition = word & 15;
                limit = condition == 8 ? std::optional{1u} : condition == 2 ? std::optional{0u}
                                                                            : std::nullopt;
            } else if ((word & 0x7F80001F) == 0x7100001F && ((word >> 5) & 31) == index) {
                if (!limit) {
                    return std::nullopt;
                }
                const u32 number = ((word >> 10) & 0xFFF) << ((word >> 22) & 1 ? 12 : 0);
                return number + *limit;
            } else if (flow.kind == Flow::Kind::Next && Writes(word, index)) {
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    std::vector<u32> JumpTargets(u32 entry, u32 jump, const std::set<u32>& seen) {
        const u32 reg = (module.Word(jump) >> 5) & 31;
        const auto add_at = LastWrite(jump, reg, seen);
        if (!add_at) {
            return {};
        }
        const u32 add = module.Word(*add_at);
        u32 entry_shift{};
        u32 extended{};
        if ((add & 0xFFE00000) == 0x8B000000) { // ADD (shifted register), LSL
            entry_shift = (add >> 10) & 63;
        } else if ((add & 0xFFE00000) == 0x8B200000) { // ADD (extended register)
            entry_shift = (add >> 10) & 7;
            const u32 option = (add >> 13) & 7;
            extended = option >= 4 && option < 7 ? 1u << (option - 4) : 0;
        } else {
            return {};
        }
        const auto is_load = [](u32 word) {
            return (word & 0x3F200C00) == 0x38200800 && ((word >> 22) & 3) != 0;
        };
        const auto with = [&](u32 load_reg, u32 base_reg) -> std::vector<u32> {
            const auto load_at = LastWrite(*add_at, load_reg, seen);
            if (!load_at || !is_load(module.Word(*load_at))) {
                return {};
            }
            const u32 load = module.Word(*load_at);
            const auto base = Constant(*add_at, base_reg, seen);
            const auto table = Constant(*load_at, (load >> 5) & 31, seen);
            if (!base || !table) {
                return {};
            }
            TableJump found{.table = static_cast<u32>(*table),
                            .base = static_cast<u32>(*base),
                            .entry_size = 1u << (load >> 30),
                            .is_signed = ((load >> 23) & 1) != 0 || extended == 1u << (load >> 30),
                            .shift = entry_shift,
                            .count = Bound(*load_at, (load >> 16) & 31, seen)};
            return Read(entry, found);
        };
        const u32 rn = (add >> 5) & 31;
        const u32 rm = (add >> 16) & 31;
        auto targets = with(rm, rn);
        if (targets.empty() && entry_shift == 0) {
            targets = with(rn, rm);
        }
        return targets;
    }

    /// A table's places. Without a range check it is read until one is outside the function: the jump
    /// compares the place itself, so places that it never goes to do no harm.
    std::vector<u32> Read(u32 entry, const TableJump& jump) const {
        const u32 limit = Limit(entry);
        std::vector<u32> targets;
        const u32 count = std::min(jump.count.value_or(MaxTableEntries), MaxTableEntries);
        for (u32 i = 0; i < count; ++i) {
            const u64 at = u64{jump.table} + u64{i} * jump.entry_size;
            if (at + jump.entry_size > module.image.size()) {
                break;
            }
            u64 value{};
            std::memcpy(&value, module.image.data() + at, jump.entry_size);
            s64 distance = static_cast<s64>(value);
            if (jump.is_signed && jump.entry_size < 8) {
                distance = SignExtend(value, jump.entry_size * 8);
            }
            const s64 target = s64{jump.base} + distance * (s64{1} << jump.shift);
            if (!module.InText(target) || target < entry || target >= limit) {
                if (jump.count) {
                    continue;
                }
                break;
            }
            targets.push_back(static_cast<u32>(target));
        }
        std::ranges::sort(targets);
        const auto repeated = std::ranges::unique(targets);
        targets.erase(repeated.begin(), repeated.end());
        return targets;
    }

    const Module& module;
    std::set<u32> entries;
};

} // Anonymous namespace

u32 Module::Word(u32 offset) const {
    u32 word{};
    if (offset + 4 <= image.size()) {
        std::memcpy(&word, image.data() + offset, sizeof(word));
    }
    return word;
}

u32 Function::Instructions() const {
    u32 count{};
    for (const Block& block : blocks) {
        count += (block.end - block.begin) / 4;
    }
    return count;
}

const Function* Program::Find(u32 entry) const {
    const auto it = std::ranges::lower_bound(functions, entry, {}, &Function::entry);
    return it != functions.end() && it->entry == entry ? &*it : nullptr;
}

Program FindFunctions(const Module& module) {
    return Finder{module}.Run();
}

} // namespace Recompiler
