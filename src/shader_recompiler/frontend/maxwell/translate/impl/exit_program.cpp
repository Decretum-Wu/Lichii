// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/common_types.h"
#include "shader_recompiler/frontend/maxwell/translate/impl/impl.h"

namespace Shader::Maxwell {
void TranslatorVisitor::ExitFragment() {
    const ProgramHeader sph{env.SPH()};
    IR::Reg src_reg{IR::Reg::R0};
    for (u32 render_target = 0; render_target < 8; ++render_target) {
        if (!sph.ps.HasOutputComponents(render_target)) {
            continue;
        }
        const std::array<bool, 4> mask{sph.ps.EnabledOutputComponents(render_target)};
        for (u32 component = 0; component < 4; ++component) {
            if (!mask[component]) {
                ++src_reg;
                continue;
            }
            ir.SetFragColor(render_target, component, F(src_reg));
            ++src_reg;
        }
    }
    if (sph.ps.omap.sample_mask != 0) {
        ir.SetSampleMask(X(src_reg));
    }
    if (sph.ps.omap.depth != 0) {
        ir.SetFragDepth(F(src_reg + 1));
    }
}

void TranslatorVisitor::EXIT(u64) {
    switch (env.ShaderStage()) {
    case Stage::Fragment:
        ExitFragment();
        break;
    default:
        break;
    }
}

} // namespace Shader::Maxwell
