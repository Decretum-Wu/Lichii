// SPDX-FileCopyrightText: Copyright 2026 Vortex727 (FUKKO)
// SPDX-License-Identifier: GPL-3.0-or-later


#include <cstring>

#include <fmt/format.h>

#include "common/logging.h"
#include "video_core/host_shaders/nvn_clear_sint_frag_spv.h"
#include "video_core/host_shaders/nvn_clear_uint_frag_spv.h"
#include "video_core/host_shaders/vulkan_color_clear_frag_spv.h"
#include "video_core/host_shaders/vulkan_color_clear_vert_spv.h"
#include "video_core/host_shaders/vulkan_depthstencil_clear_frag_spv.h"
#include "video_core/renderer_vulkan/nvn/nvn_draw.h"
#include "video_core/renderer_vulkan/nvn/nvn_format.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan::Nvn {

ClearPipelines::ClearPipelines(const Device& device) {
    vert = BuildShader(device, VULKAN_COLOR_CLEAR_VERT_SPV);
    color_frag = BuildShader(device, VULKAN_COLOR_CLEAR_FRAG_SPV);
    stencil_frag = BuildShader(device, VULKAN_DEPTHSTENCIL_CLEAR_FRAG_SPV);
    const VkPushConstantRange range{
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        .offset = 0,
        .size = sizeof(f32) * 4,
    };
    layout = device.GetLogical().CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 0,
        .pSetLayouts = nullptr,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    });
}

VkPipeline ClearPipelines::Get(const Device& device, const ClearPipelineKey& key) {
    for (auto& [existing, pipeline] : pipelines) {
        if (existing == key) {
            return *pipeline;
        }
    }
    VkShaderModule fragment = key.depth || key.stencil ? *stencil_frag : *color_frag;
    vk::ShaderModule integer_frag;
    if (VideoCore::Surface::IsPixelFormatInteger(key.color_format)) {
        integer_frag = VideoCore::Surface::IsPixelFormatSignedInteger(key.color_format)
                           ? BuildShader(device, NVN_CLEAR_SINT_FRAG_SPV)
                           : BuildShader(device, NVN_CLEAR_UINT_FRAG_SPV);
        fragment = *integer_frag;
    }
    const std::array<VkPipelineShaderStageCreateInfo, 2> stages{{
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = *vert,
            .pName = "main",
            .pSpecializationInfo = nullptr,
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fragment,
            .pName = "main",
            .pSpecializationInfo = nullptr,
        },
    }};
    const VkPipelineVertexInputStateCreateInfo vertex_input{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .vertexBindingDescriptionCount = 0,
        .pVertexBindingDescriptions = nullptr,
        .vertexAttributeDescriptionCount = 0,
        .pVertexAttributeDescriptions = nullptr,
    };
    const VkPipelineInputAssemblyStateCreateInfo input_assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .primitiveRestartEnable = VK_FALSE,
    };
    const VkPipelineViewportStateCreateInfo viewport{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .viewportCount = 1,
        .pViewports = nullptr,
        .scissorCount = 1,
        .pScissors = nullptr,
    };
    const VkPipelineRasterizationStateCreateInfo rasterization{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .depthClampEnable = VK_FALSE,
        .rasterizerDiscardEnable = VK_FALSE,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_CLOCKWISE,
        .depthBiasEnable = VK_FALSE,
        .depthBiasConstantFactor = 0.0f,
        .depthBiasClamp = 0.0f,
        .depthBiasSlopeFactor = 0.0f,
        .lineWidth = 1.0f,
    };
    const VkPipelineMultisampleStateCreateInfo multisample{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .rasterizationSamples = key.samples,
        .sampleShadingEnable = VK_FALSE,
        .minSampleShading = 0.0f,
        .pSampleMask = nullptr,
        .alphaToCoverageEnable = VK_FALSE,
        .alphaToOneEnable = VK_FALSE,
    };
    const VkStencilOpState stencil{
        .failOp = VK_STENCIL_OP_KEEP,
        .passOp = VK_STENCIL_OP_REPLACE,
        .depthFailOp = VK_STENCIL_OP_KEEP,
        .compareOp = VK_COMPARE_OP_ALWAYS,
        .compareMask = 0xFF,
        .writeMask = key.stencil_mask,
        .reference = key.stencil_reference,
    };
    const VkPipelineDepthStencilStateCreateInfo depth_stencil{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .depthTestEnable = key.depth ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = key.depth ? VK_TRUE : VK_FALSE,
        .depthCompareOp = VK_COMPARE_OP_ALWAYS,
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = key.stencil ? VK_TRUE : VK_FALSE,
        .front = stencil,
        .back = stencil,
        .minDepthBounds = 0.0f,
        .maxDepthBounds = 0.0f,
    };
    std::array<VkPipelineColorBlendAttachmentState, MAX_COLOR_TARGETS> attachments{};
    attachments[0].colorWriteMask = key.color_mask;
    const VkPipelineColorBlendStateCreateInfo blend{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .logicOpEnable = VK_FALSE,
        .logicOp = VK_LOGIC_OP_COPY,
        .attachmentCount = key.color_count,
        .pAttachments = attachments.data(),
        .blendConstants = {0.0f, 0.0f, 0.0f, 0.0f},
    };
    static constexpr std::array dynamic_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };
    vk::Pipeline pipeline = device.GetLogical().CreateGraphicsPipeline({
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .stageCount = static_cast<u32>(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pTessellationState = nullptr,
        .pViewportState = &viewport,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisample,
        .pDepthStencilState = &depth_stencil,
        .pColorBlendState = &blend,
        .pDynamicState = &dynamic,
        .layout = *layout,
        .renderPass = key.render_pass,
        .subpass = 0,
        .basePipelineHandle = VK_NULL_HANDLE,
        .basePipelineIndex = 0,
    });
    pipelines.emplace_back(key, std::move(pipeline));
    return *pipelines.back().second;
}

void ClearPipelines::Draw(vk::CommandBuffer cmd, VkPipeline pipeline, VkRect2D rect,
                          const VkClearColorValue& push,
                          const std::optional<std::pair<VkBuffer, u64>>& indirect) const {
    cmd.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    const VkViewport viewport{
        .x = static_cast<f32>(rect.offset.x),
        .y = static_cast<f32>(rect.offset.y),
        .width = static_cast<f32>(rect.extent.width),
        .height = static_cast<f32>(rect.extent.height),
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };
    cmd.SetViewport(0, std::span{&viewport, 1});
    cmd.SetScissor(0, std::span{&rect, 1});
    cmd.PushConstants(*layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    if (indirect) {
        cmd.DrawIndirect(indirect->first, indirect->second, 1, 0);
    } else {
        cmd.Draw(3, 1, 0, 0);
    }
}

namespace {

bool DrawClearTriangle(DrawHost& host, Context::Impl& impl, VkRenderPass render_pass,
                       VkImageView view, VkExtent2D target_extent, VkRect2D rect,
                       VkPipeline pipeline, const VkClearColorValue& push, bool gated) {
    try {
        auto framebuffer = std::make_shared<vk::Framebuffer>(impl.device.GetLogical().CreateFramebuffer({
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .renderPass = render_pass,
            .attachmentCount = 1,
            .pAttachments = &view,
            .width = target_extent.width,
            .height = target_extent.height,
            .layers = 1,
        }));
        vk::CommandBuffer cmd = host.HostCmd();
        GpuProf::Flight* const prof = impl.gpu_profiler ? host.HostFlight().gpu_prof.get() : nullptr;
        const GpuProf::Scope prof_scope{
            prof, cmd,
            prof ? GpuProf::Tag{.kind = GpuProf::Kind::Clear,
                                .width = rect.extent.width,
                                .height = rect.extent.height}
                 : GpuProf::Tag{}};
        host.HostBarrierBeforePass();
        cmd = host.HostCmd();
        const VkRenderPassBeginInfo begin{
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .pNext = nullptr,
            .renderPass = render_pass,
            .framebuffer = **framebuffer,
            .renderArea = rect,
            .clearValueCount = 0,
            .pClearValues = nullptr,
        };
        cmd.BeginRenderPass(begin, VK_SUBPASS_CONTENTS_INLINE);
        if (gated) {
            host.HostResumeCondition();
        }
        impl.draw_resources->clears.Draw(cmd, pipeline, rect, push,
                                         host.HostGateDraw({.count = 3, .instances = 1}));
        if (gated) {
            host.HostEndRenderCondition();
        }
        cmd.EndRenderPass();
        host.HostFlight().keepalive.push_back(std::move(framebuffer));
        host.HostMarkWritten();
        return true;
    } catch (const vk::Exception& exception) {
        host.HostFailed("Clear", fmt::format("clear draw failed: {}", exception.what()));
        return false;
    }
}

}

bool DrawContext::GatedClearInPass(VkRect2D rect, const VkClearColorValue& push, u32 color_mask,
                                   VkImageAspectFlags aspects, u32 stencil_reference) {
    if (!pass_open || framebuffer_layers != 1) {
        return false;
    }
    u32 color_count = 0;
    for (u32 slot = 0; slot < color_target_count; ++slot) {
        if (!color_targets[slot].texture) {
            continue;
        }
        if (color_count++ == 0 && color_mask != 0) {
            const TargetBinding& target = color_targets[slot];
            HostFormat format = target.texture->host;
            if (target.ref.view.set_format) {
                format = ResolveHostFormat(impl.device, target.ref.view.format).value_or(format);
            }
            if (VideoCore::Surface::IsPixelFormatInteger(format.pixel_format)) {
                return false;
            }
        }
    }
    const RenderPassKey key = MakePassKey();
    const VkRenderPass render_pass = resources.Cache().GetRenderPass(key);
    if (!render_pass) {
        return false;
    }
    const VkPipeline clear_pipeline = resources.clears.Get(
        impl.device, {
                         .render_pass = render_pass,
                         .samples = static_cast<VkSampleCountFlagBits>((std::max)(key.samples, 1u)),
                         .color_mask = color_mask,
                         .depth = (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0,
                         .stencil = (aspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0,
                         .stencil_mask = 0xFF,
                         .stencil_reference = stencil_reference,
                         .color_count = color_count,
                     });
    const auto command = host->HostGateDraw({.count = 3, .instances = 1});
    if (!command) {
        return false;
    }
    host->HostPassEnding();
    resources.clears.Draw(host->HostCmd(), clear_pipeline, rect, push, command);
    ForgetPassState();
    return true;
}

bool DrawContext::MaskedColorClear(const VC::ClearColorPayload& p, VkRect2D rect, bool gated) {
    const TargetBinding& target = color_targets[p.index];
    Texture& texture = *target.texture;
    Storage& storage = *texture.storage;
    HostFormat format = texture.host;
    if (target.ref.view.set_format) {
        if (const auto resolved = ResolveHostFormat(impl.device, target.ref.view.format)) {
            format = *resolved;
        }
    }
    const bool integer =
        p.is_integer || VideoCore::Surface::IsPixelFormatInteger(format.pixel_format);
    if (integer && (p.mask & 0xF) != 0xF) {
        host->HostUnsupported("ClearColor", "channel-masked clear of an integer target");
        return false;
    }
    AttachmentShape shape;
    if (!ShapeOf(target, false, shape)) {
        return false;
    }
    EndPass(BreakCause::MaskedClear);
    host->HostPauseCounting();
    RenderPassKey key{};
    key.color[0] = static_cast<s32>(format.format);
    key.samples = static_cast<u32>(storage.samples);
    const VkRenderPass render_pass = resources.Cache().GetRenderPass(key);
    if (!render_pass) {
        return false;
    }
    const ClearPipelineKey pipeline_key{
        .render_pass = render_pass,
        .samples = storage.samples,
        .color_mask = p.mask & 0xF,
        .color_format = integer ? format.pixel_format : VideoCore::Surface::PixelFormat::Invalid,
        .stencil = false,
        .stencil_mask = 0,
        .stencil_reference = 0,
    };
    const VkPipeline clear_pipeline = resources.clears.Get(impl.device, pipeline_key);
    VkClearColorValue color;
    std::memcpy(color.float32, p.color, sizeof(color.float32));
    if (storage.pending_unrestricted_formats || !storage.FormatListAllows(shape.key.format)) {
        if (!host->HostUpgradeImageCaps(storage, false, true)) {
            return false;
        }
    }
    for (u32 i = 0; i < shape.layer_count; ++i) {
        ViewKey view_key = shape.key;
        view_key.type = VK_IMAGE_VIEW_TYPE_2D;
        view_key.layers = 1;
        view_key.base_layer += i;
        const VkImageView view = resources.GetView(texture, view_key);
        if (!view) {
            return false;
        }
        if (!DrawClearTriangle(*host, impl, render_pass, view, shape.extent, rect, clear_pipeline,
                               color, gated)) {
            return false;
        }
    }
    return true;
}

bool DrawContext::DrawnDepthStencilClear(const VC::ClearDepthStencilPayload& p,
                                         VkImageAspectFlags aspects, VkRect2D rect, bool gated) {
    Texture& texture = *depth_target.texture;
    Storage& storage = *texture.storage;
    AttachmentShape shape;
    if (!ShapeOf(depth_target, true, shape)) {
        return false;
    }
    EndPass(BreakCause::MaskedClear);
    host->HostPauseCounting();
    RenderPassKey key{};
    key.depth = static_cast<s32>(storage.host.format);
    key.samples = static_cast<u32>(storage.samples);
    const VkRenderPass render_pass = resources.Cache().GetRenderPass(key);
    if (!render_pass) {
        return false;
    }
    const ClearPipelineKey pipeline_key{
        .render_pass = render_pass,
        .samples = storage.samples,
        .color_mask = 0,
        .depth = (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) != 0,
        .stencil = (aspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0,
        .stencil_mask = static_cast<u32>(p.stencil_mask) & 0xFF,
        .stencil_reference = static_cast<u32>(p.stencil) & 0xFF,
        .color_count = 0,
    };
    const VkPipeline clear_pipeline = resources.clears.Get(impl.device, pipeline_key);
    const VkClearColorValue depth{.float32 = {p.depth, 0.0f, 0.0f, 0.0f}};
    for (u32 i = 0; i < shape.layer_count; ++i) {
        ViewKey view_key = shape.key;
        view_key.type = VK_IMAGE_VIEW_TYPE_2D;
        view_key.layers = 1;
        view_key.base_layer += i;
        view_key.aspect = storage.aspect;
        const VkImageView view = resources.GetView(texture, view_key);
        if (!view) {
            return false;
        }
        if (!DrawClearTriangle(*host, impl, render_pass, view, shape.extent, rect, clear_pipeline,
                               depth, gated)) {
            return false;
        }
    }
    return true;
}

}
