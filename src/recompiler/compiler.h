// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <map>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "recompiler/program.h"
#include "recompiler/usage.h"

namespace Recompiler {

struct CompileResult {
    std::vector<u8> object; ///< Functions are named f_<offset in hex>; `guest_base` is the module's base
    std::string error;
    std::vector<u32> unstarted; ///< Functions whose first instruction is left to emulation
    std::vector<std::pair<u32, u32>> resumes; ///< Places a function can go on from, and the function
    std::map<std::string, u32> emulated; ///< Instructions left to emulation, by what they need
};

/// Builds functions of a program for this PC as one unit.
CompileResult Compile(const Module& module, const Program& program, const ProgramUsage& usage,
                      std::span<const Function* const> functions, bool print = false);

} // namespace Recompiler
