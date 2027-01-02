// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <bitset>
#include <map>
#include <optional>

#include "common/common_types.h"
#include "recompiler/program.h"

namespace Recompiler {

/// The registers built code keeps: X0 to X30 and SP, Q0 to Q31, and N, Z, C, V.
constexpr u32 SlotSp = 31;
constexpr u32 SlotQ = 32;
constexpr u32 SlotFlags = 64;
using Slots = std::bitset<SlotFlags + 4>;

/// What a function and the code it calls do with the registers.
struct Usage {
    Slots reads;   ///< May be read before they are written
    Slots writes;  ///< May be written
    Slots returns; ///< A caller may read them after it returns
    bool leaves{}; ///< It may stop on the way other than by being halted
};

struct ProgramUsage {
    std::map<u32, Usage> functions;
    std::map<u32, Slots> after_call; ///< By a call's address: what may be read after it

    /// What a call through a register may read and write, and its caller may read after it, as the
    /// calling convention says: no one reads X9 to X17, V16 to V31 and the flags across a call.
    static Slots Passed();
    /// The same for a jump through a register: a library's call stubs use X16 and X17 to tell the loader
    /// which function they want.
    static Slots PassedByJump();
};

ProgramUsage FindUsage(const Module& module, const Program& program);

} // namespace Recompiler
