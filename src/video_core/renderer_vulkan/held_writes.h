// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// Values the CPU knows (semaphore releases) that the GPU's copy of guest memory still lacks. On
/// tile based GPUs writing each one where it was released would end the render pass, so they wait
/// for the next work outside one. A draw that reads one of them has to end the pass first.
class HeldWrites {
public:
    struct Write {
        VkBuffer buffer;
        u64 offset;
        u64 value;
        u32 size;

        bool operator==(const Write&) const = default;
    };

    [[nodiscard]] bool Empty() const noexcept {
        return writes.empty();
    }

    /// Changes with every write held: a draw that binds only what changed since an earlier draw can
    /// keep that draw's other bindings while this stays the same.
    [[nodiscard]] u64 Serial() const noexcept {
        return serial;
    }

    /// Whether a held write changes any of the bytes.
    [[nodiscard]] bool Touches(VkBuffer buffer, u64 offset, u64 size) const noexcept {
        return std::ranges::any_of(writes, [&](const Write& write) {
            return write.buffer == buffer && Overlap(write.offset, write.size, offset, size);
        });
    }

    /// Whether the write can wait: no buffer a later draw could read without binding it again
    /// holds its bytes, and it replaces the earlier held writes it overlaps.
    [[nodiscard]] bool CanHold(const Write& write) const noexcept {
        const auto reads = [&](const Binding& binding) {
            return binding.buffer == write.buffer &&
                   Overlap(write.offset, write.size, binding.offset, binding.size);
        };
        return !reads(index) && std::ranges::none_of(vertices, reads) &&
               std::ranges::none_of(writes, [&](const Write& held) {
                   return held.buffer == write.buffer &&
                          Overlap(held.offset, held.size, write.offset, write.size) &&
                          !Replaces(write, held);
               });
    }

    /// Only after CanHold returned true.
    void Hold(const Write& write) {
        std::erase_if(writes, [&](const Write& held) { return Replaces(write, held); });
        writes.push_back(write);
        ++serial;
    }

    /// The held writes, which overlap nowhere, by buffer.
    [[nodiscard]] std::vector<Write> Take() {
        std::ranges::stable_sort(writes, {}, &Write::buffer);
        return std::exchange(writes, {});
    }

    void NoteVertexBinding(u32 binding, VkBuffer buffer, u64 offset, u64 size) noexcept {
        if (binding < vertices.size()) {
            vertices[binding] = {buffer, offset, size};
        }
    }

    void NoteIndexBinding(VkBuffer buffer, u64 offset, u64 size) noexcept {
        index = {buffer, offset, size};
    }

private:
    struct Binding {
        VkBuffer buffer{};
        u64 offset{};
        u64 size{};
    };

    /// VK_WHOLE_SIZE reaches the end of the buffer.
    [[nodiscard]] static constexpr bool Overlap(u64 a, u64 a_size, u64 b, u64 b_size) noexcept {
        return a < b ? b - a < a_size : a - b < b_size;
    }

    [[nodiscard]] static constexpr bool Replaces(const Write& write, const Write& held) noexcept {
        return write.buffer == held.buffer && write.offset <= held.offset &&
               held.offset + held.size <= write.offset + write.size;
    }

    std::vector<Write> writes;
    u64 serial{};
    std::array<Binding, 32> vertices{};
    Binding index{};
};

} // namespace Vulkan
