// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/common/common.h"
#include "audio_core/common/workbuffer_allocator.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/behavior/info_updater.h"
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
#include "audio_core/renderer/splitter/splitter_destinations_data.h"
#include "audio_core/renderer/splitter/splitter_info.h"
#include "audio_core/renderer/voice/voice_context.h"
#include "audio_core/renderer/voice/voice_info.h"
#include "audio_core/renderer/voice/voice_state.h"
#include "common/common_types.h"

namespace {

using AudioCore::AudioRendererParameterInternal;
using AudioCore::AudioRendererSystemContext;
using AudioCore::WorkbufferAllocator;
using AudioCore::Renderer::BehaviorInfo;
using AudioCore::Renderer::CommandBuffer;
using AudioCore::Renderer::CommandGenerator;
using AudioCore::Renderer::CommandListHeader;
using AudioCore::Renderer::EffectContext;
using AudioCore::Renderer::InfoUpdater;
using AudioCore::Renderer::MixContext;
using AudioCore::Renderer::MixInfo;
using AudioCore::Renderer::SinkContext;
using AudioCore::Renderer::SplitterContext;
using AudioCore::Renderer::SplitterDestinationData;
using AudioCore::Renderer::SplitterInfo;
using AudioCore::Renderer::VoiceContext;
using AudioCore::Renderer::VoiceInfo;
using AudioCore::Renderer::VoiceState;

constexpr s32 MixCount{2};
constexpr u64 UpdateHeaderSize{0x40};
constexpr u64 SplitterHeaderSize{0x20};
constexpr u64 InfoRecordSize{sizeof(SplitterInfo::InParameter)};
constexpr u64 DestIdListSize{4 * sizeof(s32)};
constexpr u64 DataRecordSize{sizeof(SplitterDestinationData::InParameter)};

struct NegativeDestMixFixture {
    NegativeDestMixFixture() {
        behaviour.SetUserLibRevision(7);

        for (s32 i = 0; i < MixCount; i++) {
            mix_infos.emplace_back(effect_order, 0, behaviour);
            sorted.push_back(&mix_infos[i]);
        }
        mix_context.Initialize(sorted, mix_infos, MixCount, effect_order, 0, node_states,
                               node_states.size(), edge_matrix, edge_matrix.size());

        AudioRendererParameterInternal params{};
        params.splitter_infos = 1;
        params.splitter_destinations = 1;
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

    // Configure splitter 0's destination 0 with the given destination mix id, exactly
    // as a guest's splitter update would. The id is stored unchecked by design.
    Result ConfigureDestination(const s32 dest_mix_id) {
        std::vector<u8> input(UpdateHeaderSize + SplitterHeaderSize + InfoRecordSize +
                                  DestIdListSize + DataRecordSize,
                              0);
        std::vector<u8> output(UpdateHeaderSize, 0);

        const auto write_u32{[&input](const u64 offset, const u32 value) {
            std::memcpy(input.data() + offset, &value, sizeof(value));
        }};
        write_u32(0x00, 7);
        write_u32(0x24, static_cast<u32>(input.size() - UpdateHeaderSize));
        write_u32(0x3C, UpdateHeaderSize);

        u8* section{input.data() + UpdateHeaderSize};
        const u32 header_magic{AudioCore::GetSplitterInParamHeaderMagic()};
        std::memcpy(section + 0x00, &header_magic, sizeof(header_magic));
        const s32 one{1};
        std::memcpy(section + 0x04, &one, sizeof(one));  // info_count
        std::memcpy(section + 0x08, &one, sizeof(one));  // destination_count

        auto* info{reinterpret_cast<SplitterInfo::InParameter*>(section + SplitterHeaderSize)};
        info->magic = AudioCore::GetSplitterInfoMagic();
        info->id = 0;
        info->sample_rate = 48000;
        info->destination_count = 1;

        const u32 dest_id{0};
        std::memcpy(section + SplitterHeaderSize + InfoRecordSize, &dest_id, sizeof(dest_id));

        auto* record{reinterpret_cast<SplitterDestinationData::InParameter*>(
            section + SplitterHeaderSize + InfoRecordSize + DestIdListSize)};
        record->magic = AudioCore::GetSplitterSendDataMagic();
        record->id = 0;
        record->mix_volumes.fill(1.0f);
        record->mix_id = dest_mix_id;
        record->in_use = true;

        InfoUpdater updater{input, output, nullptr, behaviour};
        return updater.UpdateSplitterInfo(splitter_context);
    }

    // Run data-source command generation for a voice routed to splitter 0.
    void RunDataSource() {
        VoiceInfo voice_info{};
        voice_info.mix_id = AudioCore::UnusedMixId;
        voice_info.splitter_id = 0;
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

TEST_CASE("Data-source commands skip a far-negative stored destination mix id",
          "[audio][renderer][command]") {
    NegativeDestMixFixture fixture;
    REQUIRE(fixture.ConfigureDestination(-0x4000000).IsSuccess());

    // A far-negative id passes a bare `mix_id < count` check; dereferencing it as a
    // mix index reads unmapped memory. It must not index the mix array at all.
    fixture.RunDataSource();
}

TEST_CASE("Data-source commands skip a near-negative stored destination mix id",
          "[audio][renderer][command]") {
    NegativeDestMixFixture fixture;
    REQUIRE(fixture.ConfigureDestination(-2).IsSuccess());
    fixture.RunDataSource();
}

TEST_CASE("Data-source commands skip a far out-of-range stored destination mix id",
          "[audio][renderer][command]") {
    NegativeDestMixFixture fixture;
    REQUIRE(fixture.ConfigureDestination(0x1000000).IsSuccess());
    fixture.RunDataSource();
}

TEST_CASE("Data-source commands still route an in-range stored destination mix id",
          "[audio][renderer][command]") {
    NegativeDestMixFixture fixture;
    REQUIRE(fixture.ConfigureDestination(MixCount - 1).IsSuccess());
    fixture.RunDataSource();
    REQUIRE(fixture.ConfigureDestination(0).IsSuccess());
    fixture.RunDataSource();
}
