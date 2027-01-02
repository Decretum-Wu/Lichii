// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/nvn/nvn_pipeline_cache.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {
class Device;
}

namespace Vulkan::Nvn {

class MeshIndirectGpu;

/// Task and mesh programs run as compute shaders on devices without VK_EXT_mesh_shader, and a
/// vertex shader draws what they wrote.
[[nodiscard]] bool EmulatesMeshShaders(const Device& device);

/// Descriptor set of the emulation's buffers in an emulated pipeline's layout.
inline constexpr u32 MESH_EMULATION_SET = 2;
enum MeshEmulationBinding : u32 {
    MESH_BINDING_OUTPUT = 0,
    MESH_BINDING_PAYLOAD = 1,
    MESH_BINDING_OFFSETS = 2,
    MESH_BINDING_ARGS = 3,
    MESH_BINDING_COUNTER = 4,
};
[[nodiscard]] vk::DescriptorSetLayout MakeMeshEmulationSetLayout(const Device& device);

/// Bytes of a draw's arguments: the mesh dispatch at word 0, the mesh workgroups asked for at 3,
/// the indirect draw at 4, the first output word at 8, the task count at 9
/// (VtxShader::Backend::SPIRV::MESH_EMULATION_ARGS_*) and the draw's own dispatch at 64.
inline constexpr u32 MESH_ARGS_SIZE = 512;
inline constexpr u32 MESH_ARGS_DRAW_OFFSET = 16;
inline constexpr u32 MESH_ARGS_DISPATCH_OFFSET = 256;

/// The buffers the emulated draws of one flight write to.
struct MeshEmulationArena {
    vk::Buffer output;
    vk::Buffer scratch; ///< task payloads and offsets
    vk::Buffer args;    ///< host visible; its first block holds the count of output words used
    vk::DescriptorPool pool;
    VkDescriptorSet set{VK_NULL_HANDLE};
    u64 output_size{};
    u64 scratch_used{};
    u64 args_used{};
};

struct MeshEmulationDraw {
    std::shared_ptr<GraphicsPipeline> pipeline;
    std::shared_ptr<MeshEmulationArena> arena;
    VkDescriptorSet set{VK_NULL_HANDLE};
    VkDescriptorSet bindless_set{VK_NULL_HANDLE};
    std::array<u32, 3> dynamic_offsets{}; ///< payload, offsets, args
    u32 max_tasks{};
    std::array<u32, 16> push_constants{};
    std::optional<std::pair<VkBuffer, u64>> condition;

    struct Indirect {
        VkBuffer source{VK_NULL_HANDLE};
        u64 source_offset{};
        u32 stride{};
        u32 dimensions{};
        VkBuffer parameters{VK_NULL_HANDLE};
        u64 parameters_offset{};
    };
    std::optional<Indirect> indirect;
};

class MeshEmulation {
public:
    explicit MeshEmulation(const Device& device, MemoryAllocator& allocator);
    ~MeshEmulation();

    /// An arena for a flight, which goes back to the emulation when the flight drops it.
    [[nodiscard]] std::shared_ptr<MeshEmulationArena> AcquireArena();

    /// Places a draw in the arena. groups is its workgroup count, or nothing when an indirect
    /// command holds it. False when the arena is full.
    [[nodiscard]] bool Place(MeshEmulationArena& arena, std::optional<u32> groups,
                             MeshEmulationDraw& draw) const;

    /// The compute work of a pass's draws, to be recorded ahead of the pass.
    void Record(vk::CommandBuffer cmd, std::span<const MeshEmulationDraw> draws,
                const MeshIndirectGpu* converter) const;

    void BindAndDraw(vk::CommandBuffer cmd, const MeshEmulationDraw& draw) const;

private:
    struct Shared;

    const Device& device;
    MemoryAllocator& allocator;
    vk::DescriptorSetLayout set_layout;
    vk::DescriptorSetLayout condition_layout;
    vk::PipelineLayout pipeline_layout;
    vk::ShaderModule module;
    vk::Pipeline pipeline;
    std::shared_ptr<Shared> shared;
};

}
