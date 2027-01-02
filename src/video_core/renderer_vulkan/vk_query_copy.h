// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <span>
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <vulkan/vulkan_core.h>

namespace Vulkan {

// Pending query writes are ordered. Keep the last writer of each byte, since a single
// vkCmdCopyBuffer must not contain overlapping destination regions.
template <typename OutVector>
inline void AppendNonOverlappingQueryCopies(std::span<const VkBufferCopy> copies,
                                            OutVector& result) {
    if (copies.empty()) {
        return;
    }
    if (copies.size() == 1) {
        result.push_back(copies[0]);
        return;
    }
    // Sorted disjoint closed-open destination intervals [first, second).
    boost::container::small_vector<std::pair<VkDeviceSize, VkDeviceSize>, 16> covered;
    for (auto copy = copies.rbegin(); copy != copies.rend(); ++copy) {
        const VkDeviceSize copy_begin = copy->dstOffset;
        const VkDeviceSize copy_end = copy_begin + copy->size;
        if (copy_end <= copy_begin) {
            continue;
        }
        // Fast path: strictly after or strictly before all previously covered intervals.
        if (covered.empty()) {
            result.push_back(*copy);
            covered.emplace_back(copy_begin, copy_end);
            continue;
        }
        if (copy_begin > covered.back().second) {
            result.push_back(*copy);
            covered.emplace_back(copy_begin, copy_end);
            continue;
        }
        if (copy_begin == covered.back().second) {
            result.push_back(*copy);
            covered.back().second = copy_end;
            continue;
        }
        if (copy_end < covered.front().first) {
            result.push_back(*copy);
            covered.insert(covered.begin(), {copy_begin, copy_end});
            continue;
        }
        if (copy_end == covered.front().first) {
            result.push_back(*copy);
            covered.front().first = copy_begin;
            continue;
        }

        // Find first interval whose end > copy_begin.
        auto it = std::lower_bound(
            covered.begin(), covered.end(), copy_begin,
            [](const std::pair<VkDeviceSize, VkDeviceSize>& iv, VkDeviceSize val) {
                return iv.second <= val;
            });
        VkDeviceSize cursor = copy_begin;
        const auto append = [&](VkDeviceSize seg_begin, VkDeviceSize seg_end) {
            if (seg_begin < seg_end) {
                result.push_back(
                    {copy->srcOffset + seg_begin - copy_begin, seg_begin, seg_end - seg_begin});
            }
        };
        for (auto scan = it; scan != covered.end() && scan->first < copy_end; ++scan) {
            append(cursor, std::min(copy_end, scan->first));
            cursor = std::max(cursor, scan->second);
        }
        append(cursor, copy_end);

        // Merge [copy_begin, copy_end) into covered (coalescing adjacent intervals too).
        auto merge_first = std::lower_bound(
            covered.begin(), covered.end(), copy_begin,
            [](const std::pair<VkDeviceSize, VkDeviceSize>& iv, VkDeviceSize val) {
                return iv.second < val;
            });
        VkDeviceSize merged_begin = copy_begin;
        VkDeviceSize merged_end = copy_end;
        auto merge_last = merge_first;
        while (merge_last != covered.end() && merge_last->first <= merged_end) {
            merged_begin = std::min(merged_begin, merge_last->first);
            merged_end = std::max(merged_end, merge_last->second);
            ++merge_last;
        }
        if (merge_first == merge_last) {
            covered.insert(merge_first, {merged_begin, merged_end});
        } else {
            merge_first->first = merged_begin;
            merge_first->second = merged_end;
            if (merge_first + 1 != merge_last) {
                covered.erase(merge_first + 1, merge_last);
            }
        }
    }
}

inline std::vector<VkBufferCopy> NonOverlappingQueryCopies(std::span<const VkBufferCopy> copies) {
    std::vector<VkBufferCopy> result;
    result.reserve(copies.size());
    AppendNonOverlappingQueryCopies(copies, result);
    return result;
}

} // namespace Vulkan
