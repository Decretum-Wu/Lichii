// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <span>
#include "shader_recompiler/frontend/ampere/instruction.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"

namespace Shader {
class Environment;
struct HostTranslateInfo;
} // namespace Shader

namespace Shader::Ampere {

struct FragmentInputs {
    u32 texture_buffer = ~0U;
};

[[nodiscard]] std::optional<FragmentInputs> AnalyzeFragment(std::span<const Instruction> code);

[[nodiscard]] IR::Program TranslateFragment(ObjectPool<IR::Inst>& inst_pool,
                                            ObjectPool<IR::Block>& block_pool, Environment& env,
                                            const HostTranslateInfo& host_info);

} // namespace Shader::Ampere
