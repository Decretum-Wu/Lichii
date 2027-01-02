// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>

#include "common/common_types.h"

namespace Recompiler {

struct GuestState;
/// `resume` is 0 to start the function, and 1 to go on at `pc`, a place where it left before.
using Code = __attribute__((sysv_abi)) void (*)(GuestState*, u32 resume);

/// What built code and the host share. A built function takes the registers from here and leaves them
/// here; `pc` says where the guest goes on when it returns.
struct GuestState {
    std::array<u64, 32> x; ///< 31 is SP
    alignas(16) std::array<std::array<u64, 2>, 32> q;
    u64 pc;
    std::array<u8, 4> nzcv; ///< 0 or 1 each
    u32 halt;               ///< Not 0: return at the next jump backwards
    u32 system_call;        ///< Not 0: 1 more than the number of the call the guest makes before `pc`
    u64 memory;             ///< Host address of guest address 0
    u64 code_begin;         ///< Guest address of the first entry of `code`
    u64 code_count;
    const Code* code;       ///< By instruction. Where no function starts: one that returns at once
    u64 exclusive_address;
    alignas(16) std::array<u64, 2> exclusive_value;
    u64 tpidr;
    u64 tpidrro;
    u32 fpcr;
    u32 fpsr;
};

} // namespace Recompiler
