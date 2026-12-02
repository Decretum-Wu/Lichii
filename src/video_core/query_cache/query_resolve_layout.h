// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <vector>

#include "common/container/unordered_map.h"
#include "video_core/query_cache/bank_base.h"
#include "video_core/query_cache/query_base.h"

namespace VideoCommon {

class QueryResolveLayout {
public:
    struct BankRange {
        size_t bank_id;
        size_t first_slot;
        size_t end_slot;
        size_t packed_offset{};

        size_t Size() const {
            return end_slot - first_slot;
        }
    };

    template <typename Bank, typename GetQuery>
    QueryResolveLayout(BankPool<Bank>& pool, std::span<const size_t> recorded_report_ids,
                       GetQuery&& get_query) {
        for (const auto id : recorded_report_ids) {
            pool.ForEachBankOf(get_query(id), [&](Bank* bank, size_t start, size_t count) {
                const auto bank_id = bank->GetIndex();
                const auto [it, inserted] = bank_indices.try_emplace(bank_id, banks.size());
                if (inserted) {
                    banks.push_back({bank_id, start, start + count});
                } else {
                    auto& range = banks[it->second];
                    range.first_slot = (std::min)(range.first_slot, start);
                    range.end_slot = (std::max)(range.end_slot, start + count);
                }
            });
        }
        size_t offset = 0;
        for (auto& range : banks) {
            range.packed_offset = offset;
            offset += range.Size();
        }
    }

    std::span<const BankRange> Banks() const {
        return banks;
    }

    size_t ResultSlot(const HostQueryBase& report) const {
        const auto& range = banks[bank_indices.at(report.start_bank_id)];
        return range.packed_offset + (report.start_slot - range.first_slot) + report.size_slots - 1;
    }

private:
    std::vector<BankRange> banks;
    Common::unordered_map<size_t, size_t> bank_indices;
};

} // namespace VideoCommon
