// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <iterator>

#include "common/common_types.h"

namespace Vulkan {

/// The vertex buffers a draw's vertex input reads: the buffers of the generic attributes the
/// vertex stage loads (`loads`, one bit per attribute) that aren't constant.
template <typename Attributes>
[[nodiscard]] u32 VertexBuffersRead(const Attributes& attributes, u32 loads,
                                    u32 max_bindings) noexcept {
    u32 reads{};
    for (; loads != 0; loads &= loads - 1) {
        const auto index = static_cast<std::size_t>(std::countr_zero(loads));
        if (index >= std::size(attributes)) {
            break;
        }
        const auto& attribute = attributes[index];
        if (attribute.constant == 0 && attribute.buffer < max_bindings) {
            reads |= 1U << attribute.buffer;
        }
    }
    return reads;
}

/// The vertex buffers bound in one command buffer, named by the scheduler tick it records in.
class VertexBindTracker {
public:
    void Note(u64 tick, u32 first, std::size_t count) noexcept {
        Open(tick);
        const u32 last = static_cast<u32>((std::min<std::size_t>)(first + count, 32));
        for (u32 binding = first; binding < last; ++binding) {
            bound_mask |= 1U << binding;
            null_mask &= ~(1U << binding);
        }
    }

    /// Bindings given the null buffer in the command buffer of `tick`.
    void NoteNull(u64 tick, u32 mask) noexcept {
        Open(tick);
        bound_mask |= mask;
        null_mask |= mask;
    }

    [[nodiscard]] u32 Bound(u64 tick) const noexcept {
        return tick == bound_tick ? bound_mask : 0;
    }

    /// The buffers in `reads` with nothing bound in the command buffer of `tick`.
    [[nodiscard]] u32 Missing(u64 tick, u32 reads) const noexcept {
        return reads & ~Bound(tick);
    }

    /// The buffers in `null_reads` (read from streams without memory) that don't have the null
    /// buffer bound in the command buffer of `tick`.
    [[nodiscard]] u32 NullsNeeded(u64 tick, u32 null_reads) const noexcept {
        return null_reads & ~(tick == bound_tick ? null_mask : 0);
    }

private:
    void Open(u64 tick) noexcept {
        if (tick != bound_tick) {
            bound_tick = tick;
            bound_mask = 0;
            null_mask = 0;
        }
    }

    u64 bound_tick{};
    u32 bound_mask{};
    u32 null_mask{};
};

} // namespace Vulkan
