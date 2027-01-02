// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later


#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <string>

#include <fmt/format.h>

#include "shader_recompiler/vtx/backend/spirv/emit_spirv.h"
#include "video_core/renderer_vulkan/nvn/nvn_draw.h"

namespace Vulkan::Nvn {

void DrawContext::DrawMeshTasks(const VC::DrawMeshTasksPayload& p) {
    if (p.indirect != 0) {
        return DrawMeshTasksIndirect(p);
    }
    if (p.dims == 3) {
        const std::array<u32, 3> dims{p.x, p.y, p.z};
        if (dims != mesh_dims) {
            mesh_dims = dims;
            ++mesh_draw_gen;
        }
    }
    if (mesh_first != p.first) {
        mesh_first = p.first;
        ++mesh_draw_gen;
    }
    if (p.x == 0 || p.y == 0 || p.z == 0) {
        ++counters.draws_skipped;
        return;
    }
    const u64 groups_xy = u64{p.x} * p.y;
    const u64 groups = groups_xy > (std::numeric_limits<u32>::max)() / p.z
                           ? u64{1} << 32
                           : groups_xy * p.z;
    if (!host->HostBeginRenderCondition()) {
        return;
    }
    PreparedDraw prepared;
    HostIndex host_index;
    dbg_call = {static_cast<u32>(groups), 1, p.first, false};
    if (impl.debug_capture) [[unlikely]] {
        capture_call = {.mode = MESH_DRAW_MODE,
                        .mesh = true,
                        .first = p.first,
                        .count = static_cast<u32>((std::min<u64>)(groups, ~u32{0})),
                        .mesh_groups = {p.x, p.y, p.z},
                        .mesh_dims = p.dims};
    }
    if (impl.gpu_profiler) {
        prof_units = groups;
    }
    if (PrepareDraw(MESH_DRAW_MODE, 0, nullptr, prepared, host_index)) {
        if (prepared.pipeline->mesh_emulation) {
            EmulateMeshTasks(static_cast<u32>((std::min<u64>)(groups, ~u32{0})), std::nullopt);
            host->HostEndRenderCondition();
            return;
        }
        const VkPhysicalDeviceMeshShaderPropertiesEXT& limits = impl.device.MeshShaderProperties();
        const bool task = prepared.pipeline->stages[STAGE_TASK].present;
        const u32 limit = task ? (std::min)(limits.maxTaskWorkGroupCount[0],
                                            limits.maxTaskWorkGroupTotalCount)
                               : (std::min)(limits.maxMeshWorkGroupCount[0],
                                            limits.maxMeshWorkGroupTotalCount);
        if (groups > limit) {
            ++counters.draws_skipped;
            host->HostUnsupported("DrawMeshTasks",
                                  fmt::format("{} {} workgroups exceed the device's {}", groups,
                                              task ? "task" : "mesh", limit));
        } else {
            host->HostCmd().DrawMeshTasksEXT(static_cast<u32>(groups), 1, 1);
            impl.stats.mesh_task_draws.fetch_add(1, std::memory_order_relaxed);
        }
    }
    host->HostEndRenderCondition();
}

void DrawContext::EmulateMeshTasks(
    std::optional<u32> groups, const std::optional<MeshEmulationDraw::Indirect>& indirect) {
    using VtxShader::Backend::SPIRV::RESCALING_LAYOUT_DOWN_FACTOR_OFFSET;
    using VtxShader::Backend::SPIRV::RESCALING_LAYOUT_WORDS_OFFSET;
    MeshEmulation* const emulator = impl.MeshEmulator();
    if (emulator == nullptr) {
        ++counters.draws_skipped;
        return;
    }
    MeshEmulationDraw draw;
    draw.pipeline = emulated_pipeline;
    draw.indirect = indirect;
    draw.condition = host->HostConditionPredicate();
    draw.set = draw.pipeline->set_layout != VK_NULL_HANDLE ? bound_main_set : VK_NULL_HANDLE;
    const VC::DescriptorLayout& descriptors = draw.pipeline->descriptors;
    draw.bindless_set = descriptors.uses_bindless_table ? bindless.set : VK_NULL_HANDLE;
    if (descriptors.UsesPushConstants()) {
        u8* const bytes = reinterpret_cast<u8*>(draw.push_constants.data());
        const auto words = draw_plan.rescale_words.Get();
        std::memcpy(bytes + RESCALING_LAYOUT_WORDS_OFFSET, words.data(), sizeof(words));
        const f32 down_factor = targets_scaled ? target_scale.DownFactor() : 1.0f;
        std::memcpy(bytes + RESCALING_LAYOUT_DOWN_FACTOR_OFFSET, &down_factor, sizeof(down_factor));
        if (descriptors.uses_render_area) {
            const std::array<f32, 4> area{static_cast<f32>(framebuffer_extent.width),
                                          static_cast<f32>(framebuffer_extent.height), 0.0f, 0.0f};
            std::memcpy(bytes + VtxShader::Backend::SPIRV::RENDERAREA_LAYOUT_OFFSET, area.data(),
                        sizeof(area));
        }
    }
    try {
        for (u32 attempt = 0; attempt < 2; ++attempt) {
            InFlight& flight = host->HostFlight();
            if (!emulation_arena || emulation_arena_seq != flight.seq || attempt != 0) {
                emulation_arena = emulator->AcquireArena();
                emulation_arena_seq = flight.seq;
                flight.keepalive.push_back(emulation_arena);
            }
            draw.arena = emulation_arena;
            if (emulator->Place(*emulation_arena, groups, draw)) {
                emulator->BindAndDraw(host->HostCmd(), draw);
                emulated_draws.push_back(std::move(draw));
                if (mesh_passes.size() > 1024) {
                    mesh_passes.clear();
                }
                mesh_passes[pass_views_hash] = impl.stats.presents.load(std::memory_order_relaxed);
                impl.stats.mesh_task_draws.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    } catch (const vk::Exception& exception) {
        emulation_arena.reset();
        host->HostFailed("DrawMeshTasks", fmt::format("emulation buffers: {}", exception.what()));
    }
    ++counters.draws_skipped;
}

void DrawContext::RecordEmulatedMeshes() {
    pass_split = false;
    if (emulated_draws.empty()) {
        return;
    }
    host->HostRecordEarlier([this](vk::CommandBuffer cmd) {
        impl.mesh_emulation->Record(cmd, emulated_draws, impl.mesh_indirect.get());
    });
    emulated_draws.clear();
}

}
