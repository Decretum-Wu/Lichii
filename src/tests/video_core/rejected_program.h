// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdlib>
#include <string>

#include <fmt/format.h>

#include "shader_recompiler/frontend/ampere/instruction.h"
#include "shader_recompiler/frontend/ampere/program_override.h"

namespace VideoCore::Tests {

/// NOP, EXIT
inline constexpr std::array RejectedProgram{
    Shader::Ampere::Instruction{{0x00007918, 0, 0, 0}},
    Shader::Ampere::Instruction{{0x0000794d, 0, 0x03800000, 0}},
};

/// Puts RejectedProgram in EDEN_NX2_REJECT_HASH, which is read at the first lowering in the
/// process: every test that lowers in an environment calls this first.
inline void RejectProgramByEnvironment() {
    const std::string hash =
        fmt::format("{:016x}", Shader::Ampere::NativeProgramKey(RejectedProgram));
#ifdef _WIN32
    _putenv_s("EDEN_NX2_REJECT_HASH", hash.c_str());
#else
    setenv("EDEN_NX2_REJECT_HASH", hash.c_str(), 1);
#endif
}

} // namespace VideoCore::Tests
