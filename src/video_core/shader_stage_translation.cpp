// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/logging.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/direct_fragment.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "video_core/shader_jobs.h"
#include "video_core/shader_stage_translation.h"

namespace VideoCommon {

Shader::IR::Program TranslateGraphicsStage(ShaderPools& pools, Shader::Environment& env,
                                          u32 cfg_offset, bool exits_to_dispatcher,
                                          const Shader::HostTranslateInfo& host_info) {
    if (!env.DirectFragment().empty()) {
        try {
            return Shader::Ampere::TranslateFragment(pools.inst, pools.block, env, host_info);
        } catch (const Shader::Exception& error) {
            LOG_WARNING(Shader, "Ampere IR: retrying fragment via Maxwell: {}", error.what());
        }
    }
    Shader::Maxwell::Flow::CFG cfg{env, pools.flow_block, cfg_offset, exits_to_dispatcher};
    return Shader::Maxwell::TranslateProgram(pools.inst, pools.block, env, cfg, host_info);
}

Shader::IR::Program StageTranslation::Take() {
    if (exception) {
        std::rethrow_exception(exception);
    }
    if (!program) {
        throw Shader::RuntimeError("Stage translation cancelled by a shutdown");
    }
    return std::move(*program);
}

void TranslateStages(ShaderJobScheduler& jobs, std::span<StageTranslation> stages,
                     const Shader::HostTranslateInfo& host_info) {
    ParallelFor(jobs, stages.size(), [&](size_t index) {
        StageTranslation& stage = stages[index];
        const auto begin = std::chrono::steady_clock::now();
        try {
            stage.program = TranslateGraphicsStage(*stage.pools, *stage.env, stage.cfg_offset,
                                                   stage.exits_to_dispatcher, host_info);
        } catch (...) {
            stage.exception = std::current_exception();
        }
        stage.time = std::chrono::steady_clock::now() - begin;
    });
}

} // namespace VideoCommon
