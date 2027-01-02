// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "common/common_types.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"

namespace Vulkan {

/// Decides whether an emulated mesh dispatch that writes buffers may run before the render pass it
/// feeds: only the draws of its own pipeline are in that pass, and none of them reads what it
/// writes. The dispatches themselves keep their order.
class MeshStoreOrder {
public:
    /// Nothing for a pipeline whose draws also write, or reach memory that no buffer descriptor
    /// names.
    [[nodiscard]] static std::optional<MeshStoreOrder> Make(std::span<const Shader::Info> infos) {
        const auto is_written = [](const auto& desc) { return desc.is_written; };
        MeshStoreOrder order;
        u32 entry = 0;
        for (const Shader::Info& info : infos) {
            // The mesh and task programs run in the dispatch, every other one in the draw.
            const bool dispatched = info.is_mesh || info.is_task;
            if (info.stores_global_memory ||
                std::ranges::any_of(info.image_descriptors, is_written) ||
                std::ranges::any_of(info.image_buffer_descriptors, is_written)) {
                return std::nullopt;
            }
            if (!dispatched &&
                (info.uses_global_memory || !info.texture_buffer_descriptors.empty() ||
                 !info.image_buffer_descriptors.empty() ||
                 std::ranges::any_of(info.storage_buffers_descriptors, is_written))) {
                return std::nullopt;
            }
            for (const auto& desc : info.constant_buffer_descriptors) {
                for (u32 index = 0; index < desc.count; ++index, ++entry) {
                    if (!dispatched) {
                        order.read_entries.push_back(entry);
                    }
                }
            }
            for (const auto& desc : info.storage_buffers_descriptors) {
                for (u32 index = 0; index < desc.count; ++index, ++entry) {
                    if (desc.is_written) {
                        order.written_entries.push_back(entry);
                    } else if (!dispatched) {
                        order.read_entries.push_back(entry);
                    }
                }
            }
            entry += Shader::NumDescriptors(info.texture_buffer_descriptors) +
                     Shader::NumDescriptors(info.image_buffer_descriptors) +
                     Shader::NumDescriptors(info.texture_descriptors) +
                     Shader::NumDescriptors(info.image_descriptors);
        }
        return order;
    }

    /// Forgets the draws so far: their pass ended.
    void BeginPass() noexcept {
        reads.clear();
    }

    /// Whether a draw of the pass reads bytes this draw's dispatch writes, or could after so many.
    [[nodiscard]] bool WritesWhatPassReads(const DescriptorUpdateEntry* payload) const noexcept {
        if (reads.size() >= MaxReads) {
            return true;
        }
        return std::ranges::any_of(written_entries, [&](u32 entry) {
            return std::ranges::any_of(reads, [&](const VkDescriptorBufferInfo& read) {
                return Overlap(payload[entry].buffer, read);
            });
        });
    }

    /// The draw joins the pass.
    void NoteDraw(const DescriptorUpdateEntry* payload) {
        for (const u32 entry : read_entries) {
            const VkDescriptorBufferInfo& buffer = payload[entry].buffer;
            const auto same = [&](const VkDescriptorBufferInfo& read) {
                return read.buffer == buffer.buffer && read.offset == buffer.offset &&
                       read.range == buffer.range;
            };
            if (std::ranges::none_of(reads, same)) {
                reads.push_back(buffer);
            }
        }
    }

private:
    /// Each draw is compared with all of them.
    static constexpr size_t MaxReads = 512;

    [[nodiscard]] static bool Overlap(const VkDescriptorBufferInfo& a,
                                      const VkDescriptorBufferInfo& b) noexcept {
        // Differences, as a range can be VK_WHOLE_SIZE.
        return a.buffer == b.buffer && (a.offset < b.offset ? b.offset - a.offset < a.range
                                                            : a.offset - b.offset < b.range);
    }

    std::vector<u32> written_entries; ///< buffers the dispatch writes, in the draw's payload
    std::vector<u32> read_entries;    ///< buffers the draw reads
    std::vector<VkDescriptorBufferInfo> reads;
};

} // namespace Vulkan
