// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/common/common.h"
#include "audio_core/common/workbuffer_allocator.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_generator.h"
#include "audio_core/renderer/command/command_list_header.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/effect/effect_context.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/mix/mix_context.h"
#include "audio_core/renderer/mix/mix_info.h"
#include "audio_core/renderer/sink/sink_context.h"
#include "audio_core/renderer/splitter/splitter_context.h"
#include "audio_core/renderer/voice/voice_context.h"
#include "audio_core/renderer/voice/voice_info.h"
#include "audio_core/renderer/voice/voice_state.h"
#include "common/common_types.h"

namespace {

using AudioCore::AudioRendererParameterInternal;
using AudioCore::AudioRendererSystemContext;
using AudioCore::Renderer::BehaviorInfo;
using AudioCore::WorkbufferAllocator;
using AudioCore::Renderer::CommandBuffer;
using AudioCore::Renderer::CommandGenerator;
using AudioCore::Renderer::CommandListHeader;
using AudioCore::Renderer::EffectContext;
using AudioCore::Renderer::MixContext;
using AudioCore::Renderer::MixInfo;
using AudioCore::Renderer::SinkContext;
using AudioCore::Renderer::SplitterContext;
using AudioCore::Renderer::VoiceContext;
using AudioCore::Renderer::VoiceInfo;
using AudioCore::Renderer::VoiceState;

constexpr s32 MixCount{2};
constexpr u32 SplitterCount{2};

struct CommandGeneratorFixture {
    CommandGeneratorFixture() {
        behaviour.SetUserLibRevision(7);

        for (s32 i = 0; i < MixCount; i++) {
            mix_infos.emplace_back(effect_order, 0, behaviour);
            sorted.push_back(&mix_infos[i]);
        }
        mix_context.Initialize(sorted, mix_infos, MixCount, effect_order, 0, node_states,
                               node_states.size(), edge_matrix, edge_matrix.size());

        AudioRendererParameterInternal params{};
        params.splitter_infos = SplitterCount;
        params.splitter_destinations = 4;
        splitter_context.Initialize(behaviour, params, allocator);

        command_buffer.command_list = std::span<u8>{command_list};
        command_buffer.sample_count = 240;
        command_buffer.sample_rate = 48000;
        command_buffer.time_estimator = &time_estimator;
        command_buffer.memory_pool = &memory_pool;

        render_context.behavior = &behaviour;
        render_context.memory_pool_info = &memory_pool;
        render_context.depop_buffer = std::span<s32>{depop_buffer};
    }

    // Run data-source command generation for a voice with the given stored mix and
    // splitter ids. Both come from the guest's voice update parameters.
    void RunDataSource(u32 mix_id, s32 splitter_id) {
        VoiceInfo voice_info{};
        voice_info.mix_id = mix_id;
        voice_info.splitter_id = splitter_id;
        voice_info.was_playing = true;
        voice_info.channel_count = 1;
        VoiceState voice_state{};

        CommandGenerator generator{command_buffer,  list_header,    render_context,
                                   voice_context,   mix_context,    effect_context,
                                   sink_context,    splitter_context, nullptr};
        generator.GenerateDataSourceCommand(voice_info, voice_state, 0);
    }

    BehaviorInfo behaviour{};
    std::array<s32, 4> effect_order{};
    std::vector<MixInfo> mix_infos{};
    std::vector<MixInfo*> sorted{};
    std::array<u8, 16> node_states{};
    std::array<u8, 16> edge_matrix{};
    MixContext mix_context{};
    std::array<u8, 0x2000> workbuffer{};
    WorkbufferAllocator allocator{workbuffer, workbuffer.size()};
    SplitterContext splitter_context{};
    std::array<u8, 0x1000> command_list{};
    AudioCore::Renderer::CommandProcessingTimeEstimatorVersion1 time_estimator{240, 2};
    CommandBuffer command_buffer{};
    CommandListHeader list_header{};
    std::array<s32, 0x40> depop_buffer{};
    AudioRendererSystemContext render_context{};
    AudioCore::Renderer::MemoryPoolInfo memory_pool{};
    VoiceContext voice_context{};
    EffectContext effect_context{};
    SinkContext sink_context{};
};

} // namespace

TEST_CASE("Data-source commands reject an out-of-range stored mix id",
          "[audio][renderer][command]") {
    CommandGeneratorFixture fixture;

    // One past the end of the context's mix array; must not index it.
    fixture.RunDataSource(MixCount, AudioCore::UnusedSplitterId);

    // The unused sentinel skips mix routing entirely.
    fixture.RunDataSource(AudioCore::UnusedMixId, AudioCore::UnusedSplitterId);

    // In-range ids still generate.
    fixture.RunDataSource(0, AudioCore::UnusedSplitterId);
    fixture.RunDataSource(MixCount - 1, AudioCore::UnusedSplitterId);
}

TEST_CASE("Data-source commands reject an out-of-range stored splitter id",
          "[audio][renderer][command]") {
    CommandGeneratorFixture fixture;

    // Far past the end of the context's splitter array; must not index it. A near-miss
    // id stays inside the renderer workbuffer, so a large id proves the missing check.
    fixture.RunDataSource(AudioCore::UnusedMixId, 0x1000000);

    // In-range ids still generate.
    fixture.RunDataSource(AudioCore::UnusedMixId, 0);
}
