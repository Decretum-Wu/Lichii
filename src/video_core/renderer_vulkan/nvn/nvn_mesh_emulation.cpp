// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <span>

#include "common/alignment.h"
#include "common/logging.h"
#include "shader_recompiler/vtx/bindless_table.h"
#include "video_core/host_shaders/nvn_mesh_distribute_comp_spv.h"
#include "video_core/renderer_vulkan/nvn/nvn_mesh_emulation.h"
#include "video_core/renderer_vulkan/nvn/nvn_mesh_indirect.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan::Nvn {
namespace {

struct PushConstants {
    u32 payload_words;
    u32 max_tasks;
    u32 capacity_words;
    u32 block_words;
    u32 group_vertices;
    u32 max_groups;
    u32 condition_word;
};

constexpr u64 MIN_OUTPUT_SIZE = u64{64} << 20;
constexpr u64 MAX_OUTPUT_SIZE = u64{512} << 20;
constexpr u32 MAX_DRAWS = 2048;
constexpr u32 MAX_INDIRECT_TASKS = 4096;
constexpr u64 OFFSETS_RANGE = MAX_INDIRECT_TASKS * sizeof(u32);
constexpr u64 PAYLOAD_RANGE = u64{4} << 20;
constexpr u64 SCRATCH_SIZE = u64{32} << 20;
constexpr u64 SCRATCH_ALIGNMENT = 256;

void Barrier(vk::CommandBuffer cmd, VkPipelineStageFlags src, VkPipelineStageFlags dst) {
    const VkMemoryBarrier barrier{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    };
    cmd.PipelineBarrier(src, dst, 0, barrier);
}

}

/// What outlives the emulation: an arena can come back after it.
struct MeshEmulation::Shared {
    std::mutex mutex;
    std::vector<std::unique_ptr<MeshEmulationArena>> free;
    u64 output_size{MIN_OUTPUT_SIZE};
};

bool EmulatesMeshShaders(const Device& device) {
    return !device.IsExtMeshShaderSupported() && device.IsMoltenVK() &&
           device.IsKhrPushDescriptorSupported();
}

vk::DescriptorSetLayout MakeMeshEmulationSetLayout(const Device& device) {
    const auto binding = [](u32 index, VkDescriptorType type, VkShaderStageFlags stages) {
        return VkDescriptorSetLayoutBinding{
            .binding = index,
            .descriptorType = type,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | stages,
            .pImmutableSamplers = nullptr,
        };
    };
    const std::array bindings{
        binding(MESH_BINDING_OUTPUT, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_SHADER_STAGE_VERTEX_BIT),
        binding(MESH_BINDING_PAYLOAD, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 0),
        binding(MESH_BINDING_OFFSETS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 0),
        binding(MESH_BINDING_ARGS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
                VK_SHADER_STAGE_VERTEX_BIT),
        binding(MESH_BINDING_COUNTER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0),
    };
    return device.GetLogical().CreateDescriptorSetLayout({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    });
}

MeshEmulation::MeshEmulation(const Device& device_, MemoryAllocator& allocator_)
    : device{device_}, allocator{allocator_}, set_layout{MakeMeshEmulationSetLayout(device_)},
      shared{std::make_shared<Shared>()} {
    const vk::Device& logical = device.GetLogical();
    const VkDescriptorSetLayoutBinding condition_binding{
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    };
    condition_layout = logical.CreateDescriptorSetLayout({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = 1,
        .pBindings = &condition_binding,
    });
    const std::array layouts{*set_layout, *condition_layout};
    const VkPushConstantRange push_range{
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(PushConstants),
    };
    pipeline_layout = logical.CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = static_cast<u32>(layouts.size()),
        .pSetLayouts = layouts.data(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    });
    const std::span<const u32> code = NVN_MESH_DISTRIBUTE_COMP_SPV;
    module = logical.CreateShaderModule({
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .codeSize = static_cast<u32>(code.size_bytes()),
        .pCode = code.data(),
    });
    pipeline = logical.CreateComputePipeline(
        VkComputePipelineCreateInfo{
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = *module,
                .pName = "main",
                .pSpecializationInfo = nullptr,
            },
            .layout = *pipeline_layout,
            .basePipelineHandle = {},
            .basePipelineIndex = 0,
        },
        device.StaticPipelineCache());
}

MeshEmulation::~MeshEmulation() = default;

std::shared_ptr<MeshEmulationArena> MeshEmulation::AcquireArena() {
    std::unique_ptr<MeshEmulationArena> arena;
    u64 output_size{};
    {
        std::scoped_lock lock{shared->mutex};
        output_size = shared->output_size;
        std::erase_if(shared->free,
                      [&](const auto& entry) { return entry->output_size < output_size; });
        if (!shared->free.empty()) {
            arena = std::move(shared->free.back());
            shared->free.pop_back();
        }
    }
    if (!arena) {
        arena = std::make_unique<MeshEmulationArena>();
        const auto create = [&](u64 size, VkBufferUsageFlags usage, MemoryUsage memory) {
            return allocator.CreateBuffer(
                VkBufferCreateInfo{
                    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .size = size,
                    .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | usage,
                    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                    .queueFamilyIndexCount = 0,
                    .pQueueFamilyIndices = nullptr,
                },
                memory);
        };
        arena->output_size = output_size;
        arena->output = create(output_size, 0, MemoryUsage::DeviceLocal);
        arena->scratch = create(SCRATCH_SIZE, 0, MemoryUsage::DeviceLocal);
        arena->args = create(u64{MAX_DRAWS} * MESH_ARGS_SIZE, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                             MemoryUsage::Stream);
        const std::array<VkDescriptorPoolSize, 2> sizes{{
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 3},
        }};
        arena->pool = device.GetLogical().CreateDescriptorPool({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .maxSets = 1,
            .poolSizeCount = static_cast<u32>(sizes.size()),
            .pPoolSizes = sizes.data(),
        });
        const vk::DescriptorSets sets = arena->pool.Allocate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .pNext = nullptr,
            .descriptorPool = *arena->pool,
            .descriptorSetCount = 1,
            .pSetLayouts = set_layout.address(),
        });
        arena->set = sets[0];
        const std::array<VkDescriptorBufferInfo, 5> buffers{{
            {*arena->output, 0, output_size},
            {*arena->scratch, 0, PAYLOAD_RANGE},
            {*arena->scratch, 0, OFFSETS_RANGE},
            {*arena->args, 0, MESH_ARGS_SIZE},
            {*arena->args, 0, MESH_ARGS_SIZE},
        }};
        std::array<VkWriteDescriptorSet, 5> writes;
        for (u32 index = 0; index < writes.size(); ++index) {
            const bool dynamic = index >= MESH_BINDING_PAYLOAD && index <= MESH_BINDING_ARGS;
            writes[index] = {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = arena->set,
                .dstBinding = index,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = dynamic ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC
                                          : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pImageInfo = nullptr,
                .pBufferInfo = &buffers[index],
                .pTexelBufferView = nullptr,
            };
        }
        device.GetLogical().UpdateDescriptorSets(writes, {});
    }
    arena->scratch_used = 0;
    arena->args_used = MESH_ARGS_SIZE;
    std::memset(arena->args.Mapped().data(), 0, sizeof(u32));
    arena->args.Flush();
    return {arena.release(), [shared = shared](MeshEmulationArena* released) {
                std::unique_ptr<MeshEmulationArena> owned{released};
                owned->args.Invalidate();
                u32 used_words{};
                std::memcpy(&used_words, owned->args.Mapped().data(), sizeof(used_words));
                const u64 used = u64{used_words} * sizeof(u32);
                std::scoped_lock lock{shared->mutex};
                if (used > shared->output_size && shared->output_size < MAX_OUTPUT_SIZE) {
                    while (shared->output_size < used && shared->output_size < MAX_OUTPUT_SIZE) {
                        shared->output_size *= 2;
                    }
                    LOG_INFO(Render_Vulkan, "[nvn] mesh emulation: output buffers grow to {} MiB",
                             shared->output_size >> 20);
                }
                if (owned->output_size == shared->output_size) {
                    shared->free.push_back(std::move(owned));
                }
            }};
}

bool MeshEmulation::Place(MeshEmulationArena& arena, std::optional<u32> groups,
                          MeshEmulationDraw& draw) const {
    const MeshEmulationPipelines& programs = *draw.pipeline->mesh_emulation;
    const u64 stride = u64{programs.payload_words} * sizeof(u32);
    u64 payload_size = 0;
    u64 offsets_size = 0;
    draw.max_tasks = 0;
    if (programs.task) {
        const u64 most = (std::min<u64>)(MAX_INDIRECT_TASKS, PAYLOAD_RANGE / stride);
        draw.max_tasks = static_cast<u32>((std::min<u64>)(groups.value_or(~0U), most));
        payload_size = Common::AlignUp(draw.max_tasks * stride, SCRATCH_ALIGNMENT);
        offsets_size = Common::AlignUp(u64{draw.max_tasks} * sizeof(u32), SCRATCH_ALIGNMENT);
    }
    // The fixed descriptor ranges have to fit behind every offset.
    if (arena.args_used + MESH_ARGS_SIZE > u64{MAX_DRAWS} * MESH_ARGS_SIZE ||
        arena.scratch_used + payload_size + offsets_size > SCRATCH_SIZE - PAYLOAD_RANGE) {
        return false;
    }
    draw.dynamic_offsets = {static_cast<u32>(arena.scratch_used),
                            static_cast<u32>(arena.scratch_used + payload_size),
                            static_cast<u32>(arena.args_used)};
    arena.scratch_used += payload_size + offsets_size;
    const u32 count = programs.task ? (std::min)(groups.value_or(0), draw.max_tasks)
                                    : groups.value_or(0);
    const std::array<u32, 3> dispatch{count, 1, 1};
    std::memcpy(arena.args.Mapped().data() + arena.args_used + MESH_ARGS_DISPATCH_OFFSET,
                dispatch.data(), sizeof(dispatch));
    arena.args_used += MESH_ARGS_SIZE;
    return true;
}

void MeshEmulation::Record(vk::CommandBuffer cmd, std::span<const MeshEmulationDraw> draws,
                           const MeshIndirectGpu* converter) const {
    constexpr VkPipelineStageFlags COMPUTE =
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    const auto bind = [&](const MeshEmulationDraw& draw, VkPipeline program) {
        const GraphicsPipeline& owner = *draw.pipeline;
        cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, program);
        if (draw.set != VK_NULL_HANDLE) {
            cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, owner.layout, 0, draw.set, {});
        }
        if (draw.bindless_set != VK_NULL_HANDLE) {
            cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, owner.layout,
                                   VtxShader::BINDLESS_SET, draw.bindless_set, {});
        }
        cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, owner.layout, MESH_EMULATION_SET,
                               draw.arena->set, draw.dynamic_offsets);
        if (owner.push_constant_size != 0) {
            cmd.PushConstants(owner.layout, owner.push_constant_stages, 0, owner.push_constant_size,
                              draw.push_constants.data());
        }
    };
    Barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, COMPUTE);
    bool converted = false;
    bool has_tasks = false;
    for (const MeshEmulationDraw& draw : draws) {
        has_tasks |= static_cast<bool>(draw.pipeline->mesh_emulation->task);
        if (!draw.indirect) {
            continue;
        }
        const MeshEmulationDraw::Indirect& indirect = *draw.indirect;
        const u32 most = draw.max_tasks != 0 ? draw.max_tasks
                                             : device.GetMaxComputeWorkGroupCount()[0];
        converter->Convert(cmd, indirect.source, indirect.source_offset, indirect.stride, 1,
                           indirect.dimensions, most, *draw.arena->args,
                           draw.dynamic_offsets[2] + MESH_ARGS_DISPATCH_OFFSET, indirect.parameters,
                           indirect.parameters_offset);
        converted = true;
    }
    if (converted) {
        Barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, COMPUTE);
    }
    if (has_tasks) {
        for (const MeshEmulationDraw& draw : draws) {
            if (const auto& task = draw.pipeline->mesh_emulation->task) {
                bind(draw, **task);
                cmd.DispatchIndirect(*draw.arena->args,
                                     draw.dynamic_offsets[2] + MESH_ARGS_DISPATCH_OFFSET);
            }
        }
        Barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, COMPUTE);
    }
    cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
    for (const MeshEmulationDraw& draw : draws) {
        const MeshEmulationPipelines& programs = *draw.pipeline->mesh_emulation;
        cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline_layout, 0, draw.arena->set,
                               draw.dynamic_offsets);
        const VkDescriptorBufferInfo condition{
            .buffer = draw.condition ? draw.condition->first : *draw.arena->args,
            .offset = 0,
            .range = VK_WHOLE_SIZE,
        };
        const VkWriteDescriptorSet write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = VK_NULL_HANDLE,
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pImageInfo = nullptr,
            .pBufferInfo = &condition,
            .pTexelBufferView = nullptr,
        };
        cmd.PushDescriptorSetKHR(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline_layout, 1, write);
        const PushConstants constants{
            .payload_words = programs.task ? programs.payload_words : 0,
            .max_tasks = draw.max_tasks,
            .capacity_words = static_cast<u32>(draw.arena->output_size / sizeof(u32)),
            .block_words = programs.block_words,
            .group_vertices = programs.group_vertices,
            .max_groups = device.GetMaxComputeWorkGroupCount()[0],
            .condition_word = draw.condition
                                  ? static_cast<u32>(draw.condition->second / sizeof(u32))
                                  : ~0U,
        };
        cmd.PushConstants(*pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
        cmd.Dispatch(1, 1, 1);
    }
    Barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, COMPUTE);
    for (const MeshEmulationDraw& draw : draws) {
        bind(draw, **draw.pipeline->mesh_emulation->mesh);
        cmd.DispatchIndirect(*draw.arena->args, draw.dynamic_offsets[2]);
    }
    Barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT);
}

void MeshEmulation::BindAndDraw(vk::CommandBuffer cmd, const MeshEmulationDraw& draw) const {
    cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, draw.pipeline->layout,
                           MESH_EMULATION_SET, draw.arena->set, draw.dynamic_offsets);
    cmd.DrawIndirect(*draw.arena->args, draw.dynamic_offsets[2] + MESH_ARGS_DRAW_OFFSET, 1, 0);
}

}
