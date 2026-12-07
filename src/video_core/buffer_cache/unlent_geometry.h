// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <optional>

#include "common/common_types.h"

namespace VideoCommon {

class UnlentGeometry {
public:
    struct Source {
        std::size_t address_space;
        const void* channel;
        std::optional<u64> mapping;
        u64 deletions;
        bool native;

        bool operator==(const Source&) const = default;
    };

    struct Index {
        GPUVAddr begin;
        GPUVAddr end;
        u32 first;
        u32 count;
        u32 format;

        bool operator==(const Index&) const = default;
    };

    struct Refresh {
        bool vertices;
        bool index;
        bool same_index_type;
    };

    [[nodiscard]] Refresh Next(Source source, std::optional<Index> index) {
        const bool reset = !source.mapping || source != previous_source;
        if (reset) {
            previous_source = source;
            previous_index.reset();
        }
        const bool refresh_index = index && index != previous_index;
        const bool same_index_type =
            index && previous_index && index->format == previous_index->format;
        if (refresh_index) {
            previous_index = index;
        }
        return {reset, refresh_index, same_index_type};
    }

    bool Invalidate() {
        const bool was_valid = previous_source.has_value();
        previous_source.reset();
        return was_valid;
    }

private:
    std::optional<Source> previous_source;
    std::optional<Index> previous_index;
};

} // namespace VideoCommon
