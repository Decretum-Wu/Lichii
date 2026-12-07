// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <bit>
#include <optional>

#include "common/common_types.h"

namespace Vulkan {

template <typename Vertex, typename Index>
class RememberedGeometry {
public:
    void NoteVertex(u32 slot, const Vertex& binding, u64 epoch) {
        vertices[slot] = {binding, epoch};
        known |= 1U << slot;
    }

    void NoteIndex(const Index& binding, u64 epoch) {
        index = Stamped<Index>{binding, epoch};
    }

    void RetainVertices(u32 active) {
        known &= active;
    }

    [[nodiscard]] bool MatchesVertex(u32 slot, const Vertex& binding) const {
        return (known & (1U << slot)) != 0 && vertices[slot].binding == binding;
    }

    [[nodiscard]] bool MatchesIndex(const Index& binding) const {
        return index && index->binding == binding;
    }

    template <typename Rebind>
    u32 EnsureVertices(u64 epoch, Rebind&& rebind) {
        if (vertex_epoch == epoch) {
            return 0;
        }
        vertex_epoch = epoch;
        u32 restored = 0;
        for (u32 mask = known; mask != 0; mask &= mask - 1) {
            auto& vertex = vertices[std::countr_zero(mask)];
            if (vertex.epoch != epoch) {
                rebind(vertex.binding);
                vertex.epoch = epoch;
                ++restored;
            }
        }
        return restored;
    }

    template <typename Rebind>
    bool EnsureIndex(u64 epoch, Rebind&& rebind) {
        if (!index || index->epoch == epoch) {
            return false;
        }
        rebind(index->binding);
        index->epoch = epoch;
        return true;
    }

private:
    template <typename Binding>
    struct Stamped {
        Binding binding;
        u64 epoch;
    };

    std::array<Stamped<Vertex>, 32> vertices{};
    std::optional<Stamped<Index>> index;
    u64 vertex_epoch = ~u64{0};
    u32 known{};
};

} // namespace Vulkan
