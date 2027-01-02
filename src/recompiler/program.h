// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <map>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace Recompiler {

/// A program module (an NSO or NRO) as the guest maps it. All addresses in this library are offsets
/// from the module's base, so nothing made from them depends on where a module is.
struct Module {
    std::string name;
    std::span<const u8> image; ///< From the base: the text, then the read-only and other data
    u32 text_begin{};
    u32 text_end{};
    u64 link_base{}; ///< What addresses in its data count from: 0 but for a fixed program
    std::vector<u32> entries;   ///< Code addresses the module's tables name
    std::vector<u32> functions; ///< Function starts of its unwind table, sorted

    u32 Word(u32 offset) const;
    bool InText(s64 offset) const {
        return offset >= text_begin && offset < text_end && (offset & 3) == 0;
    }
};

struct Block {
    u32 begin{};
    u32 end{}; ///< After its last instruction
};

struct Function {
    u32 entry{};
    std::vector<Block> blocks;                  ///< By address
    std::map<u32, std::vector<u32>> jump_tables; ///< A BR's address and the places it goes to
    u32 open_jumps{};                            ///< BRs whose places were not found

    u32 Instructions() const;
};

struct Program {
    std::vector<Function> functions; ///< By entry
    std::set<u32> taken; ///< Starts something may keep as an address: others are only called directly
    u32 too_large{};     ///< Functions left out

    const Function* Find(u32 entry) const;
};

/// Adds the entries and functions a Switch module's own tables name: its relocations, symbols and unwind
/// table.
void ReadTables(Module& module);

/// Finds the functions of a module from its tables, its calls and the code they lead to. A start that
/// is none only splits a function in two: the parts go on to each other, so the code stays right.
Program FindFunctions(const Module& module);

} // namespace Recompiler
