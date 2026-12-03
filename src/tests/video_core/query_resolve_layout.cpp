// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <numeric>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "video_core/query_cache/query_resolve_layout.h"

namespace {

class SamplesBank : public VideoCommon::BankBase {
public:
    static constexpr size_t Slots = 256;

    explicit SamplesBank(size_t index_) : BankBase{Slots}, index{index_} {}

    size_t GetIndex() const {
        return index;
    }

    size_t next_bank{};
    std::array<u64, Slots> samples{};

private:
    size_t index;
};

} // namespace

TEST_CASE("Sample query prefixes follow recording order after bank reuse",
          "[video_core][query_cache]") {
    const auto start_slot = GENERATE(size_t{0}, size_t{7});
    CAPTURE(start_slot);
    VideoCommon::BankPool<SamplesBank> pool;
    const auto build_bank = [](auto& banks, size_t index) { banks.emplace_back(index); };
    const auto record_samples = [&](size_t bank_id, size_t count, u64 first) {
        auto& bank = pool.GetBank(bank_id);
        for (size_t i = 0; i < count; ++i) {
            const auto [reserved, slot] = bank.Reserve();
            REQUIRE(reserved);
            bank.samples[slot] = first + i;
            bank.AddReference();
        }
    };

    const auto old_bank = pool.ReserveBank(build_bank);
    record_samples(old_bank, 1, 900);
    pool.GetBank(old_bank).Close();
    const auto first_bank = pool.ReserveBank(build_bank);
    REQUIRE(first_bank > old_bank);

    pool.GetBank(old_bank).CloseReference();
    record_samples(first_bank, SamplesBank::Slots, 1);
    const auto next_bank = pool.ReserveBank(build_bank);
    REQUIRE(next_bank == old_bank);
    pool.GetBank(first_bank).next_bank = next_bank + 1;
    record_samples(next_bank, 1, 700);

    std::array<VideoCommon::HostQueryBase, 3> reports{};
    const size_t slots_in_first_bank = SamplesBank::Slots - start_slot;
    const std::array<size_t, 3> sizes{1, 8, slots_in_first_bank + 1};
    const std::array<size_t, 3> ids{0, 1, 2};
    for (const auto id : ids) {
        reports[id].start_bank_id = static_cast<u32>(first_bank);
        reports[id].start_slot = start_slot;
        reports[id].size_banks = sizes[id] > slots_in_first_bank ? 2 : 1;
        reports[id].size_slots = sizes[id];
    }

    const VideoCommon::QueryResolveLayout layout{
        pool, ids, [&](size_t id) -> const auto& { return reports[id]; }};
    std::vector<u64> raw(sizes.back());
    for (const auto& range : layout.Banks()) {
        REQUIRE(range.packed_offset + range.Size() <= raw.size());
        const auto& samples = pool.GetBank(range.bank_id).samples;
        std::copy_n(samples.begin() + range.first_slot, range.Size(),
                    raw.begin() + range.packed_offset);
    }
    std::vector<u64> prefix(raw.size());
    std::partial_sum(raw.begin(), raw.end(), prefix.begin());

    for (const auto id : ids) {
        CAPTURE(id, sizes[id]);
        u64 expected = 0;
        pool.ForEachBankOf(reports[id], [&](const auto* bank, size_t start, size_t amount) {
            expected = std::accumulate(bank->samples.begin() + start,
                                       bank->samples.begin() + start + amount, expected);
        });
        const size_t slot = layout.ResultSlot(reports[id]);
        REQUIRE(slot < prefix.size());
        CHECK((sizes[id] == 1 ? raw[slot] : prefix[slot]) == expected);
    }
}
